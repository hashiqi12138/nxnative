// HarmonyOS performance policy (the counterpart of dm/android/perf_android.c): the adaptive frame rate and the replay thread's CPU placement.
// Android's Android Dynamic Performance Framework hint is left out (HarmonyOS has no such API here); the pacing logic, which is what decides
// whether the game holds 60 or steps to 40/30, is unchanged: it is judged on the frames' work and on the frames that missed the display.
#include "dm.h"
#include <math.h>
#include <sched.h>
#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include "gfx_vk.h"

static int64_t perf_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000000000ll + t.tv_nsec; }
static int gettid_(void) { return (int)syscall(SYS_gettid); }

// DM_PIN_REPLAY: the cores the replay thread is kept to. Either listed ("0-3", "0,1,2,3") or by clock ("prime": the highest maximum
// clock; "big": every core above the lowest). The clocks are read from cpufreq, which the P70 Pro+ does not let an app read
// (Permission denied for every cpu*/cpufreq file, 2026-11-24), so there only a list works.
// Returns 0 with the cores in `set` and listed in `l`, -1 when they cannot be known (already logged).
int dm_perf_pin_cpus(const char *e, cpu_set_t *set, char *l, size_t ln) {
    long n = sysconf(_SC_NPROCESSORS_CONF); if (n > 32) n = 32; size_t o = 0; CPU_ZERO(set); l[0] = 0;
    if (!strcmp(e, "prime") || !strcmp(e, "big")) {
        int prime = !strcmp(e, "prime"); long mhz[32] = {0}, hi = 0, lo = 0;
        for (long c = 0; c < n; c++) { char p[96]; snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%ld/cpufreq/cpuinfo_max_freq", c); FILE *f = fopen(p, "r");
            if (f) { if (fscanf(f, "%ld", &mhz[c]) != 1) mhz[c] = 0; fclose(f); } mhz[c] /= 1000; if (mhz[c] > hi) hi = mhz[c]; if (mhz[c] && (!lo || mhz[c] < lo)) lo = mhz[c]; }
        if (!hi || hi == lo) { LOG("[perf] DM_PIN_REPLAY: the cores' clocks are unknown or all alike, not pinned (sysfs cpufreq is often locked on HarmonyOS; use the explicit list form, e.g. DM_PIN_REPLAY=4-7)"); return -1; }
        for (long c = 0; c < n; c++) if (prime ? mhz[c] == hi : mhz[c] > lo) { CPU_SET(c, set); o += snprintf(l + o, ln - o, " %ld", c); }
        return 0;
    }
    const char *p = e;   // a list: numbers and ranges, comma-separated
    for (; *p;) {
        char *q; long a = strtol(p, &q, 10), b = a; if (q == p) break;
        if (*q == '-') b = strtol(q + 1, &q, 10);
        if (a > b || b >= n || a < 0) break;
        for (long c = a; c <= b; c++) { CPU_SET(c, set); o += snprintf(l + o, ln - o, " %ld", c); }
        p = *q == ',' ? q + 1 : q;
    }
    if (*p || o == 0) { LOG("[perf] DM_PIN_REPLAY=%s does not name cores of this device (%ld CPUs): not pinned", e, n); return -1; }
    return 0;
}

// On the replay thread itself.
void dm_perf_replay_thread(void) {
    const char *e = getenv("DM_PIN_REPLAY"); if (!e || !*e || !strcmp(e, "0")) { LOG("[perf] DM_PIN_REPLAY unset: the replay thread is not pinned"); return; }
    cpu_set_t set; char l[96]; if (dm_perf_pin_cpus(e, &set, l, sizeof l)) return;
    if (sched_setaffinity(0, sizeof set, &set)) { LOG("[perf] DM_PIN_REPLAY: sched_setaffinity refused (%s)", strerror(errno)); return; }
    LOG("[perf] replay thread on CPUs%s", l);
}

// Keep hot emulator threads (Vulkan replay, completion, present, guest main) off the 4x-slower little cluster.
// On Kirin 9010 (12 logical CPUs, cpufreq unreadable to apps) cpu0-3 are ~4.4x slower than cpu4-11;
// HarmonyOS otherwise parks NVN queue replay (54% CPU) on cpu0 for minutes. DM_PIN_REPLAY overrides or 0 disables.
void dm_perf_pin_fast(const char *tag) {
    const char *e = getenv("DM_PIN_REPLAY");
    if (e && !strcmp(e, "0")) return;
    cpu_set_t set; char l[96];
    if (e && *e) {
        if (dm_perf_pin_cpus(e, &set, l, sizeof l)) return;
    } else {
        long n = sysconf(_SC_NPROCESSORS_CONF);
        if (n < 10) return;   // only skip 0-3 when big.LITTLE layout clearly has 4+ fast cores above 0-3
        if (n > 32) n = 32;
        if (!dm_perf_pin_cpus("big", &set, l, sizeof l)) {
            // readable cpufreq: already selected exact big cores
        } else {
            CPU_ZERO(&set); size_t o = 0; l[0] = 0;
            for (long c = 4; c < n; c++) { CPU_SET(c, &set); o += snprintf(l + o, sizeof l - o, " %ld", c); }
        }
    }
    if (sched_setaffinity(0, sizeof set, &set)) {
        LOG("[perf] pin_fast(%s): sched_setaffinity refused (%s)", tag, strerror(errno));
        return;
    }
    LOG("[perf] pin_fast(%s): pinned to CPUs%s", tag, l);
}

// For the NVN queue replay thread, which nothing of this platform layer runs on: it is found by its name once and pinned by
// thread ID. On the P70 Pro+ (2026-11-24) the frame gains nothing from it: a loop pinned to each CPU in turn takes about 6.2 s
// on cpu0-3 and 1.4 s on cpu4-11 (little cores first, then one fast cluster; the clocks themselves cannot be read), and unpinned
// the thread, with its 92 ms of CPU a frame, already runs on cpu4-9. DM_PIN_REPLAY=0-3 there cost 165 ms a frame.
#define REPLAY_COMM "NVN queue repla"   // comm is cut at 15 characters
void dm_perf_pin_replay(void) {
    static _Atomic int done; if (atomic_load(&done)) return; atomic_store(&done, 1);
    const char *e = getenv("DM_PIN_REPLAY"); if (!e || !*e || !strcmp(e, "0")) { LOG("[perf] DM_PIN_REPLAY unset: the queue replay thread is not pinned"); return; }
    cpu_set_t set; char l[96]; if (dm_perf_pin_cpus(e, &set, l, sizeof l)) return;
    DIR *d = opendir("/proc/self/task"); if (!d) { LOG("[perf] DM_PIN_REPLAY: /proc/self/task cannot be opened (%s)", strerror(errno)); return; }
    long tid = 0; char nm[64];
    for (struct dirent *x; !tid && (x = readdir(d));) if (x->d_name[0] >= '0' && x->d_name[0] <= '9') { char p[96]; snprintf(p, sizeof p, "/proc/self/task/%s/comm", x->d_name);
        FILE *f = fopen(p, "r"); if (!f) continue; int got = fgets(nm, sizeof nm, f) != NULL; fclose(f);
        if (got) { for (char *s = nm; *s; s++) if (*s == '\n') *s = 0; if (!strcmp(nm, REPLAY_COMM)) tid = atol(x->d_name); } }
    closedir(d);
    if (!tid) { LOG("[perf] DM_PIN_REPLAY: no thread is named \"" REPLAY_COMM "\""); return; }
    if (sched_setaffinity((pid_t)tid, sizeof set, &set)) { LOG("[perf] DM_PIN_REPLAY: sched_setaffinity refused for the replay thread (%s)", strerror(errno)); return; }
    LOG("[perf] replay thread %ld on CPUs%s", tid, l);
}

// ---- adaptive frame rate: 60 → 40 → 30 fps when the frames do not fit the period the game asks for, and back when they fit with room.
// 60 and 30 only: NativeDisplaySoloist quantises a request to the panel's own divisors, and P3.3 measured 45
// landing on 30.2 Hz - 40 fps (25 ms) is not a rate this panel can hold, so asking for it meant asking for 30
// while believing the step had worked.
static const int64_t STEPS[] = {16666667, 33333333};   // 60, 30 fps
static int g_step, g_adapt = -1; static int64_t g_work_hist[64]; static int g_nwork;
static int64_t g_last_change, g_last_up, g_up_hold = 2000000000; static int g_ok_frames; static uint64_t g_game_period;
static int64_t work_pct(int q) {
    int n = g_nwork < 64 ? g_nwork : 64; if (n < 16) return 0;
    int64_t v[64]; memcpy(v, g_work_hist, sizeof(int64_t) * (size_t)n);
    for (int i = 1; i < n; i++) { int64_t x = v[i]; int j = i - 1; while (j >= 0 && v[j] > x) { v[j + 1] = v[j]; j--; } v[j + 1] = x; }
    return v[(n * q) / 100];
}
static int64_t work_p95(void) { return work_pct(95); }
uint64_t dm_present_period_adapt(uint64_t period) {
    if (g_adapt < 0) { const char *e = getenv("DM_ADAPTIVE_FPS"); g_adapt = !(e && !atoi(e)); }
    if (!g_adapt || !period) return period;
    g_game_period = period;
    int64_t want = STEPS[g_step];
    return (uint64_t)want > period ? (uint64_t)want : period;   // never faster than the game asks
}
static int fps_pin(void) {
    static unsigned k; static int pin = -1; if (k++ % 30) return pin;
    const char *e = getenv("DM_FPS_PIN"); int v = e ? atoi(e) : 0, st = v == 60 ? 0 : v == 40 ? 1 : v == 30 ? 2 : -1;
    if (st != pin) { pin = st; LOG("[perf] adaptive frame rate %s", st < 0 ? "free again" : "pinned"); }
    return pin;
}
static int64_t g_frame_cost, g_frame_gpu;
void dm_perf_frame_cost(int64_t replay_ns, int64_t gpu_ns) { g_frame_cost = replay_ns > gpu_ns ? replay_ns : gpu_ns; g_frame_gpu = gpu_ns; }
static uint8_t g_late[64]; static int g_nshown; static unsigned g_held_back;
void dm_perf_present(double iv_ms) {   // the frames' time on screen (hle_nvn.c): longer than 1.5 periods of the step, or discarded, is late
    if (iv_ms == 0) return;
    double per = STEPS[g_step] / 1e6, lim = per * 1.5;
    g_late[g_nshown++ % 64] = iv_ms < 0 || iv_ms > lim;
}
static int shown_late(void) {
    int n = g_nshown < 64 ? g_nshown : 64, m = 0; if (n < 32) return -1;
    for (int i = 0; i < n; i++) m += g_late[i];
    return m * 64 / n;
}
static void adapt_frame(int64_t work, int64_t now) {
    if (g_frame_cost > 0 && g_frame_cost < 1500000 && work > STEPS[g_step]) return;   // a load, not a frame the rate could fit
    if (g_frame_cost > work) work = g_frame_cost;
    if (!g_adapt) return;
    g_work_hist[g_nwork++ % 64] = work;
    { static unsigned k; if (++k % 600 == 0) LOG("[perf] adaptive frame rate: %.0f fps, frame work p50 %.1f / p90 %.1f / p95 %.1f ms (last %.1f ms); late on screen %d of 64, step-downs held back %u", 1e9 / STEPS[g_step], work_pct(50) / 1e6, work_pct(90) / 1e6, work_p95() / 1e6, work / 1e6, shown_late(), g_held_back); }
    int pin = fps_pin(); if (pin >= 0) { if (g_step != pin) { g_step = pin; g_last_change = now; g_nshown = 0; } return; }
    if (now - g_last_change < 4000000000ll) return;
    int64_t p90 = work_pct(90); if (!p90) return;
    int nsteps = (int)(sizeof STEPS / sizeof *STEPS);
    if (g_step + 1 < nsteps && p90 > STEPS[g_step] * 105 / 100) {
        int late = shown_late(); if (late >= 0 && late < 7) g_held_back++;
        else {
            if (g_last_up && now - g_last_up < 10000000000ll) { g_up_hold = g_up_hold * 2 > 60000000000ll ? 60000000000ll : g_up_hold * 2; }
            g_step++; g_last_change = now; g_nwork = 0; g_nshown = 0; g_ok_frames = 0; LOG("[perf] adaptive frame rate: %.0f fps (frames p90 %.1f ms, late on screen %d of 64)", 1e9 / STEPS[g_step], p90 / 1e6, late); return;
        }
    }
    static int up_pct = -1; if (up_pct < 0) { const char *e = getenv("DM_ADAPT_UP_PCT"); up_pct = e && atoi(e) > 0 && atoi(e) < 100 ? atoi(e) : 90; }
    if (g_step > 0 && (up_pct == 90 ? p90 : work_pct(up_pct)) < STEPS[g_step - 1]) { if (++g_ok_frames > 120 && now - g_last_change >= g_up_hold) { g_step--; g_last_change = g_last_up = now; g_nwork = 0; g_nshown = 0; g_ok_frames = 0; LOG("[perf] adaptive frame rate: %.0f fps (frames p90 %.1f ms)", 1e9 / STEPS[g_step], p90 / 1e6); } }
    else g_ok_frames = 0;
}
static int64_t g_work_start, g_prev_present, g_pace, g_pq;
void dm_perf_frame_start(uint64_t pace_ns, uint64_t pq_ns) { g_work_start = perf_now(); g_pace = (int64_t)pace_ns; g_pq = (int64_t)pq_ns; }
void dm_perf_frame(double period) {
    int64_t p = period > 0 && period < 1 ? (int64_t)(period * 1e9) : 16666667, t = perf_now();
    (void)p; (void)gettid_;
    if (g_work_start) {
        int64_t w = g_prev_present ? t - g_prev_present - g_pace : t - g_work_start;
        int64_t pq = g_prev_present ? g_pq : 0, pace = g_step > 0 ? pq : 0;
        if (w > 0 && w < 250000000) adapt_frame(w - pace > 0 ? w - pace : 0, t);
        g_work_start = 0;
    }
    g_prev_present = t;
}
void dm_perf_window(ANativeWindow *w, double fps) { (void)w; if (fps > 0) LOG("[perf] window frame rate %.0f fps (the FIFO swapchain paces)", fps); }
__attribute__((weak)) double vk_refresh_ms(void) { return 0; }
__attribute__((weak)) double dm_nvn_present_hold_ms(void) { return 0; }
