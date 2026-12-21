// The HAP's native module (libdmhost.so) and the only place ArkTS talks to the game host: the XComponent's surface, the start call,
// the virtual gamepad feed, and (later) lifecycle. Everything else lives in the host itself (dm/host, dm/gfx) and in front_ohos.c.
#include <napi/native_api.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "dm_input.h"

void dm_ohos_front_set_surface(uint64_t surface_id, int w, int h);
void dm_ohos_front_surface_lost(void);
void dm_ohos_game_start(const char *root, const char *save, const char *temp);
void dm_ohos_prepare_exit(const char *why);
void dm_ohos_demo_start(void);
void dm_ohos_demo_stop(void);
// ohos_diag.c: live telemetry, log ring buffer, build info, and on-demand state dump
napi_value js_get_diag_stats(napi_env env, napi_callback_info info);
napi_value js_get_recent_logs(napi_env env, napi_callback_info info);
napi_value js_get_build_info(napi_env env, napi_callback_info info);
napi_value js_dump_state(napi_env env, napi_callback_info info);
// hle_lifecycle.c: the graceful exit — flushes the save counter, recording, cheats, audio, and drains the graphics
// pipeline before the process ends. Declared here because the host's hle.h is not on this file's include path.
void dm_host_shutdown(const char *why);
static void dm_demo_start(void) { dm_ohos_demo_start(); }
static void dm_demo_stop(void) { dm_ohos_demo_stop(); }

static void logi(const char *m, ...);

static int arg_str(napi_env env, napi_value v, char *out, size_t cap) {
    size_t n = 0;
    if (!v || napi_get_value_string_utf8(env, v, out, cap, &n) != napi_ok) { if (cap) out[0] = 0; return -1; }
    return 0;
}
static long long arg_num(napi_env env, napi_value v) {
    double d = 0; if (v) napi_get_value_double(env, v, &d); return (long long)d;
}

// setSurfaceId(surfaceId: string, width: number, height: number): the XComponent's onLoad / onAreaChange
static napi_value js_set_surface(napi_env env, napi_callback_info info) {
    napi_value argv[3] = {0}; size_t argc = 3, n = 0; napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    napi_value undef; napi_get_undefined(env, &undef);
    char id[32] = {0};
    if (arg_str(env, argv[0], id, sizeof id)) { logi("napi: setSurfaceId without a surface id"); return undef; }
    dm_ohos_front_set_surface(strtoull(id, NULL, 10), (int)arg_num(env, argv[1]), (int)arg_num(env, argv[2]));
    return undef;
}
static napi_value js_surface_lost(napi_env env, napi_callback_info info) {
    (void)info; napi_value undef; napi_get_undefined(env, &undef); dm_ohos_front_surface_lost(); return undef;
}

static char g_root[1024], g_save[1024], g_temp[1024];
static _Atomic int g_game_started;   // dm_main runs the guest once per process: a second start would run two guests on one window
static void *start_trampoline(void *unused) { (void)unused; dm_ohos_game_start(g_root, g_save, g_temp); return NULL; }
// startGame(root: string, save: string, temp: string): the sandbox's files dir, save dir and temp dir; returns at once
static napi_value js_start(napi_env env, napi_callback_info info) {
    napi_value argv[3] = {0}; size_t argc = 3; napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    napi_value undef; napi_get_undefined(env, &undef);
    if (argc < 3 || arg_str(env, argv[0], g_root, sizeof g_root) || arg_str(env, argv[1], g_save, sizeof g_save) || arg_str(env, argv[2], g_temp, sizeof g_temp)) {
        logi("napi: startGame needs (root, save, temp)"); return undef;
    }
    if (atomic_exchange(&g_game_started, 1)) { logi("napi: startGame ignored: the guest is already running"); return undef; }
    pthread_t th; pthread_attr_t at; pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 8 << 20);   // the guest runs on this thread: give it room like the Mac front end's 8 MB
    if (pthread_create(&th, &at, start_trampoline, NULL)) { atomic_store(&g_game_started, 0); logi("napi: cannot start the game thread"); }
    else { pthread_detach(th); logi("napi: game thread started (root=%s)", g_root); }
    pthread_attr_destroy(&at);
    return undef;
}

static napi_value js_demo(napi_env env, napi_callback_info info) {
    (void)info; napi_value undef; napi_get_undefined(env, &undef); dm_demo_start(); return undef;
}
static napi_value js_demo_stop(napi_env env, napi_callback_info info) {
    (void)info; napi_value undef; napi_get_undefined(env, &undef); dm_demo_stop(); return undef;
}
// stopGame(): the player asked to leave the game. Runs the host's graceful exit (hle_lifecycle.c: flush the save
// counter, recording and cheats state, suspend audio, drain the graphics pipeline, write the pipeline archive) and
// then _exit(0). It never returns, so the caller cannot act on a return value: ArkTS calls terminateSelf() right
// after it as a fallback for the case where the drain is stuck and the deadline path has not fired yet.
void dm_ohos_diag_mark_expected_exit(void) __attribute__((weak));
static napi_value js_stop(napi_env env, napi_callback_info info) {
    (void)info; napi_value undef; napi_get_undefined(env, &undef);
    if (dm_ohos_diag_mark_expected_exit) dm_ohos_diag_mark_expected_exit();
    logi("napi: stopGame: the player is leaving; graceful exit");
    dm_host_shutdown("user quit");   // does not return (_exit(0))
    return undef;
}

// prepareExit(): async pre-restart teardown returning Promise<void>. Runs dm_ohos_prepare_exit() on a NAPI
// worker thread so ArkTS's UI thread never blocks (avoiding THREAD_BLOCK_3S/6S), then resolves so ArkTS can
// call ApplicationContext.restartApp(want) cleanly on the main thread.
typedef struct {
    napi_async_work work;
    napi_deferred deferred;
} prepare_exit_ctx_t;

static void prepare_exit_exec(napi_env env, void *data) {
    (void)env; (void)data;
    if (atomic_load(&g_game_started)) dm_ohos_prepare_exit("user quit");
}

static void prepare_exit_done(napi_env env, napi_status status, void *data) {
    (void)status;
    prepare_exit_ctx_t *ctx = (prepare_exit_ctx_t *)data;
    napi_value undef;
    napi_get_undefined(env, &undef);
    napi_resolve_deferred(env, ctx->deferred, undef);
    napi_delete_async_work(env, ctx->work);
    free(ctx);
}

static napi_value js_prepare_exit(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value promise = NULL;
    prepare_exit_ctx_t *ctx = (prepare_exit_ctx_t *)calloc(1, sizeof *ctx);
    if (!ctx || napi_create_promise(env, &ctx->deferred, &promise) != napi_ok) {
        free(ctx);
        napi_value undef; napi_get_undefined(env, &undef);
        return undef;
    }
    napi_value wname = NULL;
    napi_create_string_utf8(env, "dmhost.prepareExit", NAPI_AUTO_LENGTH, &wname);
    if (napi_create_async_work(env, NULL, wname, prepare_exit_exec, prepare_exit_done, ctx, &ctx->work) != napi_ok ||
        napi_queue_async_work(env, ctx->work) != napi_ok) {
        napi_value undef; napi_get_undefined(env, &undef);
        napi_resolve_deferred(env, ctx->deferred, undef);
        if (ctx->work) napi_delete_async_work(env, ctx->work);
        free(ctx);
        return promise;
    }
    logi("napi: prepareExit queued on worker thread");
    return promise;
}

// setPad(buttons: number, lx: number, ly: number, rx: number, ry: number): the ArkTS virtual gamepad's
// current state, pushed by the page's touch handlers on every change. Player 1 reads it on its next
// controller sample; dm_input_set is lock-free atomic, so the UI thread may call it directly. Buttons
// are the nn::hid::NpadButton bits of dm_input.h; sticks ±32767 with y flipped (up positive).
static napi_value js_set_pad(napi_env env, napi_callback_info info) {
    napi_value argv[5] = {0}; size_t argc = 5; napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    napi_value undef; napi_get_undefined(env, &undef);
    int64_t buttons = 0, lx = 0, ly = 0, rx = 0, ry = 0;
    if (argc >= 1) napi_get_value_int64(env, argv[0], &buttons);
    if (argc >= 2) napi_get_value_int64(env, argv[1], &lx);
    if (argc >= 3) napi_get_value_int64(env, argv[2], &ly);
    if (argc >= 4) napi_get_value_int64(env, argv[3], &rx);
    if (argc >= 5) napi_get_value_int64(env, argv[4], &ry);
    dm_input_set((uint64_t)buttons, (int32_t)lx, (int32_t)ly, (int32_t)rx, (int32_t)ry);
    return undef;
}

// flushInput(): end the input recorder's open state and write it now. The in-game report calls this
// before copying input.keys, so the input since the last 250 ms flush is in the file too.
void dm_rec_finish(void);   // hle_hid.c: the same call the graceful exit makes
static napi_value js_flush_input(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value undef; napi_get_undefined(env, &undef);
    dm_rec_finish();
    return undef;
}

// dumpFrames(dir): export the run-capture histories (timeline PPMs + the GPU ring) into a report folder.
// The ring readback is hundreds of MB, so it runs on its own thread; frames.json appears in `dir` when the
// export is complete. Returns whether the export started.
int dm_ohos_frames_dump(const char *dir);   // gfx_vk_present_ohos.c
static void *dump_frames_thread(void *arg) {
    char *dir = (char *)arg;
    dm_ohos_frames_dump(dir);
    free(dir);
    return NULL;
}
static napi_value js_dump_frames(napi_env env, napi_callback_info info) {
    napi_value argv[1] = {0}; size_t argc = 1; napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    napi_value out; char dir[1024] = {0};
    if (argc < 1 || arg_str(env, argv[0], dir, sizeof dir) || !dir[0]) { napi_get_boolean(env, false, &out); return out; }
    char *copy = strdup(dir);
    pthread_t th; pthread_attr_t at; pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 512 << 10);
    int started = copy && !pthread_create(&th, &at, dump_frames_thread, copy);
    if (started) pthread_detach(th); else free(copy);
    pthread_attr_destroy(&at);
    if (!started) logi("napi: cannot start the frame dump thread");
    napi_get_boolean(env, started != 0, &out);
    return out;
}

// frameNumber(): the current presented guest frame. A report stores it so a replay can line the recorded
// input timeline up with the save it restores (the recording's frames count from its own launch).
uint64_t dm_guest_frame(void);
static napi_value js_frame_number(napi_env env, napi_callback_info info) {
    (void)info; napi_value out;
    napi_create_double(env, (double)dm_guest_frame(), &out);
    return out;
}

// recording([on]): query or flip the input recorder. With no argument it returns whether recording is
// on; with a boolean it starts/stops and returns the new state. Stopping flushes and ends the timeline.
int dm_rec_active(void); void dm_rec_stop(void); void dm_rec_resume(void);   // hle_hid.c
static napi_value js_recording(napi_env env, napi_callback_info info) {
    napi_value argv[1] = {0}; size_t argc = 1; napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    if (argc >= 1 && argv[0]) {
        bool on = false;
        if (napi_get_value_bool(env, argv[0], &on) == napi_ok) { if (on) dm_rec_resume(); else dm_rec_stop(); }
    }
    napi_value out; napi_get_boolean(env, dm_rec_active() != 0, &out);
    return out;
}

// log(msg: string): the page's progress in the same hilog stream as the native module. console.info does not reach it under a tag that
// `hilog -T` can select here (measured), so the page reports through this instead.
static napi_value js_log(napi_env env, napi_callback_info info) {
    napi_value argv[1] = {0}; size_t argc = 1; napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    napi_value undef; napi_get_undefined(env, &undef);
    char m[1024] = {0};
    if (!arg_str(env, argv[0], m, sizeof m)) logi("page: %s", m);
    return undef;
}

// getFps(): { now: number, avgMs: number, avg10: number } - the frame-rate readout for the on-screen display.
// now: frames in the second that just closed (the live figure); avgMs: that second's mean frame time;
// avg10: the 10-second mean rate, so one bad second (a shader compile, a pool copy-back) fades out instead of
// tilting the number the whole run. All three are atomics written by the game thread once a second; reading them
// from the UI thread needs no lock. Returns zeros before the first second of frames has closed.
void dm_fps_read(int *now, double *avg_ms, int *avg10);   // gfx_vk_present_ohos.c
void dm_ohos_audio_set_volume(int vol_0_100);   // audiotoolbox_ohos.c
void dm_ohos_audio_set_muted(int muted);        // audiotoolbox_ohos.c
void dm_ohos_set_op_mode(int mode);             // front_ohos.c (-1=auto, 0=handheld, 1=docked)
static napi_value js_set_op_mode(napi_env env, napi_callback_info info) {
    napi_value argv[1] = {0}; size_t argc = 1; napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    napi_value undef; napi_get_undefined(env, &undef);
    if (argc >= 1) dm_ohos_set_op_mode((int)arg_num(env, argv[0]));
    return undef;
}
static napi_value js_set_audio_volume(napi_env env, napi_callback_info info) {
    napi_value argv[1] = {0}; size_t argc = 1; napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    napi_value undef; napi_get_undefined(env, &undef);
    if (argc >= 1) dm_ohos_audio_set_volume((int)arg_num(env, argv[0]));
    return undef;
}
static napi_value js_set_audio_muted(napi_env env, napi_callback_info info) {
    napi_value argv[1] = {0}; size_t argc = 1; napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    napi_value undef; napi_get_undefined(env, &undef);
    bool muted = false;
    if (argc >= 1 && argv[0]) napi_get_value_bool(env, argv[0], &muted);
    dm_ohos_audio_set_muted(muted ? 1 : 0);
    return undef;
}
static napi_value js_get_fps(napi_env env, napi_callback_info info) {
    (void)info;
    int now = 0; double avg_ms = 0; int avg10 = 0;
    dm_fps_read(&now, &avg_ms, &avg10);
    napi_value obj = NULL;
    if (napi_create_object(env, &obj) != napi_ok) { napi_value undef; napi_get_undefined(env, &undef); return undef; }
    napi_value v;
    napi_create_double(env, (double)now, &v);    napi_set_named_property(env, obj, "now", v);
    napi_create_double(env, avg_ms, &v);         napi_set_named_property(env, obj, "avgMs", v);
    napi_create_double(env, (double)avg10, &v);  napi_set_named_property(env, obj, "avg10", v);
    return obj;
}

void dm_ohos_logv(const char *fmt, ...);   // ohos_log.c: hilog with a domain and tag that survive the console's log export
static void logi(const char *m, ...) {
    va_list ap; va_start(ap, m); char b[1024]; vsnprintf(b, sizeof b, m, ap); va_end(ap);
    dm_ohos_logv("%s", b);
}

EXTERN_C_START
static napi_value dmhost_init(napi_env env, napi_value exports) {
    struct { const char *name; napi_callback fn; } fns[] = {
        {"setSurfaceId", js_set_surface}, {"surfaceLost", js_surface_lost}, {"startGame", js_start},
        {"startDemo", js_demo}, {"stopDemo", js_demo_stop}, {"stopGame", js_stop}, {"prepareExit", js_prepare_exit}, {"setPad", js_set_pad}, {"log", js_log},
        {"getFps", js_get_fps}, {"setAudioVolume", js_set_audio_volume}, {"setAudioMuted", js_set_audio_muted},
        {"setOpMode", js_set_op_mode},
        {"flushInput", js_flush_input}, {"recording", js_recording},
        {"dumpFrames", js_dump_frames}, {"frameNumber", js_frame_number},
        {"getDiagStats", js_get_diag_stats}, {"getRecentLogs", js_get_recent_logs},
        {"getBuildInfo", js_get_build_info}, {"dumpState", js_dump_state},
    };
    for (size_t i = 0; i < sizeof fns / sizeof fns[0]; i++) {
        napi_value fn = NULL;
        // this SDK's napi_property_descriptor.name is a napi_value, so create the function and set it by name
        if (napi_create_function(env, fns[i].name, NAPI_AUTO_LENGTH, fns[i].fn, NULL, &fn) == napi_ok && fn)
            napi_set_named_property(env, exports, fns[i].name, fn);
        else logi("napi: export %s failed", fns[i].name);
    }
    logi("napi: libdmhost loaded");
    return exports;
}
EXTERN_C_END

// the module name must match the .so (libdmhost.so) and the ArkTS `import ... from 'libdmhost.so'`
NAPI_MODULE(dmhost, dmhost_init)
