// The host's LOG() on OHOS. stderr is not readable in an app process, so every line goes to hilog with a domain and tag of its own; the
// AGC cloud console exports that log, which is how a run on the device is judged. Keep the tag short: it is the column the export greps.
//
// In addition to hilog, tee every log line to:
//   1. <DM_ROOT>/host.log (pre-opened via dm_ohos_log_open at game start, raw write(2), capped at 4 MB) so in-app diagnostic reports carry
//      full [dm]/[vk]/[RED]/FPS/shader-coverage logs without needing PC `hdc shell hilog`.
//   2. A bounded in-memory ring buffer (all lines + [RED]-only ring + atomic [RED] counter) so the in-game Debug HUD and Settings log viewer
//      can inspect recent logs without exec'ing hilog.
//
// Signal-safety: crash.c falls back to dm_ohos_logv only when g_cs_fd < 0. We use pthread_mutex_trylock (never blocking lock) for the
// ring buffer and raw write(2) for host.log, so a crash arriving while another thread holds the ring lock can never deadlock.
#include <fcntl.h>
#include <hilog/log.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#undef LOG_DOMAIN
#undef LOG_TAG
// hilog only accepts the 0x0000-0xFFFF domain range for apps: a line tagged 0xD0021 was accepted by OH_LOG_Print but never reached the
// buffer (nothing from the native side showed up in the cloud export while the ArkTS logs at 0x0000 did).
#define LOG_DOMAIN 0x0201
#define LOG_TAG "dmhost"

#define LOG_RING_LINES 512
#define RED_RING_LINES 64
#define LOG_LINE_CAP   256
#define LOG_FILE_MAX   (16u * 1024u * 1024u)   // was 4 MB; 16 MB so a pass-list trace window (DM_VK_TRACE_FROM/_TO) fits

static _Atomic int g_log_fd = -1;
static _Atomic uint32_t g_log_bytes;
static _Atomic uint32_t g_red_total;
static _Atomic uint32_t g_log_total;

static pthread_mutex_t g_ring_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_all_ring[LOG_RING_LINES][LOG_LINE_CAP];
static uint32_t g_all_head;
static uint32_t g_all_count;
static char g_red_ring[RED_RING_LINES][LOG_LINE_CAP];
static uint32_t g_red_head;
static uint32_t g_red_count;

void dm_ohos_log_open(const char *path) {
    if (!path || !*path) return;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) return;
    int old = atomic_exchange_explicit(&g_log_fd, fd, memory_order_acq_rel);
    atomic_store_explicit(&g_log_bytes, 0, memory_order_release);
    if (old >= 0) close(old);
}

uint32_t dm_ohos_log_red_count(void) {
    return atomic_load_explicit(&g_red_total, memory_order_relaxed);
}

uint32_t dm_ohos_log_total_count(void) {
    return atomic_load_explicit(&g_log_total, memory_order_relaxed);
}

int dm_ohos_log_copy_recent(int only_red, int max_lines, char (*out)[LOG_LINE_CAP]) {
    if (!out || max_lines <= 0) return 0;
    pthread_mutex_lock(&g_ring_mu);
    uint32_t count = only_red ? g_red_count : g_all_count;
    uint32_t head = only_red ? g_red_head : g_all_head;
    uint32_t cap = only_red ? RED_RING_LINES : LOG_RING_LINES;
    char (*ring)[LOG_LINE_CAP] = only_red ? g_red_ring : g_all_ring;
    uint32_t take = count < (uint32_t)max_lines ? count : (uint32_t)max_lines;
    uint32_t start = (head + cap - take) % cap;
    for (uint32_t i = 0; i < take; i++) {
        memcpy(out[i], ring[(start + i) % cap], LOG_LINE_CAP);
        out[i][LOG_LINE_CAP - 1] = 0;
    }
    pthread_mutex_unlock(&g_ring_mu);
    return (int)take;
}

static void write_all_raw(int fd, const char *s, size_t n) {
    while (n > 0) {
        ssize_t w = write(fd, s, n);
        if (w <= 0) break;
        s += w;
        n -= (size_t)w;
    }
}

void dm_ohos_logv(const char *fmt, ...) {
    char b[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    size_t len = (size_t)n < sizeof b ? (size_t)n : sizeof b - 1;
    b[len] = 0;

    OH_LOG_INFO(LOG_APP, "%{public}s", b);

    atomic_fetch_add_explicit(&g_log_total, 1, memory_order_relaxed);
    int is_red = strstr(b, "[RED]") != NULL;
    if (is_red) atomic_fetch_add_explicit(&g_red_total, 1, memory_order_relaxed);

    // Tee to host.log with raw write(2) only (async-signal-safe, capped at LOG_FILE_MAX).
    int fd = atomic_load_explicit(&g_log_fd, memory_order_acquire);
    if (fd >= 0) {
        uint32_t cur = atomic_load_explicit(&g_log_bytes, memory_order_relaxed);
        if (cur < LOG_FILE_MAX) {
            struct timespec ts;
            char line[1088];
            int ln = 0;
            if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
                ln = snprintf(line, sizeof line, "[%lld.%03ld] %s\n",
                              (long long)ts.tv_sec, (long)(ts.tv_nsec / 1000000), b);
            } else {
                ln = snprintf(line, sizeof line, "%s\n", b);
            }
            if (ln > 0) {
                size_t wlen = (size_t)ln < sizeof line ? (size_t)ln : sizeof line - 1;
                write_all_raw(fd, line, wlen);
                atomic_fetch_add_explicit(&g_log_bytes, (uint32_t)wlen, memory_order_relaxed);
            }
        }
    }

    // Best-effort trylock into ring buffer: never blocks a crashing thread.
    if (pthread_mutex_trylock(&g_ring_mu) == 0) {
        size_t copy = len < LOG_LINE_CAP - 1 ? len : LOG_LINE_CAP - 1;
        memcpy(g_all_ring[g_all_head], b, copy);
        g_all_ring[g_all_head][copy] = 0;
        g_all_head = (g_all_head + 1) % LOG_RING_LINES;
        if (g_all_count < LOG_RING_LINES) g_all_count++;
        if (is_red) {
            memcpy(g_red_ring[g_red_head], b, copy);
            g_red_ring[g_red_head][copy] = 0;
            g_red_head = (g_red_head + 1) % RED_RING_LINES;
            if (g_red_count < RED_RING_LINES) g_red_count++;
        }
        pthread_mutex_unlock(&g_ring_mu);
    }
}
