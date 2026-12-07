// Host lifecycle: the graceful exit, for SIGTERM (a harness or `kill` ending a run) and oe::ExecuteProgram's hand-over to the next program (hle_oe.c). A player's quit (⌘Q, closing
// the window, exit()) is atexit's, and the iOS app has no termination callback: an iPhone ends the process only through the hand-over or without a word.
// In order: stop the background threads that write state (hlecount, DM_REC, cheats), pause audio, stop the pipeline prewarm and start the archive's write, drain graphics (at most
// EXIT_DRAIN_MS), wait for the archive's write within DM_QUIT_ARCH_MS of the start, the same time a quit gives it, then the continuation (then: execve of the next program) or _exit(0).
// The default action also exits in about 0.08 s (exit code 143); the value of this function is that order, exit code 0, the pipelines the run compiled kept, and the next program.
#include "hle.h"
#include <stdatomic.h>
#include <signal.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <dispatch/dispatch.h>
#else
#include <time.h>
#endif
void hlecount_flush(void); void dm_rec_finish(void);
__attribute__((weak)) void dm_session_events_end_quit(void) {}   // session_events.c provides the strong definition (t_pso_archive links hle_lifecycle.c alone)
// The drain waits for the NVN calls under way. One that compiles its pipeline can take seconds (a draw waiting in pso_get → arch_capture → MTLCompiler: the stall a harness stops a
// run for with SIGTERM), and before, the exit waited for it and ended at a 1.5 s fallback with nothing written: every SIGTERM run of Ocarina of Time without a window lost 400-500
// pipelines, built again at the next start (PR #2625). The drain runs beside the rest now and is waited for EXIT_DRAIN_MS; the archive's write goes on either way
enum { EXIT_DRAIN_MS = 1500, EXIT_LATE_MS = 500 };
static int ms_left(uint64_t t0, int budget_ms);
static _Atomic int g_exit_taken;   // the one path that ends the process: the exit itself, or the deadline if the exit is stuck
static void exit_end(void (*then)(void *), void *arg) {
    if (atomic_exchange(&g_exit_taken, 1)) for (;;) pause();   // the other path is ending the process (then may be execve under way: one runs it)
    dm_session_events_end_quit();
    if (then) then(arg);   // returns only if it failed (prog_exec logs why)
    _exit(0);
}
#if defined(DM_OHOS)
// The OHOS port's pre-restart teardown: flushes host state, drains graphics with a bounded timeout,
// writes the pipeline archive/cache, and RETURNS so ArkTS can invoke ApplicationContext.restartApp(want)
// cleanly on the main thread (reclaiming VA, guest threads, musl keys, and Vulkan state in a fresh process).
static _Atomic int g_teardown_done;
static _Atomic int g_td_drained;
static void *teardown_drain_thread(void *a) {
    (void)a;
    dm_gfx_suspend(1);
    atomic_store(&g_td_drained, 1);
    return NULL;
}
void dm_host_teardown(const char *why) {
    if (atomic_exchange(&g_teardown_done, 1)) return;   // already done: a second call is a no-op
    uint64_t t0 = now_ns(); LOG("received %s: teardown (preparing for restartApp)", why);
    atomic_store(&g_exit_taken, 1);   // a SIGTERM during teardown must not start a second shutdown
    hlecount_flush();                 // DM_HLECOUNT
    dm_rec_finish();                  // DM_REC: held state and buffered steps (hle_hid.c)
    dm_cheats_exit();                 // clean exit: no safe mode for cheats at next launch
    dm_audio_suspend(1);
    dm_gfx_quit_begin();              // stop prewarm compiles and start writing pipeline archive
    atomic_store(&g_td_drained, 0);
    pthread_t dr;
    if (pthread_create(&dr, NULL, teardown_drain_thread, NULL) == 0) {
        pthread_detach(dr);
        for (int left = ms_left(t0, EXIT_DRAIN_MS); left > 0 && !atomic_load(&g_td_drained); left = ms_left(t0, EXIT_DRAIN_MS)) {
            int step = left > 20 ? 20 : left;
            struct timespec ts = {step / 1000, (long)(step % 1000) * 1000000};
            nanosleep(&ts, NULL);
        }
        if (!atomic_load(&g_td_drained))
            LOG("[RED] teardown: graphics not suspended in %.1f s, continuing with archive write", EXIT_DRAIN_MS / 1e3);
    } else {
        dm_gfx_suspend(1);
    }
    int arch_budget = ms_left(t0, 2500);
    dm_gfx_quit(arch_budget);
    dm_session_events_end_quit();
    LOG("teardown done (%.3f s), ready for restartApp", (now_ns() - t0) / 1e9);
}
#endif
static int ms_left(uint64_t t0, int budget_ms) { int64_t left = budget_ms - (int64_t)((now_ns() - t0) / 1000000); return left > 0 ? (int)left : 0; }
#if defined(__APPLE__)
void dm_host_shutdown_then(const char *why, void (*then)(void *), void *arg) {
    static _Atomic int once; if (atomic_exchange(&once, 1)) return;
    uint64_t t0 = now_ns(); LOG("received %s: graceful exit", why);
    // Past every wait below (something else stuck): end the process all the same, and start the next program if the exit has not, so a hand-over does not become a quit
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(DM_QUIT_ARCH_MS + EXIT_LATE_MS) * NSEC_PER_MSEC), dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
        LOG("[RED] graceful exit not done in %.1f seconds, exiting at once", (DM_QUIT_ARCH_MS + EXIT_LATE_MS) / 1e3); exit_end(then, arg); });
    hlecount_flush();                               // DM_HLECOUNT: _exit does not run atexit, write a copy here
    dm_rec_finish();                                // DM_REC: the held state and the buffered steps (hle_hid.c)
    dm_cheats_exit();                               // a clean exit: no safe mode for the cheats at the next launch (atexit does not run either)
    dm_audio_suspend(1);
    dm_gfx_quit_begin();                            // no more prewarm compiles; what the pipeline archive holds starts writing now, beside the drain
    dispatch_semaphore_t drained = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{ dm_gfx_suspend(1); dispatch_semaphore_signal(drained); });
    if (dispatch_semaphore_wait(drained, dispatch_time(DISPATCH_TIME_NOW, (int64_t)ms_left(t0, EXIT_DRAIN_MS) * NSEC_PER_MSEC)))
        LOG("[RED] graceful exit: graphics not suspended in %.1f seconds (a draw under way, most often one compiling its pipeline): the pipeline archive is written all the same", EXIT_DRAIN_MS / 1e3);
    dm_gfx_quit(ms_left(t0, DM_QUIT_ARCH_MS));      // what the archive has not written yet, within the time a quit gives it
    LOG("graceful exit done (%.3f s)", (now_ns() - t0) / 1e9);
    exit_end(then, arg);
}
#else
// OHOS port: no GCD - the deadline runs on a thread of its own, the drain beside the rest on another, and the wait is a poll of the drain's atomic flag
static void (*g_exit_then)(void *); static void *g_exit_arg;
static void *exit_deadline(void *a) {   // the EXIT_LATE_MS deadline: ends the process if the exit is stuck, starting the next program if it has not
    (void)a;
    int left = DM_QUIT_ARCH_MS + EXIT_LATE_MS;
    struct timespec t = {left / 1000, (long)(left % 1000) * 1000000};
    while (nanosleep(&t, &t)) ;
    LOG("[RED] graceful exit not done in %.1f seconds, exiting at once", (DM_QUIT_ARCH_MS + EXIT_LATE_MS) / 1e3);
    exit_end(g_exit_then, g_exit_arg);   // does not return (_exit)
    return NULL;
}
static _Atomic int g_drained;
static void *drain_thread(void *a) {   // dm_gfx_suspend beside the rest, as the Apple side's dispatch_async block
    dm_gfx_suspend(1); atomic_store(&g_drained, 1);
    return NULL;
}
void dm_host_shutdown_then(const char *why, void (*then)(void *), void *arg) {
    static _Atomic int once; if (atomic_exchange(&once, 1)) return;
    uint64_t t0 = now_ns(); LOG("received %s: graceful exit", why);
    g_exit_then = then; g_exit_arg = arg;
    pthread_t th; if (!pthread_create(&th, NULL, exit_deadline, NULL)) pthread_detach(th);
    hlecount_flush();                               // DM_HLECOUNT: _exit does not run atexit, write a copy here
    dm_rec_finish();                                // DM_REC: the held state and the buffered steps (hle_hid.c)
    dm_cheats_exit();                               // a clean exit: no safe mode for the cheats at the next launch (atexit does not run either)
    dm_audio_suspend(1);
    dm_gfx_quit_begin();                            // no more prewarm compiles; what the pipeline archive holds starts writing now, beside the drain
    atomic_store(&g_drained, 0);
    pthread_t dr; if (pthread_create(&dr, NULL, drain_thread, NULL)) atomic_store(&g_drained, 1);   // could not start: wait inline below
    for (int left = ms_left(t0, EXIT_DRAIN_MS); left > 0 && !atomic_load(&g_drained); left = ms_left(t0, EXIT_DRAIN_MS)) {
        struct timespec t = {left / 1000, (long)(left % 1000) * 1000000}; nanosleep(&t, NULL);
    }
    if (!atomic_load(&g_drained))
        LOG("[RED] graceful exit: graphics not suspended in %.1f seconds (a draw under way, most often one compiling its pipeline): the pipeline archive is written all the same", EXIT_DRAIN_MS / 1e3);
    dm_gfx_quit(ms_left(t0, DM_QUIT_ARCH_MS));      // what the archive has not written yet, within the time a quit gives it
    LOG("graceful exit done (%.3f s)", (now_ns() - t0) / 1e9);
    exit_end(then, arg);
}
#endif
void dm_host_shutdown(const char *why) { dm_host_shutdown_then(why, NULL, NULL); }
#if !defined(__APPLE__)
static void *term_wait(void *a) {   // OHOS port: SIGTERM is blocked in every thread created after dm_term_install and taken here with sigwait
    sigset_t *s = a; int sig;
    for (;;) if (!sigwait(s, &sig) && sig == SIGTERM) dm_host_shutdown("SIGTERM");
}
#endif
void dm_term_install(void) {
#if defined(__APPLE__)
    signal(SIGTERM, SIG_IGN);                       // do not take the default action: hand over to the GCD signal source to wrap up on an ordinary thread
    static dispatch_source_t src;
    src = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0));
    dispatch_source_set_event_handler(src, ^{ dm_host_shutdown("SIGTERM"); });
    dispatch_resume(src);
#else
    static sigset_t s; sigemptyset(&s); sigaddset(&s, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &s, NULL);           // inherited by the threads created from here on (the guest's among them)
    pthread_t th; if (!pthread_create(&th, NULL, term_wait, &s)) pthread_detach(th);
#endif
}