// HarmonyOS side of the H.264 decoder (the counterpart of dm/android/movie_avc.c, which feeds MediaCodec): until
// OH_VideoDecoder (AVCodec, M3.5) is wired up, emit valid black placeholder frames (NV12 or RGBA) for each
// decoded access unit in presentation order so games that wait for the first decoded video frame before
// transitioning menus or finishing cutscenes (e.g. Mario Kart 8 Deluxe menu previews) never stall.
#include <stdlib.h>
#include <string.h>
#include "hle_movie_avc.h"

enum { MAVC_QCAP = 32 };

struct mavc {
    int64_t pts[MAVC_QCAP];
    int head, tail, count;
    int rgba;
};

mavc *mavc_new(struct movie_vt_control *control) {
    (void)control;
    return calloc(1, sizeof(mavc));
}

void mavc_free(mavc *a) { free(a); }

void mavc_param_sets(mavc *a, const uint8_t *p, size_t n) { (void)a; (void)p; (void)n; }

void mavc_avcc(mavc *a, const uint8_t *p, size_t n) { (void)a; (void)p; (void)n; }

int mavc_decode(mavc *a, const uint8_t *p, int n, int64_t pts_us) {
    (void)p;
    if (!a || n <= 0) return 0;
    if (a->count == MAVC_QCAP) {
        a->head = (a->head + 1) % MAVC_QCAP;
        a->count--;
    }
    a->pts[a->tail] = pts_us;
    a->tail = (a->tail + 1) % MAVC_QCAP;
    a->count++;
    return 0;
}

int mavc_take(mavc *a, int flush, uint8_t *nv12, int w, int h, int64_t *pts_us) {
    (void)flush;
    if (!a || a->count <= 0 || !nv12 || w <= 0 || h <= 0) return 0;
    int64_t t = a->pts[a->head];
    a->head = (a->head + 1) % MAVC_QCAP;
    a->count--;
    size_t pixels = (size_t)w * (size_t)h;
    if (a->rgba) {
        uint32_t *px = (uint32_t *)nv12;
        for (size_t i = 0; i < pixels; i++) px[i] = 0xFF000000u;
    } else {
        memset(nv12, 16, pixels);
        memset(nv12 + pixels, 128, pixels / 2);
    }
    if (pts_us) *pts_us = t;
    return 1;
}

int mavc_queued(const mavc *a) { return a ? a->count : 0; }

int mavc_held(const mavc *a) { (void)a; return 0; }

int mavc_ready(const mavc *a) { return a ? a->count : 0; }

// mavc_bt709 lives in gfx_mtl_compat_ohos.c with the other movie hooks: one definition.
void mavc_set_rgba(mavc *a) { if (a) a->rgba = 1; }

void mavc_drop(mavc *a) {
    if (!a) return;
    a->head = a->tail = a->count = 0;
}
