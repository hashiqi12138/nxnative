#include <TargetConditionals.h>
// Crash state: prints the faulting address, pc, lr (converted to module-relative offsets) and the registers; dispatches page fault hooks.
// Only signal handling itself lives here: diagnostic features (probes / UI messages / sampling) are in diag.c, and this file does not depend on them (the graphics unit tests link only this file).
#include "dm.h"
#if defined(DM_OHOS)
// The app's stderr is a black hole on OHOS: crash.c writes its report with fprintf/fputc, so the same calls go to a
// line buffer that is emitted line by line. Signal-handler context: vsnprintf is async-safe, OH_LOG is not (it takes
// a lock, and a crash that happens while another thread holds it leaves on_crash stuck: Fast Fusion's SIGSEGV showed
// the system's signal_chain_handler firing over and over with no report of ours in between, which is what that looks
// like from outside). So the report goes to a descriptor this file opens once at install time, with write(2) only;
// hilog gets the same lines afterwards, for the case where the descriptor could not be opened.
#define CRASH_SHIM
#include <stdarg.h>
#include <stdio.h>
#include <fcntl.h>
#include <errno.h>
static int g_cs_fd = -1;                    // the crash report's own file, opened before any crash; -1 = none
static void cs_flush(void);
static void cs_emit(const char *s) {
    if (g_cs_fd >= 0) {                     // async-signal-safe: one write(2), no lock, no stdio, no hilog
        size_t n = strlen(s);
        while (n > 0) { ssize_t w = write(g_cs_fd, s, n); if (w <= 0) break; s += w; n -= (size_t)w; }
        write(g_cs_fd, "\n", 1);
        return;                             // hilog is not touched: OH_LOG_Print takes a lock, and the crash may have
    }                                       // happened while another thread held it - that is the hang this port
    dm_ohos_logv("%s", s);                  // showed: no report of ours, signal_chain_handler firing over and over
}
static __thread char g_cs_buf[2048];
static __thread int g_cs_n;
static void cs_flush(void) {
    if (g_cs_n > 0) { g_cs_buf[g_cs_n] = 0; cs_emit(g_cs_buf); g_cs_n = 0; }
}
static int cs_write(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(g_cs_buf + g_cs_n, sizeof g_cs_buf - g_cs_n, fmt, ap);
    va_end(ap);
    if (n < 0) return 0;
    if ((size_t)n >= sizeof g_cs_buf - g_cs_n) n = sizeof g_cs_buf - g_cs_n - 1;   // truncated
    g_cs_n += n;
    while (g_cs_n > 0) {   // emit every complete line; the tail stays buffered
        char *nl = memchr(g_cs_buf, '\n', g_cs_n);
        if (!nl) break;
        *nl = 0; cs_emit(g_cs_buf);
        g_cs_n -= (nl - g_cs_buf) + 1;
        memmove(g_cs_buf, nl + 1, g_cs_n);
    }
    return n;
}
#define fprintf(f, ...) cs_write(__VA_ARGS__)
#define fputc(c, f) cs_write("%c", (char)(c))
// fputs was not in this shim, and stderr is ((FILE*)0) here: crash_off writes every formatted address with
// fputs(b, stderr), so the report died on its first address line - the crash file held "[dm] CRASH sig=11" and
// nothing after it, every attempt (Fast Fusion). Anything that takes stderr must be in this list.
#define fputs(s, f) cs_write("%s", (s))
#define funlockfile(f) cs_flush()
#define ftrylockfile(f) (0)
#undef stderr
#define stderr ((FILE*)0)
#endif
#include "dm_uc.h"   // DM_UC_SS / DM_UC_ESR: the signal context's registers, the same on Apple and OHOS
#include <signal.h>
#include <dlfcn.h>
#include <sys/ucontext.h>
#include <unistd.h>
#include <sys/mman.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <stdatomic.h>
#include <time.h>
#if TARGET_OS_OSX
#include <crt_externs.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#endif

static _Atomic uint64_t g_watch_last_ns;
static _Atomic uint64_t g_watch_count;
static _Atomic uint32_t g_watch_tick;
static _Atomic int g_watch_pregame = 1;
static _Atomic int g_watch_stage_idx;
static char g_watch_stage[2][256] = {"startup", "startup"};
static unsigned g_watch_stall;
static _Atomic uint64_t g_frame_last_ns;
static _Atomic uint64_t g_frame_count;
static _Atomic uint64_t g_stall_log_ns;      // DM_STALL_LOG=<s> (default 10 s, 0 off): non-killing dump when presents stop while focused
static _Atomic int g_watch_started;
static void (*g_dump_hook)(void);
static void (*g_wait_dump)(void);
// Diagnostic settings the crash path reads. Parsed once in crash_install, while the process is healthy: getenv may
// allocate, and a fault that arrives while another thread holds the allocator's lock would leave the report stuck -
// the same class of stall as the fopen/dladdr calls this port already removed from the fault path.
static int g_crash_no_dladdr;
static char g_crash_peek[512];
#if defined(DM_OHOS) || defined(__ANDROID__) || (defined(__linux__) && !defined(__APPLE__))
// Host modules by address, collected at install time from /proc/self/maps (open/read at install is fine; the handler
// only walks the table). The stack scan uses this instead of dladdr: an address outside every guest module prints as
// "libdmhost.so+0x…" rather than stopping the report on the dynamic loader's lock. /proc/self/maps rather than
// dl_iterate_phdr, because <link.h> pulls in <elf.h>, whose Elf64_* typedefs collide with dm.h's own.
#include <fcntl.h>
#define HMOD_MAX 48
typedef struct { uintptr_t lo, hi; char name[64]; } hmod_t;
static hmod_t g_hmod[HMOD_MAX];
static int g_nhmod;
static void hmod_collect(void) {
    g_nhmod = 0;
    int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    char line[512]; int ln = 0;
    for (;;) {
        char c;
        ssize_t r = read(fd, &c, 1);              // one byte at a time, as region_at does: no allocation, no fgets
        if (r <= 0) break;
        if (c != '\n') { if (ln + 1 < (int)sizeof line) line[ln++] = c; continue; }
        line[ln] = 0; ln = 0;
        unsigned long long a, b; char perm[8], path[256];
        path[0] = 0;
        if (sscanf(line, "%llx-%llx %7s %*s %*s %*s %255s", &a, &b, perm, path) < 3) continue;
        if (perm[2] != 'x' || !path[0]) continue;  // executable ranges of a named file only
        const char *n = strrchr(path, '/');
        n = (n && n[1]) ? n + 1 : path;
        int k = 0;
        for (; k < g_nhmod; k++) if (!strcmp(g_hmod[k].name, n)) break;
        if (k == g_nhmod) {
            if (k >= HMOD_MAX) continue;
            snprintf(g_hmod[k].name, sizeof g_hmod[k].name, "%s", n);
            g_hmod[k].lo = (uintptr_t)a; g_hmod[k].hi = (uintptr_t)b; g_nhmod++;
        } else {
            if ((uintptr_t)a < g_hmod[k].lo) g_hmod[k].lo = (uintptr_t)a;
            if ((uintptr_t)b > g_hmod[k].hi) g_hmod[k].hi = (uintptr_t)b;
        }
    }
    close(fd);
}
static const hmod_t *hmod_of(uintptr_t a) {
    for (int i = 0; i < g_nhmod; i++) if (a >= g_hmod[i].lo && a < g_hmod[i].hi) return &g_hmod[i];
    return NULL;
}
#define CRASH_HOST_MODULES 1
#endif
__attribute__((weak)) void dm_session_events_end_crash_sig(int sig) { (void)sig; }   // session_events.c provides the strong definition (standalone tests link crash.c alone)
#ifndef dm_focus_seen
__attribute__((weak)) int dm_focus_seen(void) { return 1; }                          // hle_oe.c: 1 in focus with no library applet open
#endif
#ifndef guest_clock_frozen
__attribute__((weak)) int guest_clock_frozen(void) { return 0; }                     // hle_os.c: 1 while host-paused (background, keyboard, prepare, archive init, applet)
#endif

static uint64_t watch_now_ns(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static uint64_t stall_log_parse(const char *env) {
    if (!env) return 10000000000ull;
    char *end = NULL;
    long s = strtol(env, &end, 10);
    if (end == env || s <= 0) return 0;
    if (s > 3600) s = 3600;
    return (uint64_t)s * 1000000000ull;
}
typedef struct { int dumps; uint64_t active_since, dumped_frame, last_dump; } stall_log_state;
static int stall_log_check(stall_log_state *st, uint64_t frames, uint64_t last_ns, uint64_t now, uint64_t threshold_ns, int active, uint64_t *elapsed_ns) {
    if (!threshold_ns || !frames || st->dumps >= 4) return 0;
    if (!active) { st->active_since = 0; return 0; }
    if (!st->active_since) st->active_since = now;
    if (last_ns > now) return 0;
    uint64_t since = last_ns > st->active_since ? last_ns : st->active_since;
    if (now < since || now - since < threshold_ns) return 0;
    if (st->dumped_frame == frames) return 0;
    if (st->last_dump && now >= st->last_dump && now - st->last_dump < threshold_ns) return 0;
    st->dumps++; st->dumped_frame = frames; st->last_dump = now;
    if (elapsed_ns) *elapsed_ns = now - since;
    return 1;
}
static void *watchdog_main(void *arg);
static void watchdog_start(void) {
    if (atomic_exchange(&g_watch_started, 1)) return;
    pthread_t th;
    if (pthread_create(&th, NULL, watchdog_main, NULL)) { atomic_store(&g_watch_started, 0); die("watchdog thread"); }
    pthread_detach(th);
}
uint64_t crash_watch_progress_count(void) { return atomic_load(&g_watch_count); }
void crash_watch_progress(uint32_t tick, const char *stage) {
    int next = 1 - atomic_load(&g_watch_stage_idx);
    if (stage && *stage) snprintf(g_watch_stage[next], sizeof g_watch_stage[next], "%s", stage);
    atomic_store(&g_watch_tick, tick);
    atomic_store(&g_watch_stage_idx, next);
    atomic_fetch_add(&g_watch_count, 1);
    atomic_store(&g_watch_last_ns, watch_now_ns());
}
void crash_watch_frame(void) {
    atomic_store_explicit(&g_frame_last_ns, watch_now_ns(), memory_order_relaxed);
    atomic_fetch_add_explicit(&g_frame_count, 1, memory_order_release);
    if (atomic_load_explicit(&g_stall_log_ns, memory_order_relaxed) && !atomic_load_explicit(&g_watch_started, memory_order_acquire))
        watchdog_start();
    if (atomic_load(&g_watch_pregame)) crash_watch_progress(0, "present frame");
}
void crash_watch_pregame_done(void) { atomic_store(&g_watch_pregame, 0); }
void crash_watch_pregame_again(void) { atomic_store(&g_watch_pregame, 1); }   // Back from a run to the front end: count progress by presented frames again (diag.c)
void crash_dump_now(const char *why);
#if TARGET_OS_OSX
// Keep the output path as one argument: shell quoting breaks apostrophes and can
// execute path contents, and a command buffer can truncate a long path.
static int watch_sample(const char *path) {
    char pid[32];
    snprintf(pid, sizeof pid, "%d", (int)getpid());
    char *argv[] = {"/usr/bin/sample", pid, "1", "-f", (char *)path, NULL};
    posix_spawn_file_actions_t actions;
    int error = posix_spawn_file_actions_init(&actions);
    if (error) return -1;
    error = posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    if (!error) error = posix_spawn_file_actions_adddup2(&actions, STDOUT_FILENO, STDERR_FILENO);
    pid_t child;
    if (!error) error = posix_spawn(&child, argv[0], &actions, NULL, argv, *_NSGetEnviron());
    posix_spawn_file_actions_destroy(&actions);
    if (error) return -1;
    int status;
    pid_t waited;
    do { waited = waitpid(child, &status, 0); } while (waited < 0 && errno == EINTR);
    return waited == child && WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
}
#endif
static void *watchdog_main(void *arg) {
    (void)arg;
    pthread_setname_np("dm-watchdog");
    stall_log_state sl = {0};
    for (;;) {
        uint64_t sl_ns = atomic_load_explicit(&g_stall_log_ns, memory_order_relaxed);
        useconds_t slp = g_watch_stall ? 250000 : 1000000;
        if (sl_ns && sl_ns / 4000 < slp) slp = (useconds_t)(sl_ns / 4000 ? sl_ns / 4000 : 1000);
        usleep(slp);
        // Read the last progress time first, then read now: reading in the opposite order, if the game thread happens to record progress between the two reads, last is newer than now and now − last underflows as unsigned into "no progress since second 18446744073",
        // which is misjudged on the spot as a hang and exits (accept inv_drag_out, local load 11, the watchdog thread was switched out between the two reads). Reading this way gives last ≤ now; and if the clock ever wraps around it is not judged either
        uint64_t frames = atomic_load_explicit(&g_frame_count, memory_order_acquire);
        uint64_t frame_last = atomic_load_explicit(&g_frame_last_ns, memory_order_relaxed);
        uint64_t last = atomic_load(&g_watch_last_ns), now = watch_now_ns();
        uint64_t sl_el = 0;
        if (stall_log_check(&sl, frames, frame_last, now, sl_ns, dm_focus_seen() == 1 && !guest_clock_frozen(), &sl_el)) {
            LOG("[RED] freeze: no frame presented for %.1f s while focused (frames %llu); dumping state",
                (double)sl_el / 1e9, (unsigned long long)frames);
            crash_dump_now("no frame presented while focused");
        }
        if (last > now) continue;
        // Second-scale stall (progress has stopped for more than 1 second but has not yet reached the kill threshold): do not exit, dump what each thread is waiting on. When hitting a case of "only one frame every 2 seconds", the 15-second threshold cannot catch it and the log has nothing on what it is waiting for.
        // Dump only after entering a run; at most 3 dumps per process, at least 10 seconds between two dumps (the loading screen and the pause menu also stop ticks, do not let them flood the log)
        { static int dumps; static uint64_t last_dump, dumped_for;
          if (g_watch_stall && !atomic_load(&g_watch_pregame) && atomic_load(&g_watch_tick) > 0 && now - last >= 1000000000ull && now - last < (uint64_t)g_watch_stall * 1000000000ull
              && dumps < 3 && dumped_for != last && (!last_dump || now - last_dump >= 10000000000ull)) { dumps++; last_dump = now; dumped_for = last; crash_dump_now("progress stalled for over 1 second"); } }
        if (g_watch_stall && now - last >= (uint64_t)g_watch_stall * 1000000000ull) {
            uint64_t sec = (now - last) / 1000000000ull;
            int idx = atomic_load(&g_watch_stage_idx);
            LOG("[RED] watchdog: no progress since second %llu, stuck at tick %u / stage %s", (unsigned long long)sec,
                atomic_load(&g_watch_tick), g_watch_stage[idx]);
            if (g_dump_hook) g_dump_hook();
            if (g_wait_dump) g_wait_dump();   // State of all blocking wait points on the graphics side (registered when nvn_mtl.m initializes)
#if TARGET_OS_OSX
            { const char *d = getenv("DM_WATCH_SAMPLE");   // Mac diagnostics: when stuck, sample itself for 1 second and write the thread stacks to this path
              if (d) { if (watch_sample(d)) LOG("watchdog: sampling failed"); else LOG("watchdog: thread stacks written to %s", d); } }
#endif
            dm_session_events_end_crash_sig(SIGALRM);
            _exit(128 + SIGALRM);
        }
    }
    return NULL;
}
// Format an address for crash dumps: guest module offset, host symbol offset, or (when iOS redacts or omits the symbol) image basename + image offset + raw PC.
int crash_fmt_addr(char *buf, size_t cap, const char *tag, uint64_t a, const module_t *m, const Dl_info *di) {
    const char *sep = (tag && *tag) ? "=" : "";
    if (!tag) tag = "";
    if (m) return snprintf(buf, cap, " %s%s%s+%#llx", tag, sep, m->name, (unsigned long long)(a - (uint64_t)m->base));
    if (di && di->dli_sname && strcmp(di->dli_sname, "<redacted>") != 0)
        return snprintf(buf, cap, " %s%s%s+%#lx", tag, sep, di->dli_sname, (unsigned long)(a - (uint64_t)di->dli_saddr));
    if (di && di->dli_fname && *di->dli_fname) {
        const char *slash = strrchr(di->dli_fname, '/');
        const char *img = (slash && slash[1]) ? slash + 1 : di->dli_fname;
        return snprintf(buf, cap, " %s%s%s+%#lx(%#llx)", tag, sep, img, (unsigned long)(a - (uint64_t)di->dli_fbase), (unsigned long long)a);
    }
    return snprintf(buf, cap, " %s%s%#llx", tag, sep, (unsigned long long)a);
}
static void crash_off_to(FILE *f, const char *tag, uint64_t a, int is_ra) {
    module_t *m = module_of((void *)a);
    // dladdr walks the dynamic loader's module list under its lock, which is not signal-handler safe: a thread
    // holding that lock when the fault arrived leaves the report stuck here - the Fast Fusion crash file stopped at
    // "[dm] CRASH sig=11" with no addr/pc/lr line, this call being the first thing after it. On this port the host
    // ranges were collected at install, so a host address becomes "libdmhost.so+0x…" without the lock. Apple has no
    // such table here and keeps dladdr, with DM_VK_CRASH_NO_DLADDR (read once at install: getenv may allocate) able
    // to skip it.
    char b[256];
#if defined(CRASH_HOST_MODULES)
    const hmod_t *hm = m ? NULL : hmod_of((uintptr_t)(is_ra && a ? a - 1 : a));
    if (hm) snprintf(b, sizeof b, " %s%s%s+%#llx", tag && *tag ? tag : "", tag && *tag ? "=" : "",
                     hm->name, (unsigned long long)(a - hm->lo));
    else crash_fmt_addr(b, sizeof b, tag, a, m, NULL);
#else
    Dl_info di;
    // Return addresses point one instruction past the call (bl/blr); for a noreturn call at the end of a function
    // (die/abort, diag_abort), a lands at +0 of the next symbol in .text, so look up a - 1 for host symbolization.
    int have = !m && !g_crash_no_dladdr && dladdr((void *)(is_ra && a ? a - 1 : a), &di);
    crash_fmt_addr(b, sizeof b, tag, a, m, have ? &di : NULL);
#endif
    fputs(b, f);
}
void crash_off(const char *tag, uint64_t a) {   // Also used by diag.c
#define off crash_off
    crash_off_to(stderr, tag, a, 0);
}
// Frame pointer backtrace: x29 chain [fp]=previous frame's fp, [fp+8]=return address; only 8-byte aligned, monotonically increasing frames are walked.
// Each frame is read with vm_read_overwrite, which fails instead of faulting: code built without frame pointers keeps data in x29 (STEINS;GATE RE:BOOT's main+0x38921c: x29 = 0x430),
// and a probe's backtrace there used to crash the host
void dm_backtrace_to(FILE *f, uint64_t fp) {
    fputs("[dm] bt:", f);
    for (int i = 0; i < 32 && fp && !(fp & 7); i++) {
        uint64_t w[2]; vm_size_t got = 0;
        if (vm_read_overwrite(mach_task_self(), (vm_address_t)fp, sizeof w, (vm_address_t)w, &got) != KERN_SUCCESS || got != sizeof w) break;
        uint64_t nfp = w[0], ra = w[1];
        crash_off_to(f, "", ra, 1);
        if (nfp <= fp) break;
        fp = nfp;
    }
    fputc('\n', f);
}
void dm_backtrace(uint64_t fp) { dm_backtrace_to(stderr, fp); }
// ---------- Page fault hooks (write-protect dirty page tracking) ----------
// Called in registration order before on_crash prints the crash state; returning 1 = handled (return directly and re-execute the faulting instruction); the crash path is taken only when all return 0.
// Hooks run in signal handler context: only table lookups / atomic operations / mprotect are allowed, no memory allocation and no locking.
#define MAX_FAULT_HOOK 4
static int (*g_fault_hook[MAX_FAULT_HOOK])(void *addr, int is_write, void *uc);
static void (*g_write_prep[MAX_FAULT_HOOK])(void *addr, size_t len);
static int g_nfault_hook, g_nwrite_prep;
void dm_fault_hook_register(int (*fn)(void *addr, int is_write, void *uc)) {
    if (g_nfault_hook >= MAX_FAULT_HOOK) die("too many page fault hooks");
    g_fault_hook[g_nfault_hook++] = fn;
}
static void (*g_res_report)(uint32_t tick, const char *why);   // Resource count callback (registered by the graphics layer, called by diag.c per tick / event)
void dm_res_report_register(void (*fn)(uint32_t tick, const char *why)) { g_res_report = fn; }
void (*dm_res_report_cb(void))(uint32_t, const char *) { return g_res_report; }
void dm_guest_write_prep_register(void (*fn)(void *addr, size_t len)) {
    if (g_nwrite_prep >= MAX_FAULT_HOOK) die("too many host pre-write hooks");
    g_write_prep[g_nwrite_prep++] = fn;
}
// Called before the host itself writes guest memory (read() straight into a guest buffer, etc.): for a system call a write-protected page does not trigger a page fault but returns EFAULT
void dm_guest_write_prepare(void *addr, size_t len) { for (int i = 0; i < g_nwrite_prep; i++) g_write_prep[i](addr, len); }

// The diagnostics module (the probes in diag.c) and the thread state dump (hle_thread.c) each register themselves here: a unit test that links only this file does not depend on them
static int (*g_trap_hook)(ucontext_t *uc);
void crash_set_trap_hook(int (*fn)(ucontext_t *uc)) { g_trap_hook = fn; }
void crash_set_dump_hook(void (*fn)(void)) { g_dump_hook = fn; }
void crash_set_wait_dump(void (*fn)(void)) { g_wait_dump = fn; }
// Dump the current state on demand (without exiting): the iOS app has no no-progress watchdog, so when the smoke test fails it sends dump through DM_LOG_PORT to trigger this -- what each guest thread is waiting on + the graphics-side wait points, the same thing the watchdog prints
void crash_dump_now(const char *why) { fprintf(stderr, "[dm] state dump (%s): tick %u / stage %s\n", why, atomic_load(&g_watch_tick), g_watch_stage[atomic_load(&g_watch_stage_idx)]); if (g_dump_hook) g_dump_hook(); if (g_wait_dump) g_wait_dump(); }
// Only the first crashing thread prints its state: when several threads crash at once (Unity's job threads often do), the dumps used to interleave and the process hung in the dump without exiting.
// Later threads stop in pause() until the process exits; the first thread re-entering (crashing again while printing, or the SIGALRM of the 15 s safety below) exits at once.
static _Atomic uintptr_t g_crash_owner;
static void crash_gate(int sig) {
    uintptr_t me = (uintptr_t)pthread_self(), none = 0;
    if (atomic_compare_exchange_strong(&g_crash_owner, &none, me)) { alarm(15); return; }
    if (none == me) _exit(128 + sig);
    for (;;) pause();
}
__attribute__((weak)) void dm_gfx_addr_note(uint64_t a, char *note, size_t n) { (void)a; if (n) note[0] = 0; }   // nvn_mtl.m provides the strong definition
__attribute__((weak)) void dm_vm_census(FILE *f) { (void)f; }   // memstat.m provides the strong definition (tests that link crash.c alone have none)
// vn_dirty.c describes a fault its hook declined: which pools cover the address, page states, and the kernel's view.
// Weak, so a build without the dirty tracker (or a standalone test) links and simply records nothing.
__attribute__((weak)) void nvn_dirty_describe_fault(void *addr, char *out, size_t cap) { (void)addr; if (cap) out[0] = 0; }
#define dm_dirty_fault_note nvn_dirty_describe_fault
#if defined(DM_OHOS)
static void dm_vm_census_shim(FILE *f) { (void)f; }   // OHOS: memstat.m is not built (Apple-only); the census would have nowhere to go anyway
#define dm_vm_census dm_vm_census_shim
#endif
static int crash_read_u64(uint64_t base, int64_t byte_off, uint64_t *out) {
    if (byte_off < 0) {
        uint64_t d = (uint64_t)(-byte_off);
        if (base < d) return 0;
        base -= d;
    } else {
        uint64_t d = (uint64_t)byte_off;
        if (base > UINT64_MAX - d) return 0;
        base += d;
    }
    vm_size_t got = 0;
    return vm_read_overwrite(mach_task_self(), (vm_address_t)base, sizeof *out, (vm_address_t)out, &got) == KERN_SUCCESS && got == sizeof *out;
}
// Stack dump and scan: read every word through vm_read_overwrite so a crash near the top of a big stack
// (sp = top - 16 after dm_bigstack_enter) or a stack guard page does not fault again inside on_crash,
// truncating the dump, skipping dm_vm_census / g_dump_hook, and replacing the exit signal with SIGBUS (138).
void crash_dump_stack(FILE *f, uint64_t fp, uint64_t sp) {
    // The frame just popped (when a return address was overwritten, the bad value and the leftovers of whatever overwrote it sit below sp)
    fprintf(f, "[dm] fp=%#llx  0x100 bytes below sp:", (unsigned long long)fp);
    for (int i = -32; i < 0 && sp && !(sp & 7); i++) {
        uint64_t v = 0;
        if (crash_read_u64(sp, (int64_t)i * 8, &v)) fprintf(f, "%s%llx", (i + 32) % 4 ? " " : "\n[dm]   ", (unsigned long long)v);
        else fprintf(f, "%s?", (i + 32) % 4 ? " " : "\n[dm]   ");
    }
    fputc('\n', f);
    // Stack scan: when the frame chain is broken (a return address was overwritten, pc = lr lands on garbage) the backtrace prints nothing; scan 512 words up from sp and list everything that resolves to a module / host symbol (nearest callers first)
    int n = 0, seen_above = 0;
    fprintf(f, "[dm] stack scan sp=%#llx:", (unsigned long long)sp);
    for (int i = -32; i < 512 && n < 24 && sp && !(sp & 7); i++) {
        uint64_t v = 0;
        if (!crash_read_u64(sp, (int64_t)i * 8, &v)) {
            if (i >= 0 && seen_above) break;
            continue;
        }
        if (i >= 0) seen_above = 1;
        if (v < 0x100000000ull || (v & 3)) continue;
        int mod = -1; for (int k = 0; k < g_nmod; k++) { uint64_t b = (uint64_t)(uintptr_t)g_mod[k].base; if (v >= b && v < b + g_mod[k].size) mod = k; }
        if (mod >= 0) { fprintf(f, " [%+d]%s+%#llx", i * 8, g_mod[mod].name, (unsigned long long)(v - (uint64_t)(uintptr_t)g_mod[mod].base)); n++; }
#if defined(CRASH_HOST_MODULES)
        // A host address: the module ranges collected at install, not dladdr (see hmod_collect). "libdmhost.so+off"
        // names the library and the offset; the symbol is in the map file, and no lock is taken here.
        else { const hmod_t *hm = hmod_of((uintptr_t)v); if (hm) { fprintf(f, " [%+d]%s+%#llx", i * 8, hm->name, (unsigned long long)(v - hm->lo)); n++; } }
#else
        else { Dl_info di; if (dladdr((void *)v, &di) && di.dli_sname && di.dli_fname && strstr(di.dli_fname, "dmhost")) { fprintf(f, " [%+d]%s+%#llx", i * 8, di.dli_sname, (unsigned long long)(v - (uint64_t)di.dli_saddr)); n++; } }
#endif
    }
    fputc('\n', f);
}
static struct sigaction g_prev_segv;

#if defined(DM_OHOS)
typedef struct {
    bool (*sca_sigaction)(int, siginfo_t *, void *);
    sigset_t sca_mask;
    uint64_t sca_flags;
} dm_sigchain_action_t;
static bool dm_sigchain_fault(int sig, siginfo_t *si, void *uc_) {
    if (sig != SIGSEGV && sig != SIGBUS) return false;
    ucontext_t *uc = (ucontext_t *)uc_;
    int is_write = (int)((DM_UC_ESR(uc) >> 6) & 1);
    for (int i = 0; i < g_nfault_hook; i++)
        if (g_fault_hook[i](si->si_addr, is_write, uc)) return true;
    return false;
}
#endif

static void on_crash(int sig, siginfo_t *si, void *uc_) {
    ucontext_t *uc = uc_;
    // The first thing that happens, before any hook or lock: one write(2) to the report's own descriptor. If a crash
    // leaves no line at all from here, the handler itself was never entered (the system's chain took it instead), which
    // is a different fault from one that happens inside the report.
#if defined(DM_OHOS)
    if (g_cs_fd >= 0) {
        // Log only the first 4 handled faults so normal nvn_dirty write-protection faults
        // never exhaust the counter before a real crash arrives.
        static _Atomic int pre_seen; int pn = atomic_fetch_add(&pre_seen, 1);
        if (pn < 4) {
            char h[128]; int hn = snprintf(h, sizeof h, "=== on_crash sig=%d tid=%d n=%d ===\n", sig, (int)gettid(), pn + 1);
            if (hn > 0) { ssize_t w = write(g_cs_fd, h, (size_t)hn); (void)w; }
        }
    }
#endif
    if (sig == SIGTRAP && g_trap_hook && g_trap_hook(uc)) return;
    if (sig == SIGSEGV || sig == SIGBUS) {
        int is_write = (int)((DM_UC_ESR(uc) >> 6) & 1);   // The WnR bit of ESR
        for (int i = 0; i < g_nfault_hook; i++) if (g_fault_hook[i](si->si_addr, is_write, uc)) return;
#if defined(DM_OHOS)
        // Every fault hook declined this address, so this is a real crash. Record what the dirty tracker saw while
        // its tables are still as the fault left them: which pools cover the address, each page's state and pin
        // count, whether the kernel says the page is writable, and the mprotect counters. Fast Fusion's fault
        // (a 64-byte copy into a readable page) needs exactly this to tell "a page this module protected and lost
        // track of" from "a write fault on a page nobody protected".
        if (g_cs_fd >= 0 && dm_dirty_fault_note) {
            char d[512]; dm_dirty_fault_note(si->si_addr, d, sizeof d);
            char l[640]; int ln = snprintf(l, sizeof l, "[dirty]%s\n", d);
            if (ln > 0) { ssize_t w = write(g_cs_fd, l, (size_t)ln); (void)w; }
        }
#endif
    }
#if defined(DM_OHOS)
    if (g_cs_fd >= 0) {
        static _Atomic int real_seen; int rn = atomic_fetch_add(&real_seen, 1);
        if (rn < 16) {
            char r[256];
            int rlen = snprintf(r, sizeof r,
                "[raw-crash] sig=%d tid=%d n=%d addr=%#llx pc=%#llx lr=%#llx sp=%#llx\n",
                sig, (int)gettid(), rn + 1,
                (unsigned long long)(uintptr_t)(si ? si->si_addr : NULL),
                (unsigned long long)DM_UC_SS(uc)->__pc,
                (unsigned long long)DM_UC_SS(uc)->__lr,
                (unsigned long long)DM_UC_SS(uc)->__sp);
            if (rlen > 0) { ssize_t w = write(g_cs_fd, r, (size_t)rlen); (void)w; }
        }
    }
#endif
    crash_gate(sig);
#if defined(DM_OHOS)
    // Report progress markers to the crash file as they happen, not only when a line completes. The report is built
    // with fprintf calls that end in one \n at the very end (cs_write holds a line in its buffer until then), so a
    // process that dies mid-report - Fast Fusion: the freeze/abort SIGABRT arrived before the final newline - left
    // g_cs_buf holding everything and the file showed nothing after the heartbeat. cs_flush() writes what is there.
    if (g_cs_fd >= 0) {
        char m[64]; int mn = snprintf(m, sizeof m, "[gate] sig=%d tid=%d entered report path\n", sig, (int)gettid());
        if (mn > 0) { ssize_t w = write(g_cs_fd, m, (size_t)mn); (void)w; }
    }
#endif
    dm_session_events_end_crash_sig(sig);
    // The stderr lock may be held by another thread (stuck or suspended): the fprintf below would hang with it, the time limit's SIGALRM could not end the run, and the log would get nothing.
    // If it still cannot be taken after 1 s, write a single line with write() (pc / lr as module offsets) and exit. When this thread itself holds the lock, ftrylockfile still succeeds (file locks are recursive), unaffected
    for (int i = 0; ftrylockfile(stderr); i++) {
        if (i < 100) { usleep(10000); continue; }
        char b[256]; int n = snprintf(b, sizeof b, "[dm] CRASH sig=%d (stderr held for 1 s, no dump)", sig);
        uint64_t at[2] = {DM_UC_SS(uc)->__pc, DM_UC_SS(uc)->__lr};
        for (int k = 0; k < 2; k++) { module_t *m = module_of((void *)at[k]);
            n += m ? snprintf(b + n, sizeof b - n, " %s=%s+%#llx", k ? "lr" : "pc", m->name, at[k] - (uint64_t)m->base) : snprintf(b + n, sizeof b - n, " %s=%#llx", k ? "lr" : "pc", at[k]); }
        n += snprintf(b + n, sizeof b - n, "\n");
        if (write(2, b, (size_t)n) < 0) {}
        _exit(128 + sig);
    }
    funlockfile(stderr);
    // Every part of the report ends in \n now, so cs_write emits it as it is written: a report interrupted midway
    // (the abort that ends a freeze killed this path before its final newline, Fast Fusion) still leaves every
    // completed line in the file, and [flush] marks how far it got.
    fprintf(stderr, "[dm] CRASH sig=%d\n", sig); cs_flush();
    off("addr", (uint64_t)si->si_addr); off("pc", DM_UC_SS(uc)->__pc); crash_off_to(stderr, "lr", DM_UC_SS(uc)->__lr, 1); cs_flush();
    fprintf(stderr, " sp=%#llx\n", DM_UC_SS(uc)->__sp); cs_flush();
    for (int i = 0; i < 29; i++) fprintf(stderr, "x%d=%#llx%s", i, DM_UC_SS(uc)->__x[i], i % 6 == 5 ? "\n" : " ");
    fprintf(stderr, "\n");
    // What the registers point at: the first six words of each readable target (read with vm_read_overwrite, which fails instead of faulting); a word inside a module prints as a module offset, so an object's vtable names its class
    for (int i = 0; i < 29; i++) {
        uint64_t a = DM_UC_SS(uc)->__x[i], w[6]; vm_size_t got = 0;
        if (a < 0x100000000ull || (a & 7) || vm_read_overwrite(mach_task_self(), (vm_address_t)a, sizeof w, (vm_address_t)w, &got) != KERN_SUCCESS || got != sizeof w) continue;
        fprintf(stderr, "[dm] *x%d:", i);
        for (int k = 0; k < 6; k++) off("", w[k]);
        fputc('\n', stderr);
    }
    // What the graphics layer knows of the addresses in the registers (dm_gfx_addr_note: the memory pool, a texture's storage, a GPU write the host recorded on the page). A game's own
    // data overwritten with float words (PRAGMATA's render command lists) asks whether the GPU or a host copy wrote there
    for (int i = 0; i < 29; i++) {
        uint64_t a = DM_UC_SS(uc)->__x[i]; char note[512]; note[0] = 0;
        if (a < 0x100000000ull) continue;
        dm_gfx_addr_note(a, note, sizeof note);
        if (note[0]) fprintf(stderr, "[dm] x%d %#llx:%s\n", i, (unsigned long long)a, note);
    }
    // DM_CRASH_PEEK="sp+0x248*,x22-0x20": 0x100 bytes at each address, given as sp or a register plus or minus an offset, a trailing * reading the pointer stored there first
    // (PRAGMATA's render function keeps its current draw item at sp + 0x248: the item and what it points at tell where a bad pointer came from); with what the graphics layer knows of it
    // The string was copied at install: getenv allocates and is not safe in the handler.
    if (g_crash_peek[0]) {
        char spec[512]; snprintf(spec, sizeof spec, "%s", g_crash_peek);
        for (char *tok = strtok(spec, ","); tok; tok = strtok(NULL, ",")) {
            uint64_t a = 0; char *p = tok;
            if (!strncmp(p, "sp", 2)) { a = DM_UC_SS(uc)->__sp; p += 2; }
            else if (*p == 'x') { long r = strtol(p + 1, &p, 10); if (r < 0 || r > 28) continue; a = DM_UC_SS(uc)->__x[r]; }
            else continue;
            if (*p == '+' || *p == '-') { long long d = strtoll(p, &p, 0); a += (uint64_t)d; }
            if (*p == '*') { uint64_t v = 0; vm_size_t got = 0; if (vm_read_overwrite(mach_task_self(), (vm_address_t)a, 8, (vm_address_t)&v, &got) != KERN_SUCCESS || got != 8) { fprintf(stderr, "[dm] peek %s: %#llx unreadable\n", tok, (unsigned long long)a); continue; } a = v; }
            uint64_t w[32]; vm_size_t got = 0; char note[512]; note[0] = 0;
            if (vm_read_overwrite(mach_task_self(), (vm_address_t)a, sizeof w, (vm_address_t)w, &got) != KERN_SUCCESS || got != sizeof w) { fprintf(stderr, "[dm] peek %s: %#llx unreadable\n", tok, (unsigned long long)a); continue; }
            dm_gfx_addr_note(a, note, sizeof note);
            fprintf(stderr, "[dm] peek %s = %#llx:%s", tok, (unsigned long long)a, note);
            for (int k = 0; k < 32; k++) { if (!(k % 4)) fprintf(stderr, "\n[dm]   +%#04x", k * 8); off("", w[k]); }
            fputc('\n', stderr);
        }
    }
    dm_backtrace(DM_UC_SS(uc)->__fp);
    crash_dump_stack(stderr, DM_UC_SS(uc)->__fp, DM_UC_SS(uc)->__sp);
    // How full the address space is: an allocation that found no room (a thread's stack, a realloc, a Metal heap) aborts with the footprint far below the memory limit (issue #2444)
    dm_vm_census(stderr);
    if (g_dump_hook) g_dump_hook();
#if defined(DM_OHOS)
    if (sig == SIGSEGV && (g_prev_segv.sa_flags & SA_SIGINFO) && g_prev_segv.sa_sigaction && g_prev_segv.sa_sigaction != on_crash) {
        sigaction(SIGSEGV, &g_prev_segv, NULL);
        g_prev_segv.sa_sigaction(sig, si, uc_);
    }
#endif
    _exit(128 + sig);
}
// The signal alternate stack is per thread: every guest thread must call this when it starts running (only then can the crash state be printed on the alternate stack on a stack overflow)
// The alternate stack is released when the thread exits: the pthread key destructor is called at thread exit (disable the alternate stack first, then free). The game frequently starts short-lived threads, and without releasing each one leaks 64 KiB.
static pthread_key_t g_altstack_key;
static pthread_once_t g_altstack_once = PTHREAD_ONCE_INIT;
static void altstack_free(void *p) { stack_t off = {.ss_flags = SS_DISABLE}; sigaltstack(&off, 0); free(p); }
static void altstack_key_init(void) { if (pthread_key_create(&g_altstack_key, altstack_free)) die("altstack key"); }
void crash_thread_init(void) {
    pthread_once(&g_altstack_once, altstack_key_init);
    if (pthread_getspecific(g_altstack_key)) return;                 // Repeated calls on the same thread do not allocate again
    stack_t ss = {.ss_sp = malloc(65536), .ss_size = 65536}; sigaltstack(&ss, 0);
    pthread_setspecific(g_altstack_key, ss.ss_sp);
}
void crash_install(void) {
    crash_thread_init();
    // Everything the fault path reads from the environment, read once here while it is safe to allocate.
    { const char *e = getenv("DM_VK_CRASH_NO_DLADDR"); g_crash_no_dladdr = e && atoi(e) != 0; }
    { const char *e = getenv("DM_CRASH_PEEK"); if (e) snprintf(g_crash_peek, sizeof g_crash_peek, "%s", e); }
#if defined(CRASH_HOST_MODULES)
    hmod_collect();   // host module ranges for the stack scan; dl_iterate_phdr takes the loader's lock, not the handler's
#endif
#if defined(DM_OHOS)
    // Open the crash report's file now, while the process is healthy: on_crash then only calls write(2), which needs
    // no lock and cannot fault on a stdio buffer. DM_ROOT is the game's folder (front_ohos.c sets it); without it the
    // report goes to hilog alone, which is where this port used to lose it.
    if (g_cs_fd < 0) {
        const char *root = getenv("DM_ROOT");
        if (root && *root) {
            char p[1024];
            snprintf(p, sizeof p, "%s/crash.txt", root);
            g_cs_fd = open(p, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0666);
        }
    }
    // Prove the crash path works now, while the process is healthy and hilog is safe to use. The report has no other
    // way to announce itself: a broken descriptor used to show up only as a crash that left no file, which looks
    // exactly like a crash the handler never saw (Fast Fusion, five rounds of it). This line says the descriptor is
    // open and writable, and a [RED] in hilog says why it is not.
    if (g_cs_fd >= 0) {
        const char *ready = "[crash-ready] crash.txt open; a crash from here writes here\n";
        ssize_t w = write(g_cs_fd, ready, strlen(ready)); (void)w;
        LOG("[dm] crash report -> %s", getenv("DM_ROOT") ? "DM_ROOT/crash.txt" : "unset");
    } else {
        LOG("[RED] crash report file unavailable (DM_ROOT=%s, errno %d): a crash will reach hilog only",
            getenv("DM_ROOT") ? getenv("DM_ROOT") : "unset", errno);
    }
#endif
    struct sigaction sa = {.sa_sigaction = on_crash, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigaction(SIGALRM, &sa, 0);
    // Killing watchdogs are turned on only when a test explicitly sets DM_WATCH / DM_WATCH_STALL: the product (the player launches from the desktop, no environment variables) turns on neither.
    // Found by reading the code: iOS main.m did setenv DM_WATCH=30 by default → the player's launch was killed by SIGALRM at 30 s; the no-progress watchdog defaulted to 15 s → the pause menu (ticks stopped) was killed at 15 s.
    // DM_STALL_LOG (default 10 s, 0 off) is non-killing, armed lazily on the first presented frame, and held off whenever unfocused, behind a library applet, or host-paused (issue #2886).
    atomic_store_explicit(&g_stall_log_ns, stall_log_parse(getenv("DM_STALL_LOG")), memory_order_relaxed);
    const char *watch = getenv("DM_WATCH"), *stall = getenv("DM_WATCH_STALL");
    if (watch) alarm(atoi(watch));
    if (watch || stall) {
        g_watch_stall = stall && atoi(stall) > 0 ? (unsigned)atoi(stall) : 15;
        atomic_store(&g_watch_last_ns, watch_now_ns());
        watchdog_start();
    }
    sigaction(SIGSEGV, &sa, &g_prev_segv); sigaction(SIGBUS, &sa, 0); sigaction(SIGILL, &sa, 0); sigaction(SIGTRAP, &sa, 0);
#if defined(DM_OHOS)
    {
        static int sigchain_added;
        if (!sigchain_added) {
            typedef void (*add_special_fn)(int, dm_sigchain_action_t *);
            add_special_fn add_sp = (add_special_fn)dlsym(RTLD_DEFAULT, "add_special_signal_handler");
            if (add_sp) {
                dm_sigchain_action_t act;
                memset(&act, 0, sizeof act);
                act.sca_sigaction = dm_sigchain_fault;
                sigemptyset(&act.sca_mask);
                add_sp(SIGSEGV, &act);
                add_sp(SIGBUS, &act);
                sigchain_added = 1;
                LOG("[dm] sigchain: registered fault hook ahead of DFX_SignalHandler");
            } else {
                LOG("[dm] sigchain: add_special_signal_handler unavailable (using sigaction)");
            }
        }
    }
#endif
    // abort() too (an assertion or an uncaught exception in the host or a framework): Big Brain Academy: Brain vs. Brain died once with SIGABRT 11 minutes into a run with nothing
    // in the log and no crash report, so where it came from was lost
    sigaction(SIGABRT, &sa, 0);
}
#if defined(DM_OHOS)
void dm_crash_ensure_installed(void) {
    struct sigaction cur;
    if (sigaction(SIGSEGV, NULL, &cur) == 0 && cur.sa_sigaction != on_crash) {
        Dl_info di = {0};
        if (cur.sa_sigaction) dladdr((void *)cur.sa_sigaction, &di);
        LOG("[RED] SIGSEGV handler overwritten (%p %s+%#llx); restoring on_crash",
            (void *)cur.sa_sigaction, di.dli_fname ? di.dli_fname : "?",
            (unsigned long long)(cur.sa_sigaction && di.dli_fbase ? (uintptr_t)cur.sa_sigaction - (uintptr_t)di.dli_fbase : 0));
        if ((cur.sa_flags & SA_SIGINFO) && cur.sa_sigaction) g_prev_segv = cur;
        struct sigaction sa = {.sa_sigaction = on_crash, .sa_flags = SA_SIGINFO | SA_ONSTACK};
        sigaction(SIGSEGV, &sa, NULL);
    }
}
#endif
