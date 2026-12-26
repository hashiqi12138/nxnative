// HarmonyOS H.264 decoder (dm/host/hle_movie_avc.h) backed by OH_VideoDecoder (AVCodecKit buffer mode).
// Feeds Annex B access units into OH_VideoDecoder in decode order; OH_VideoDecoder reorders B-frames and emits
// NV12 pictures in presentation order via onNewOutputBuffer, which we copy out immediately and return the
// AVBuffer to the codec pool so hardware decoding never stalls.
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <multimedia/player_framework/native_avbuffer.h>
#include <multimedia/player_framework/native_avcodec_base.h>
#include <multimedia/player_framework/native_avcodec_videodecoder.h>
#include <multimedia/player_framework/native_averrors.h>
#include <multimedia/player_framework/native_avformat.h>

#include "hle_movie_avc.h"

void dm_log(const char *fmt, ...);
#ifndef LOG
#define LOG(...) dm_log(__VA_ARGS__)
#endif

enum { MAVC_QCAP = 32 };

typedef struct {
    uint32_t idx;
    OH_AVBuffer *buf;
} mavc_in_buf;

typedef struct {
    uint8_t *data;   // tightly packed NV12: w * h Y bytes followed by w * (h / 2) UV bytes
    int w, h;
    int64_t pts_us;
} mavc_out_pic;

struct mavc {
    OH_AVCodec *codec;
    int started, err, eos_sent, eos_seen, red;
    int w, h, stride, slice_h, pix_fmt;
    uint8_t sps[512], pps[512];
    int nsps, npps, csd_pending;
    int rgba;
    int in_flight;

    pthread_mutex_t mu;
    pthread_cond_t cv;

    mavc_in_buf in_q[MAVC_QCAP];
    int in_head, in_tail, in_count;

    mavc_out_pic out_q[MAVC_QCAP];
    int out_head, out_tail, out_count;

    uint8_t *locked_buf;
};

static struct timespec deadline_ms(int ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    return ts;
}

static size_t next_sc(const uint8_t *p, size_t n, size_t i) {
    for (; i + 3 <= n; i++) {
        if (!p[i] && !p[i + 1] && p[i + 2] == 1) return i;
    }
    return n;
}

static int each_nal(const uint8_t *p, size_t n, void (*fn)(void *, const uint8_t *, size_t), void *ctx) {
    size_t s = next_sc(p, n, 0);
    if (s == n) return 0;
    for (size_t i = 0; i < s; i++) {
        if (p[i]) return 0;
    }
    while (s < n) {
        size_t b = s + 3, e = next_sc(p, n, b), end = e;
        while (end > b && !p[end - 1]) end--;
        if (end > b) fn(ctx, p + b, end - b);
        s = e;
    }
    return 1;
}

static void keep_ps(mavc *a, const uint8_t *nal, size_t n) {
    if (!n) return;
    int t = nal[0] & 31;
    if (t != 7 && t != 8) return;
    uint8_t *dst = (t == 7) ? a->sps : a->pps;
    int *dn = (t == 7) ? &a->nsps : &a->npps;
    if (n > sizeof a->sps) return;
    if ((size_t)*dn == n && !memcmp(dst, nal, n)) return;
    memcpy(dst, nal, n);
    *dn = (int)n;
    a->csd_pending = 1;
}

static void ps_only(void *ctx, const uint8_t *nal, size_t n) {
    keep_ps((mavc *)ctx, nal, n);
}

typedef struct {
    mavc *a;
    int has_ps;
    int is_idr;
} pkt_scan_t;

static void scan_pkt_nal(void *ctx, const uint8_t *nal, size_t n) {
    pkt_scan_t *sc = (pkt_scan_t *)ctx;
    int t = nal[0] & 31;
    if (t == 7 || t == 8) {
        keep_ps(sc->a, nal, n);
        sc->has_ps = 1;
    } else if (t == 5) {
        sc->is_idr = 1;
    }
}

static void clear_queues_locked(mavc *a) {
    a->in_head = a->in_tail = a->in_count = 0;
    while (a->out_count > 0) {
        free(a->out_q[a->out_head].data);
        a->out_q[a->out_head].data = NULL;
        a->out_head = (a->out_head + 1) % MAVC_QCAP;
        a->out_count--;
    }
    a->out_head = a->out_tail = 0;
    a->in_flight = 0;
    a->eos_sent = 0;
    a->eos_seen = 0;
}

static void update_format_locked(mavc *a, OH_AVFormat *fmt) {
    if (!fmt) return;
    int32_t v = 0;
    if (OH_AVFormat_GetIntValue(fmt, OH_MD_KEY_VIDEO_PIC_WIDTH, &v) && v > 0) a->w = v;
    else if (OH_AVFormat_GetIntValue(fmt, OH_MD_KEY_WIDTH, &v) && v > 0) a->w = v;

    if (OH_AVFormat_GetIntValue(fmt, OH_MD_KEY_VIDEO_PIC_HEIGHT, &v) && v > 0) a->h = v;
    else if (OH_AVFormat_GetIntValue(fmt, OH_MD_KEY_HEIGHT, &v) && v > 0) a->h = v;

    if (OH_AVFormat_GetIntValue(fmt, OH_MD_KEY_VIDEO_STRIDE, &v) && v > 0) a->stride = v;
    if (OH_AVFormat_GetIntValue(fmt, OH_MD_KEY_VIDEO_SLICE_HEIGHT, &v) && v > 0) a->slice_h = v;
    if (OH_AVFormat_GetIntValue(fmt, OH_MD_KEY_PIXEL_FORMAT, &v) && v > 0) a->pix_fmt = v;
}

static void on_error(OH_AVCodec *codec, int32_t errorCode, void *userData) {
    (void)codec;
    mavc *a = (mavc *)userData;
    if (!a) return;
    pthread_mutex_lock(&a->mu);
    a->err = errorCode ? errorCode : -1;
    if (!a->red++) LOG("[RED] movie: OH_VideoDecoder error %d", (int)errorCode);
    pthread_cond_broadcast(&a->cv);
    pthread_mutex_unlock(&a->mu);
}

static void on_stream_changed(OH_AVCodec *codec, OH_AVFormat *format, void *userData) {
    (void)codec;
    mavc *a = (mavc *)userData;
    if (!a) return;
    pthread_mutex_lock(&a->mu);
    update_format_locked(a, format);
    pthread_mutex_unlock(&a->mu);
}

static void on_need_input_buffer(OH_AVCodec *codec, uint32_t index, OH_AVBuffer *buffer, void *userData) {
    (void)codec;
    mavc *a = (mavc *)userData;
    if (!a || !buffer) return;
    pthread_mutex_lock(&a->mu);
    if (a->in_count < MAVC_QCAP) {
        a->in_q[a->in_tail] = (mavc_in_buf){index, buffer};
        a->in_tail = (a->in_tail + 1) % MAVC_QCAP;
        a->in_count++;
        pthread_cond_broadcast(&a->cv);
    }
    pthread_mutex_unlock(&a->mu);
}

static uint8_t *pack_nv12(const uint8_t *src, int cap, int w, int h, int stride, int slice_h, int pix_fmt) {
    if (!src || w <= 0 || h <= 0) return NULL;
    if (stride < w) stride = w;
    if (slice_h < h) slice_h = h;
    int ch = (h + 1) / 2;
    size_t y_bytes = (size_t)w * (size_t)h;
    size_t uv_bytes = (size_t)((w + 1) & ~1) * (size_t)ch;
    uint8_t *dst = malloc(y_bytes + uv_bytes);
    if (!dst) return NULL;

    // Copy Y plane
    size_t need_y = (size_t)stride * (size_t)(h - 1) + (size_t)w;
    if ((size_t)cap < need_y) {
        free(dst);
        return NULL;
    }
    for (int r = 0; r < h; r++) {
        memcpy(dst + (size_t)r * w, src + (size_t)r * stride, (size_t)w);
    }

    uint8_t *duv = dst + y_bytes;
    size_t uv_off = (size_t)stride * (size_t)slice_h;
    int cw = (w + 1) & ~1;

    if (pix_fmt == AV_PIXEL_FORMAT_YUVI420) {
        // I420: U plane then V plane, each stride/2 x slice_h/2
        int u_stride = stride / 2;
        int u_rows = slice_h / 2;
        const uint8_t *u_src = src + uv_off;
        const uint8_t *v_src = u_src + (size_t)u_stride * (size_t)u_rows;
        size_t need_i420 = uv_off + (size_t)u_stride * (size_t)u_rows + (size_t)u_stride * (size_t)ch;
        if ((size_t)cap >= need_i420) {
            for (int r = 0; r < ch; r++) {
                const uint8_t *ur = u_src + (size_t)r * u_stride;
                const uint8_t *vr = v_src + (size_t)r * u_stride;
                uint8_t *dr = duv + (size_t)r * cw;
                for (int x = 0; x < cw / 2; x++) {
                    dr[2 * x] = ur[x];
                    dr[2 * x + 1] = vr[x];
                }
            }
            return dst;
        }
    }

    // NV12 (or NV21 fallback): semiplanar UV
    if (uv_off + (size_t)stride * (size_t)(ch - 1) + (size_t)cw <= (size_t)cap) {
        const uint8_t *suv = src + uv_off;
        for (int r = 0; r < ch; r++) {
            const uint8_t *sr = suv + (size_t)r * stride;
            uint8_t *dr = duv + (size_t)r * cw;
            if (pix_fmt == AV_PIXEL_FORMAT_NV21) {
                for (int x = 0; x < cw; x += 2) {
                    dr[x] = sr[x + 1];
                    dr[x + 1] = sr[x];
                }
            } else {
                memcpy(dr, sr, (size_t)cw);
            }
        }
    } else {
        memset(duv, 128, uv_bytes);
    }
    return dst;
}

static void on_new_output_buffer(OH_AVCodec *codec, uint32_t index, OH_AVBuffer *buffer, void *userData) {
    mavc *a = (mavc *)userData;
    if (!a) {
        OH_VideoDecoder_FreeOutputBuffer(codec, index);
        return;
    }

    OH_AVCodecBufferAttr attr = {0};
    if (buffer) OH_AVBuffer_GetBufferAttr(buffer, &attr);
    int is_eos = (attr.flags & AVCODEC_BUFFER_FLAGS_EOS) != 0;

    uint8_t *packed = NULL;
    int pw = 0, ph = 0;
    if (!is_eos && buffer && attr.size > 0) {
        const uint8_t *addr = OH_AVBuffer_GetAddr(buffer);
        int32_t cap = OH_AVBuffer_GetCapacity(buffer);
        if (addr && cap > 0) {
            pthread_mutex_lock(&a->mu);
            pw = a->w > 0 ? a->w : 1280;
            ph = a->h > 0 ? a->h : 720;
            int stride = a->stride > 0 ? a->stride : pw;
            int slice_h = a->slice_h > 0 ? a->slice_h : ph;
            int pix_fmt = a->pix_fmt > 0 ? a->pix_fmt : AV_PIXEL_FORMAT_NV12;
            pthread_mutex_unlock(&a->mu);
            packed = pack_nv12(addr + attr.offset, cap - attr.offset, pw, ph, stride, slice_h, pix_fmt);
        }
    }

    // Return output buffer immediately so hardware decoder never stalls on pool exhaustion.
    OH_VideoDecoder_FreeOutputBuffer(codec, index);

    pthread_mutex_lock(&a->mu);
    if (is_eos) {
        a->eos_seen = 1;
    } else if (packed) {
        if (a->out_count == MAVC_QCAP) {
            free(a->out_q[a->out_head].data);
            a->out_head = (a->out_head + 1) % MAVC_QCAP;
            a->out_count--;
        }
        a->out_q[a->out_tail] = (mavc_out_pic){packed, pw, ph, attr.pts};
        a->out_tail = (a->out_tail + 1) % MAVC_QCAP;
        a->out_count++;
    }
    pthread_cond_broadcast(&a->cv);
    pthread_mutex_unlock(&a->mu);
}

static int open_decoder(mavc *a) {
    if (a->codec) return 1;
    OH_AVCodec *c = OH_VideoDecoder_CreateByMime(OH_AVCODEC_MIMETYPE_VIDEO_AVC);
    if (!c) {
        if (!a->red++) LOG("[RED] movie: OH_VideoDecoder_CreateByMime(avc) failed");
        return 0;
    }

    OH_AVCodecCallback cb = {
        .onError = on_error,
        .onStreamChanged = on_stream_changed,
        .onNeedInputBuffer = on_need_input_buffer,
        .onNewOutputBuffer = on_new_output_buffer,
    };
    OH_AVErrCode st = OH_VideoDecoder_RegisterCallback(c, cb, a);
    if (st != AV_ERR_OK) {
        if (!a->red++) LOG("[RED] movie: OH_VideoDecoder_RegisterCallback failed (%d)", (int)st);
        OH_VideoDecoder_Destroy(c);
        return 0;
    }

    int w = a->w > 0 ? a->w : 1280;
    int h = a->h > 0 ? a->h : 720;
    OH_AVFormat *fmt = OH_AVFormat_CreateVideoFormat(OH_AVCODEC_MIMETYPE_VIDEO_AVC, w, h);
    if (!fmt) {
        OH_VideoDecoder_Destroy(c);
        return 0;
    }
    OH_AVFormat_SetIntValue(fmt, OH_MD_KEY_PIXEL_FORMAT, AV_PIXEL_FORMAT_NV12);
    st = OH_VideoDecoder_Configure(c, fmt);
    OH_AVFormat_Destroy(fmt);
    if (st != AV_ERR_OK) {
        if (!a->red++) LOG("[RED] movie: OH_VideoDecoder_Configure failed (%d)", (int)st);
        OH_VideoDecoder_Destroy(c);
        return 0;
    }

    st = OH_VideoDecoder_Prepare(c);
    if (st != AV_ERR_OK) {
        if (!a->red++) LOG("[RED] movie: OH_VideoDecoder_Prepare failed (%d)", (int)st);
        OH_VideoDecoder_Destroy(c);
        return 0;
    }

    st = OH_VideoDecoder_Start(c);
    if (st != AV_ERR_OK) {
        if (!a->red++) LOG("[RED] movie: OH_VideoDecoder_Start failed (%d)", (int)st);
        OH_VideoDecoder_Destroy(c);
        return 0;
    }

    pthread_mutex_lock(&a->mu);
    a->codec = c;
    a->started = 1;
    a->w = w;
    a->h = h;
    a->stride = w;
    a->slice_h = h;
    a->pix_fmt = AV_PIXEL_FORMAT_NV12;
    pthread_mutex_unlock(&a->mu);
    return 1;
}

static int take_input_buffer(mavc *a, mavc_in_buf *out, int timeout_ms) {
    pthread_mutex_lock(&a->mu);
    struct timespec dl = deadline_ms(timeout_ms);
    while (a->in_count == 0 && !a->err) {
        if (pthread_cond_timedwait(&a->cv, &a->mu, &dl) == ETIMEDOUT) break;
    }
    int ok = 0;
    if (a->in_count > 0 && !a->err) {
        *out = a->in_q[a->in_head];
        a->in_head = (a->in_head + 1) % MAVC_QCAP;
        a->in_count--;
        ok = 1;
    }
    pthread_mutex_unlock(&a->mu);
    return ok;
}

static void push_csd_if_needed(mavc *a) {
    if (!a->csd_pending || a->nsps <= 0 || a->npps <= 0) return;
    mavc_in_buf in;
    if (!take_input_buffer(a, &in, 1000)) return;

    uint8_t *dst = OH_AVBuffer_GetAddr(in.buf);
    int32_t cap = OH_AVBuffer_GetCapacity(in.buf);
    size_t need = 4 + (size_t)a->nsps + 4 + (size_t)a->npps;
    if (!dst || cap < (int32_t)need) return;

    static const uint8_t sc[4] = {0, 0, 0, 1};
    memcpy(dst, sc, 4);
    memcpy(dst + 4, a->sps, (size_t)a->nsps);
    memcpy(dst + 4 + a->nsps, sc, 4);
    memcpy(dst + 4 + a->nsps + 4, a->pps, (size_t)a->npps);

    OH_AVCodecBufferAttr attr = {.pts = 0, .size = (int32_t)need, .offset = 0, .flags = AVCODEC_BUFFER_FLAGS_CODEC_DATA};
    OH_AVBuffer_SetBufferAttr(in.buf, &attr);
    OH_VideoDecoder_PushInputBuffer(a->codec, in.idx);
    a->csd_pending = 0;
}

mavc *mavc_new(struct movie_vt_control *control) {
    (void)control;
    mavc *a = calloc(1, sizeof(mavc));
    if (!a) return NULL;
    pthread_mutex_init(&a->mu, NULL);
    pthread_cond_init(&a->cv, NULL);
    return a;
}

void mavc_drop(mavc *a) {
    if (!a) return;
    free(a->locked_buf);
    a->locked_buf = NULL;
    if (a->codec && a->started) {
        OH_VideoDecoder_Flush(a->codec);
    }
    pthread_mutex_lock(&a->mu);
    clear_queues_locked(a);
    pthread_mutex_unlock(&a->mu);
    if (a->codec && a->started) {
        OH_VideoDecoder_Start(a->codec);
    }
}

void mavc_free(mavc *a) {
    if (!a) return;
    if (a->codec) {
        if (a->started) OH_VideoDecoder_Stop(a->codec);
        OH_VideoDecoder_Destroy(a->codec);
        a->codec = NULL;
        a->started = 0;
    }
    free(a->locked_buf);
    a->locked_buf = NULL;
    pthread_mutex_lock(&a->mu);
    clear_queues_locked(a);
    pthread_mutex_unlock(&a->mu);
    pthread_cond_destroy(&a->cv);
    pthread_mutex_destroy(&a->mu);
    free(a);
}

void mavc_param_sets(mavc *a, const uint8_t *p, size_t n) {
    if (!a || !p || !n) return;
    if (!each_nal(p, n, ps_only, a) && !a->red++) {
        LOG("[RED] movie: AVC parameter sets without Annex B start code (%zu bytes)", n);
    }
}

void mavc_avcc(mavc *a, const uint8_t *p, size_t n) {
    if (!a || n < 7 || p[0] != 1) return;
    size_t i = 5;
    for (int set = 0; set < 2 && i < n; set++) {
        int cnt = set ? p[i] : (p[i] & 31);
        i++;
        for (int k = 0; k < cnt && i + 2 <= n; k++) {
            size_t len = ((size_t)p[i] << 8) | p[i + 1];
            i += 2;
            if (len > n - i) return;
            if (len) keep_ps(a, p + i, len);
            i += len;
        }
    }
}

int mavc_decode(mavc *a, const uint8_t *p, int n, int64_t pts_us) {
    if (!a || !p || n <= 0) return 0;
    pkt_scan_t sc = {a, 0, 0};
    if (!each_nal(p, (size_t)n, scan_pkt_nal, &sc)) {
        if (!a->red++) LOG("[RED] movie: AVC packet without Annex B start code (%d bytes)", n);
        return -1;
    }
    if (!a->codec && !open_decoder(a)) return -1;
    if (!sc.has_ps) push_csd_if_needed(a);
    else a->csd_pending = 0;

    mavc_in_buf in;
    if (!take_input_buffer(a, &in, 1000)) return -1;

    uint8_t *dst = OH_AVBuffer_GetAddr(in.buf);
    int32_t cap = OH_AVBuffer_GetCapacity(in.buf);
    if (!dst || cap < n) {
        if (!a->red++) LOG("[RED] movie: input buffer too small (%d < %d)", (int)cap, n);
        return -1;
    }
    memcpy(dst, p, (size_t)n);

    OH_AVCodecBufferAttr attr = {
        .pts = pts_us,
        .size = n,
        .offset = 0,
        .flags = sc.is_idr ? AVCODEC_BUFFER_FLAGS_SYNC_FRAME : AVCODEC_BUFFER_FLAGS_NONE,
    };
    OH_AVBuffer_SetBufferAttr(in.buf, &attr);
    OH_AVErrCode st = OH_VideoDecoder_PushInputBuffer(a->codec, in.idx);
    if (st != AV_ERR_OK) {
        if (!a->red++) LOG("[RED] movie: PushInputBuffer failed (%d)", (int)st);
        return -1;
    }

    pthread_mutex_lock(&a->mu);
    a->in_flight++;
    pthread_mutex_unlock(&a->mu);
    return 0;
}

static int pop_picture(mavc *a, int flush, mavc_out_pic *out) {
    if (!a) return 0;
    if (flush && a->codec && a->started) {
        pthread_mutex_lock(&a->mu);
        int need_eos = !a->eos_sent && !a->eos_seen && a->out_count == 0;
        pthread_mutex_unlock(&a->mu);
        if (need_eos) {
            mavc_in_buf in;
            if (take_input_buffer(a, &in, 500)) {
                OH_AVCodecBufferAttr attr = {.pts = 0, .size = 0, .offset = 0, .flags = AVCODEC_BUFFER_FLAGS_EOS};
                OH_AVBuffer_SetBufferAttr(in.buf, &attr);
                OH_VideoDecoder_PushInputBuffer(a->codec, in.idx);
                pthread_mutex_lock(&a->mu);
                a->eos_sent = 1;
                pthread_mutex_unlock(&a->mu);
            }
        }
    }

    pthread_mutex_lock(&a->mu);
    if (a->out_count == 0 && !a->err) {
        if (flush && !a->eos_seen) {
            struct timespec dl = deadline_ms(2000);
            while (a->out_count == 0 && !a->eos_seen && !a->err) {
                if (pthread_cond_timedwait(&a->cv, &a->mu, &dl) == ETIMEDOUT) break;
            }
        } else if (!flush && a->in_flight > 0) {
            int wait_ms = (a->in_flight >= 8) ? 40 : 8;
            struct timespec dl = deadline_ms(wait_ms);
            while (a->out_count == 0 && !a->err) {
                if (pthread_cond_timedwait(&a->cv, &a->mu, &dl) == ETIMEDOUT) break;
            }
        }
    }

    int got = 0;
    if (a->out_count > 0) {
        *out = a->out_q[a->out_head];
        a->out_head = (a->out_head + 1) % MAVC_QCAP;
        a->out_count--;
        if (a->in_flight > 0) a->in_flight--;
        got = 1;
    }
    pthread_mutex_unlock(&a->mu);
    return got;
}

static inline uint8_t clamp_u8(int v) {
    return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

static void nv12_to_rgba(const uint8_t *y_plane, const uint8_t *uv_plane, int pw, int ph, uint8_t *dst, int w, int h, int bt709) {
    int cw = pw < w ? pw : w;
    int ch = ph < h ? ph : h;
    if (cw < w || ch < h) {
        uint32_t *px = (uint32_t *)dst;
        for (size_t i = 0; i < (size_t)w * (size_t)h; i++) px[i] = 0xFF000000u;
    }
    int uv_w = (pw + 1) & ~1;
    for (int r = 0; r < ch; r++) {
        const uint8_t *yr = y_plane + (size_t)r * pw;
        const uint8_t *uvr = uv_plane + (size_t)(r / 2) * uv_w;
        uint8_t *o = dst + (size_t)r * w * 4;
        for (int x = 0; x < cw; x++) {
            int y = (int)yr[x] - 16;
            int u = (int)uvr[(x & ~1)] - 128;
            int v = (int)uvr[(x & ~1) + 1] - 128;
            int c = 298 * (y < 0 ? 0 : y);
            int r_val, g_val, b_val;
            if (bt709) {
                r_val = (c + 459 * v + 128) >> 8;
                g_val = (c - 55 * u - 136 * v + 128) >> 8;
                b_val = (c + 541 * u + 128) >> 8;
            } else {
                r_val = (c + 409 * v + 128) >> 8;
                g_val = (c - 100 * u - 208 * v + 128) >> 8;
                b_val = (c + 516 * u + 128) >> 8;
            }
            o[4 * x + 0] = clamp_u8(r_val);
            o[4 * x + 1] = clamp_u8(g_val);
            o[4 * x + 2] = clamp_u8(b_val);
            o[4 * x + 3] = 255;
        }
    }
}

int mavc_take(mavc *a, int flush, uint8_t *dst, int w, int h, int64_t *pts_us) {
    if (!a || !dst || w <= 0 || h <= 0) return 0;
    mavc_out_pic pic;
    if (!pop_picture(a, flush, &pic)) return 0;

    const uint8_t *y = pic.data;
    const uint8_t *uv = pic.data + (size_t)pic.w * (size_t)pic.h;
    if (a->rgba) {
        nv12_to_rgba(y, uv, pic.w, pic.h, dst, w, h, mavc_bt709(a, pic.h));
    } else {
        int cw = pic.w < w ? pic.w : w;
        int ch = pic.h < h ? pic.h : h;
        if (cw < w || ch < h) {
            memset(dst, 16, (size_t)w * (size_t)h);
            memset(dst + (size_t)w * (size_t)h, 128, (size_t)w * (size_t)h / 2);
        }
        for (int r = 0; r < ch; r++) {
            memcpy(dst + (size_t)r * w, y + (size_t)r * pic.w, (size_t)cw);
        }
        int uv_src_w = (pic.w + 1) & ~1;
        size_t uvb = (size_t)((cw + 1) & ~1);
        if (uvb > (size_t)w) uvb = (size_t)w;
        for (int r = 0; r < (ch + 1) / 2 && r < h / 2; r++) {
            memcpy(dst + (size_t)w * (size_t)h + (size_t)r * w, uv + (size_t)r * uv_src_w, uvb);
        }
    }
    if (pts_us) *pts_us = pic.pts_us;
    free(pic.data);
    return 1;
}

int mavc_take_picture(mavc *a, int flush, mavc_picture *out) {
    if (!a || !out || a->rgba) return 0;
    free(a->locked_buf);
    a->locked_buf = NULL;
    mavc_out_pic pic;
    if (!pop_picture(a, flush, &pic)) return 0;

    a->locked_buf = pic.data;
    int uv_w = (pic.w + 1) & ~1;
    *out = (mavc_picture){
        .y = pic.data,
        .uv = pic.data + (size_t)pic.w * (size_t)pic.h,
        .ystride = (size_t)pic.w,
        .uvstride = (size_t)uv_w,
        .w = pic.w,
        .h = pic.h,
        .matrix = mavc_bt709(a, pic.h) ? 2 : 1,
        .pts_us = pic.pts_us,
    };
    return 1;
}

int mavc_queued(const mavc *a) {
    if (!a) return 0;
    return a->out_count;
}

int mavc_held(const mavc *a) {
    if (!a) return 0;
    return a->in_flight;
}

int mavc_ready(const mavc *a) {
    if (!a) return 0;
    return a->out_count > 0;
}

int mavc_bt709(const mavc *a, int h) {
    (void)a;
    return h >= 720;
}

void mavc_set_rgba(mavc *a) {
    if (a) a->rgba = 1;
}
