// HarmonyOS on-device diagnostics & telemetry bridge (P0/P1).
//
// Responsibilities:
//   1. dm_ohos_diag_prepare_launch(root): called from front_ohos.c before main() / crash_install().
//      - Preserves a real crash report (crash.txt -> crash_last.txt) before crash_install() O_TRUNC's it.
//      - Rotates host.log -> host_prev.log and opens host.log for ohos_log.c's raw write(2) tee.
//      - Sets DM_EVENTS=<root>/session_events.ndjson (if unset) so session_events.c logs start/end/crash.
//   2. NAPI exports (registered in napi_bridge.c::dmhost_init):
//      - js_get_diag_stats: live FPS, frame#, shader coverage, Vulkan draws/skips, RSS/VSZ, [RED] count.
//      - js_get_recent_logs(onlyRed?, maxLines?): recent log lines from ohos_log.c's ring buffer.
//      - js_get_build_info(): gitSha, buildDate, vkDevice, vkDriver.
//      - js_dump_state(reason?): invokes crash_dump_now(reason) on demand for freeze/stall triage.
#include <fcntl.h>
#include <napi/native_api.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef DM_GIT_SHA
#define DM_GIT_SHA "dev"
#endif

// ohos_log.c
void dm_ohos_log_open(const char *path);
uint32_t dm_ohos_log_red_count(void);
uint32_t dm_ohos_log_total_count(void);
int dm_ohos_log_copy_recent(int only_red, int max_lines, char (*out)[256]);
void dm_ohos_logv(const char *fmt, ...);

// Weak references so --gfx null or standalone builds still link cleanly under -Wl,--no-undefined.
__attribute__((weak)) void dm_fps_read(int *now, double *avg_ms, int *avg10) {
    if (now) *now = 0;
    if (avg_ms) *avg_ms = 0.0;
    if (avg10) *avg10 = 0;
}
__attribute__((weak)) uint64_t dm_guest_frame(void) { return 0; }
__attribute__((weak)) void vk_shader_coverage(int *hit, int *miss) {
    if (hit) *hit = 0;
    if (miss) *miss = 0;
}
__attribute__((weak)) void crash_dump_now(const char *why) { (void)why; }

// Layout mirrors gfx_vk_present_ohos.c:886 / gfx_vk_exec.c g_vkst.
typedef struct {
    uint64_t draws, skip_prog, skip_rt, skip_pipe, passes, folded, dispatches, pipes_built, rt_kept;
    uint64_t ns_exec, ns_desc, ns_pipe, max_pass_draws;
} dm_vkst_view_t;
extern dm_vkst_view_t g_vkst __attribute__((weak));

// Check whether crash.txt contains a real crash marker (not just handled page-fault heartbeats).
static int crash_file_has_fault(const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    char buf[4096];
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = 0;
    return strstr(buf, "[gate]") != NULL ||
           strstr(buf, "[dirty]") != NULL ||
           strstr(buf, "[raw-crash]") != NULL ||
           strstr(buf, "[EXIT-GUARD]") != NULL ||
           strstr(buf, "[dm] CRASH") != NULL;
}

static atomic_int g_expected_exit;
static atomic_int g_exit_guard_installed;
static char g_exit_root[1024];

void dm_ohos_diag_mark_expected_exit(void) {
    atomic_store(&g_expected_exit, 1);
}

static void on_unexpected_exit(void) {
    if (atomic_load(&g_expected_exit) || !g_exit_root[0]) return;
    char p[1200];
    snprintf(p, sizeof p, "%s/crash.txt", g_exit_root);
    if (!crash_file_has_fault(p)) {
        int fd = open(p, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (fd >= 0) {
            char msg[256];
            int n = snprintf(msg, sizeof msg,
                             "[EXIT-GUARD] unexpected exit() without dm_host_shutdown (tid=%d)\n",
                             (int)gettid());
            if (n > 0) { ssize_t w = write(fd, msg, (size_t)n); (void)w; }
            close(fd);
        }
    }
    dm_ohos_logv("[RED] [EXIT-GUARD] unexpected exit() without dm_host_shutdown (tid=%d)", (int)gettid());
}

void dm_ohos_diag_install_exit_guard(const char *root) {
    if (!root || !*root) return;
    snprintf(g_exit_root, sizeof g_exit_root, "%s", root);
    if (!atomic_exchange(&g_exit_guard_installed, 1)) atexit(on_unexpected_exit);
}

void dm_ohos_diag_prepare_launch(const char *root) {
    if (!root || !*root) return;
    char cur[1200], prev[1200];

    // 1. Preserve previous crash.txt before crash_install() opens it with O_TRUNC.
    snprintf(cur, sizeof cur, "%s/crash.txt", root);
    if (crash_file_has_fault(cur)) {
        snprintf(prev, sizeof prev, "%s/crash_last.txt", root);
        rename(cur, prev);
    }

    // 2. Rotate host.log -> host_prev.log and open fresh host.log for ohos_log.c.
    snprintf(cur, sizeof cur, "%s/host.log", root);
    struct stat st;
    if (stat(cur, &st) == 0 && st.st_size > 0) {
        snprintf(prev, sizeof prev, "%s/host_prev.log", root);
        rename(cur, prev);
    }
    dm_ohos_log_open(cur);

    // 3. Enable upstream session_events.c NDJSON lifecycle log if not already configured.
    snprintf(cur, sizeof cur, "%s/session_events.ndjson", root);
    setenv("DM_EVENTS", cur, 0);
}

// Throttled /proc/self/statm reader (at most 1 Hz) for RSS / VSZ in MiB.
static void read_mem_mb(double *rss_mb, double *vsz_mb) {
    static uint64_t last_ns;
    static double cached_rss, cached_vsz;
    struct timespec ts;
    uint64_t now = 0;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        now = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    }
    if (!last_ns || now - last_ns >= 1000000000ull) {
        last_ns = now ? now : 1;
        int fd = open("/proc/self/statm", O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            char buf[128];
            ssize_t n = read(fd, buf, sizeof buf - 1);
            close(fd);
            if (n > 0) {
                buf[n] = 0;
                unsigned long long vsz_p = 0, rss_p = 0;
                if (sscanf(buf, "%llu %llu", &vsz_p, &rss_p) == 2) {
                    double pg = (double)sysconf(_SC_PAGESIZE);
                    cached_vsz = (double)vsz_p * pg / (1024.0 * 1024.0);
                    cached_rss = (double)rss_p * pg / (1024.0 * 1024.0);
                }
            }
        }
    }
    if (rss_mb) *rss_mb = cached_rss;
    if (vsz_mb) *vsz_mb = cached_vsz;
}

static void set_num(napi_env env, napi_value obj, const char *key, double val) {
    napi_value v = NULL;
    if (napi_create_double(env, val, &v) == napi_ok && v) {
        napi_set_named_property(env, obj, key, v);
    }
}

static void set_str(napi_env env, napi_value obj, const char *key, const char *val) {
    napi_value v = NULL;
    if (napi_create_string_utf8(env, val ? val : "", NAPI_AUTO_LENGTH, &v) == napi_ok && v) {
        napi_set_named_property(env, obj, key, v);
    }
}

napi_value js_get_diag_stats(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value obj = NULL;
    if (napi_create_object(env, &obj) != napi_ok) {
        napi_value undef;
        napi_get_undefined(env, &undef);
        return undef;
    }
    int fps_now = 0, fps_avg10 = 0;
    double fps_avg_ms = 0.0;
    dm_fps_read(&fps_now, &fps_avg_ms, &fps_avg10);

    int sh_hit = 0, sh_miss = 0;
    vk_shader_coverage(&sh_hit, &sh_miss);

    double rss_mb = 0.0, vsz_mb = 0.0;
    read_mem_mb(&rss_mb, &vsz_mb);

    uint64_t draws = 0, skip_prog = 0, skip_rt = 0, skip_pipe = 0, passes = 0, pipes_built = 0;
    if (&g_vkst != NULL) {
        draws = g_vkst.draws;
        skip_prog = g_vkst.skip_prog;
        skip_rt = g_vkst.skip_rt;
        skip_pipe = g_vkst.skip_pipe;
        passes = g_vkst.passes;
        pipes_built = g_vkst.pipes_built;
    }

    set_num(env, obj, "fpsNow", (double)fps_now);
    set_num(env, obj, "fpsAvgMs", fps_avg_ms);
    set_num(env, obj, "fpsAvg10", (double)fps_avg10);
    set_num(env, obj, "frame", (double)dm_guest_frame());
    set_num(env, obj, "shaderHit", (double)sh_hit);
    set_num(env, obj, "shaderMiss", (double)sh_miss);
    set_num(env, obj, "draws", (double)draws);
    set_num(env, obj, "skipProg", (double)skip_prog);
    set_num(env, obj, "skipRt", (double)skip_rt);
    set_num(env, obj, "skipPipe", (double)skip_pipe);
    set_num(env, obj, "passes", (double)passes);
    set_num(env, obj, "pipesBuilt", (double)pipes_built);
    set_num(env, obj, "rssMb", rss_mb);
    set_num(env, obj, "vszMb", vsz_mb);
    set_num(env, obj, "redCount", (double)dm_ohos_log_red_count());
    set_num(env, obj, "logCount", (double)dm_ohos_log_total_count());
    return obj;
}

napi_value js_get_recent_logs(napi_env env, napi_callback_info info) {
    napi_value argv[2] = {0};
    size_t argc = 2;
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    bool only_red = false;
    double max_d = 80;
    if (argc >= 1 && argv[0]) napi_get_value_bool(env, argv[0], &only_red);
    if (argc >= 2 && argv[1]) napi_get_value_double(env, argv[1], &max_d);
    int max_lines = (int)max_d;
    if (max_lines < 1) max_lines = 1;
    if (max_lines > 256) max_lines = 256;

    char (*buf)[256] = (char (*)[256])malloc((size_t)max_lines * 256u);
    napi_value arr = NULL;
    napi_create_array(env, &arr);
    if (!buf || !arr) {
        free(buf);
        return arr;
    }
    int n = dm_ohos_log_copy_recent(only_red ? 1 : 0, max_lines, buf);
    for (int i = 0; i < n; i++) {
        napi_value s = NULL;
        if (napi_create_string_utf8(env, buf[i], NAPI_AUTO_LENGTH, &s) == napi_ok && s) {
            napi_set_element(env, arr, (uint32_t)i, s);
        }
    }
    free(buf);
    return arr;
}

napi_value js_get_build_info(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value obj = NULL;
    if (napi_create_object(env, &obj) != napi_ok) {
        napi_value undef;
        napi_get_undefined(env, &undef);
        return undef;
    }
    set_str(env, obj, "gitSha", DM_GIT_SHA);
    set_str(env, obj, "buildDate", __DATE__ " " __TIME__);
    set_str(env, obj, "arch", "aarch64-linux-ohos");
    return obj;
}

napi_value js_dump_state(napi_env env, napi_callback_info info) {
    napi_value argv[1] = {0};
    size_t argc = 1;
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    char why[128] = "user requested state dump";
    if (argc >= 1 && argv[0]) {
        size_t n = 0;
        napi_get_value_string_utf8(env, argv[0], why, sizeof why, &n);
    }
    dm_ohos_logv("diag: dumpState(%s)", why);
    crash_dump_now(why);
    napi_value out = NULL;
    napi_get_boolean(env, true, &out);
    return out;
}
