// The HAP's native module (libdmhost.so) and the only place ArkTS talks to the game host: the XComponent's surface, the start call,
// the virtual gamepad feed, and (later) lifecycle. Everything else lives in the host itself (dm/host, dm/gfx) and in front_ohos.c.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <napi/native_api.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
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
static _Atomic uint32_t g_pending_pad_players;
static _Atomic int g_have_pending_pad_players;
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

// setPadPlayer(player: number, buttons: number, lx: number, ly: number, rx: number, ry: number):
// physical controller state for player 0..DM_PLAYERS-1 (Player 1..8). Stored separately from touch/keyboard
// input in hle_hid.c (lock-free atomics), so virtual pad and physical controllers merge cleanly for P1
// while additional controllers drive P2..P8 natively.
static napi_value js_set_pad_player(napi_env env, napi_callback_info info) {
    napi_value argv[6] = {0}; size_t argc = 6; napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    napi_value undef; napi_get_undefined(env, &undef);
    if (!atomic_load(&g_game_started)) return undef;
    int64_t player = 0, buttons = 0, lx = 0, ly = 0, rx = 0, ry = 0;
    if (argc >= 1) napi_get_value_int64(env, argv[0], &player);
    if (argc >= 2) napi_get_value_int64(env, argv[1], &buttons);
    if (argc >= 3) napi_get_value_int64(env, argv[2], &lx);
    if (argc >= 4) napi_get_value_int64(env, argv[3], &ly);
    if (argc >= 5) napi_get_value_int64(env, argv[4], &rx);
    if (argc >= 6) napi_get_value_int64(env, argv[5], &ry);
    if (player >= 0 && player < DM_PLAYERS)
        dm_pad_set_player((int)player, (uint64_t)buttons, (int32_t)lx, (int32_t)ly, (int32_t)rx, (int32_t)ry);
    return undef;
}

// setPadPlayers(mask: number): bitmask of connected physical controllers (bit p => Player p+1).
// Guarded by g_game_started + dm_guest_frame() > 0 because dm_pad_players() touches runtime game profile
// state that is only loaded after startGame() -> host_preload() completes on the game thread.
uint64_t dm_guest_frame(void);
static napi_value js_set_pad_players(napi_env env, napi_callback_info info) {
    napi_value argv[1] = {0}; size_t argc = 1; napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    napi_value undef; napi_get_undefined(env, &undef);
    int64_t mask = 0;
    if (argc >= 1) napi_get_value_int64(env, argv[0], &mask);
    if (!atomic_load(&g_game_started) || dm_guest_frame() == 0) {
        atomic_store(&g_pending_pad_players, (uint32_t)mask);
        atomic_store(&g_have_pending_pad_players, 1);
        return undef;
    }
    dm_pad_players((uint32_t)mask);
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

// ---- Atmosphère Cheat VM bridge (hle_cheats.c) ----
int dm_cheats_found(void);
int dm_cheats_ncheats(void);
int dm_cheats_nothers(void);
int dm_cheats_master(void);
int dm_cheats_safe(void);
void dm_cheats_master_set(int on);
void dm_cheats_safe_restore(void);
void dm_cheats_reload(void);
void dm_cheat_toggle(int i);
int dm_cheat_kind_at(int i);
int dm_cheat_flags_at(int i);
int dm_cheat_on_at(int i);
int dm_cheat_pair_at(int i);
int dm_cheat_value_get(int i, char *out, size_t cap);
int dm_cheat_value_set(int i, const char *text);
const char *dm_cheats_build(void);
const char *dm_cheats_version(void);
const char *dm_cheats_dir_path(void);
const char *dm_cheats_report(void);
const char *dm_cheats_other(int i);
const char *dm_cheats_other_version(int i);
const char *dm_cheat_name_at(int i);
const char *dm_cheat_why_at(int i);
const char *dm_cheat_section_at(int i);
const char *dm_cheat_note_at(int i);
const char *dm_cheat_value_bounds(int i);

static void set_str_prop(napi_env env, napi_value obj, const char *k, const char *s) {
    napi_value v = NULL;
    napi_create_string_utf8(env, s ? s : "", NAPI_AUTO_LENGTH, &v);
    if (v) napi_set_named_property(env, obj, k, v);
}
static void set_bool_prop(napi_env env, napi_value obj, const char *k, int b) {
    napi_value v = NULL;
    napi_get_boolean(env, b != 0, &v);
    if (v) napi_set_named_property(env, obj, k, v);
}
static void set_num_prop(napi_env env, napi_value obj, const char *k, double n) {
    napi_value v = NULL;
    napi_create_double(env, n, &v);
    if (v) napi_set_named_property(env, obj, k, v);
}

static napi_value js_get_cheats_state(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value obj = NULL;
    if (napi_create_object(env, &obj) != napi_ok) { napi_value u; napi_get_undefined(env, &u); return u; }
    if (!atomic_load(&g_game_started)) {
        set_bool_prop(env, obj, "found", 0);
        set_str_prop(env, obj, "buildId", "");
        set_str_prop(env, obj, "version", "");
        set_str_prop(env, obj, "dirPath", "");
        set_bool_prop(env, obj, "master", 1);
        set_bool_prop(env, obj, "safeMode", 0);
        set_str_prop(env, obj, "report", "");
        napi_value empty1 = NULL, empty2 = NULL;
        if (napi_create_array_with_length(env, 0, &empty1) == napi_ok && empty1) napi_set_named_property(env, obj, "cheats", empty1);
        if (napi_create_array_with_length(env, 0, &empty2) == napi_ok && empty2) napi_set_named_property(env, obj, "others", empty2);
        return obj;
    }
    set_bool_prop(env, obj, "found", dm_cheats_found());
    set_str_prop(env, obj, "buildId", dm_cheats_build());
    set_str_prop(env, obj, "version", dm_cheats_version());
    set_str_prop(env, obj, "dirPath", dm_cheats_dir_path());
    set_bool_prop(env, obj, "master", dm_cheats_master());
    set_bool_prop(env, obj, "safeMode", dm_cheats_safe());
    set_str_prop(env, obj, "report", dm_cheats_report());

    napi_value arr = NULL;
    int n = dm_cheats_ncheats();
    if (napi_create_array_with_length(env, (size_t)(n > 0 ? n : 0), &arr) == napi_ok && arr) {
        for (int i = 0; i < n; i++) {
            napi_value row = NULL;
            if (napi_create_object(env, &row) != napi_ok || !row) continue;
            char valbuf[128] = {0};
            int has_val = dm_cheat_value_get(i, valbuf, sizeof valbuf) > 0;
            set_num_prop(env, row, "index", (double)i);
            set_str_prop(env, row, "name", dm_cheat_name_at(i));
            set_str_prop(env, row, "section", dm_cheat_section_at(i));
            set_str_prop(env, row, "note", dm_cheat_note_at(i));
            set_str_prop(env, row, "why", dm_cheat_why_at(i));
            set_num_prop(env, row, "kind", (double)dm_cheat_kind_at(i));
            set_num_prop(env, row, "flags", (double)dm_cheat_flags_at(i));
            set_bool_prop(env, row, "on", dm_cheat_on_at(i));
            set_num_prop(env, row, "pair", (double)dm_cheat_pair_at(i));
            set_bool_prop(env, row, "hasValue", has_val);
            set_str_prop(env, row, "value", valbuf);
            set_str_prop(env, row, "bounds", dm_cheat_value_bounds(i));
            napi_set_element(env, arr, (uint32_t)i, row);
        }
        napi_set_named_property(env, obj, "cheats", arr);
    }

    napi_value others = NULL;
    int no = dm_cheats_nothers();
    if (napi_create_array_with_length(env, (size_t)(no > 0 ? no : 0), &others) == napi_ok && others) {
        for (int i = 0; i < no; i++) {
            napi_value row = NULL;
            if (napi_create_object(env, &row) != napi_ok || !row) continue;
            set_str_prop(env, row, "file", dm_cheats_other(i));
            set_str_prop(env, row, "version", dm_cheats_other_version(i));
            napi_set_element(env, others, (uint32_t)i, row);
        }
        napi_set_named_property(env, obj, "others", others);
    }
    return obj;
}

static napi_value js_toggle_cheat(napi_env env, napi_callback_info info) {
    napi_value argv[1] = {0}; size_t argc = 1; napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    napi_value undef; napi_get_undefined(env, &undef);
    if (atomic_load(&g_game_started) && argc >= 1) dm_cheat_toggle((int)arg_num(env, argv[0]));
    return undef;
}
static napi_value js_set_cheats_master(napi_env env, napi_callback_info info) {
    napi_value argv[1] = {0}; size_t argc = 1; napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    napi_value undef; napi_get_undefined(env, &undef);
    bool on = false;
    if (atomic_load(&g_game_started) && argc >= 1 && argv[0]) {
        napi_get_value_bool(env, argv[0], &on);
        dm_cheats_master_set(on ? 1 : 0);
    }
    return undef;
}
static napi_value js_reload_cheats(napi_env env, napi_callback_info info) {
    (void)info; napi_value undef; napi_get_undefined(env, &undef);
    if (atomic_load(&g_game_started)) dm_cheats_reload();
    return undef;
}
static napi_value js_restore_cheats_safe(napi_env env, napi_callback_info info) {
    (void)info; napi_value undef; napi_get_undefined(env, &undef);
    if (atomic_load(&g_game_started)) dm_cheats_safe_restore();
    return undef;
}
static napi_value js_set_cheat_value(napi_env env, napi_callback_info info) {
    napi_value argv[2] = {0}; size_t argc = 2; napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    napi_value out; int ok = 0;
    char text[128] = {0};
    if (atomic_load(&g_game_started) && argc >= 2 && !arg_str(env, argv[1], text, sizeof text)) {
        ok = dm_cheat_value_set((int)arg_num(env, argv[0]), text) == 0;
    }
    napi_get_boolean(env, ok != 0, &out);
    return out;
}

void dm_ohos_logv(const char *fmt, ...);   // ohos_log.c: hilog with a domain and tag that survive the console's log export
static void logi(const char *m, ...) {
    va_list ap; va_start(ap, m); char b[1024]; vsnprintf(b, sizeof b, m, ap); va_end(ap);
    dm_ohos_logv("%s", b);
}

// removeTree(path: string): Promise<boolean> — async recursive POSIX delete on a libuv worker thread.
// Avoids ArkTS THREAD_BLOCK_6S watchdogs on multi-GB packs (40k+ files), never round-trips raw OS byte
// filenames through JS UTF-16 (survives corrupted non-UTF-8 entries), and uses O_NOFOLLOW/AT_SYMLINK_NOFOLLOW
// so symlink loops can never escape the sandbox or overflow the stack.
#define REMOVE_TREE_MAX_DEPTH 64

typedef struct {
    napi_async_work work;
    napi_deferred deferred;
    char path[4096];
    int ok;
    unsigned long long removed;
    long long elapsed_ms;
    int err;
} remove_tree_ctx_t;

static int is_safe_game_tree_path(const char *path) {
    if (!path || path[0] != '/') return 0;
    const char *marker = strstr(path, "/files/games/");
    if (!marker) return 0;
    const char *tail = marker + strlen("/files/games/");
    if (!tail[0] || strcmp(tail, ".") == 0 || strcmp(tail, "..") == 0) return 0;
    if (strstr(path, "/../") != NULL) return 0;
    size_t len = strlen(path);
    if (len >= 3 && strcmp(path + len - 3, "/..") == 0) return 0;
    return 1;
}

static long long mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + (long long)(ts.tv_nsec / 1000000LL);
}

static int remove_dir_fd(int dfd, const char *name, int depth, unsigned long long *removed, int *first_err) {
    if (depth > REMOVE_TREE_MAX_DEPTH) {
        if (*first_err == 0) *first_err = ELOOP;
        return -1;
    }
    int subfd = openat(dfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (subfd < 0 && (errno == EACCES || errno == EPERM)) {
        fchmodat(dfd, name, 0700, 0);
        subfd = openat(dfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    }
    if (subfd < 0) {
        if (errno == ENOENT) return 0;
        if (*first_err == 0) *first_err = errno;
        return -1;
    }
    DIR *dir = fdopendir(subfd);
    if (!dir) {
        int e = errno;
        close(subfd);
        if (*first_err == 0) *first_err = e;
        return -1;
    }
    // Re-scan up to 3 passes in case a filesystem drops entries when unlinking concurrently with readdir().
    for (int pass = 0; pass < 3; pass++) {
        if (pass > 0) rewinddir(dir);
        struct dirent *de;
        int saw_any = 0;
        while ((de = readdir(dir)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
            saw_any = 1;
            int is_dir = 0;
            if (de->d_type == DT_DIR) {
                is_dir = 1;
            } else if (de->d_type == DT_UNKNOWN) {
                struct stat st;
                if (fstatat(subfd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(st.st_mode))
                    is_dir = 1;
            }
            if (is_dir) {
                remove_dir_fd(subfd, de->d_name, depth + 1, removed, first_err);
            } else {
                if (unlinkat(subfd, de->d_name, 0) != 0) {
                    if (errno == EISDIR) {
                        remove_dir_fd(subfd, de->d_name, depth + 1, removed, first_err);
                    } else if (errno == EACCES || errno == EPERM) {
                        fchmodat(subfd, de->d_name, 0600, 0);
                        if (unlinkat(subfd, de->d_name, 0) == 0) (*removed)++;
                        else if (errno != ENOENT && *first_err == 0) *first_err = errno;
                    } else if (errno != ENOENT && *first_err == 0) {
                        *first_err = errno;
                    }
                } else {
                    (*removed)++;
                }
            }
        }
        if (unlinkat(dfd, name, AT_REMOVEDIR) == 0) {
            (*removed)++;
            closedir(dir);
            return 0;
        }
        if (errno == ENOENT) {
            closedir(dir);
            return 0;
        }
        if (errno != ENOTEMPTY || !saw_any) {
            if (*first_err == 0) *first_err = errno;
            break;
        }
    }
    closedir(dir);
    return -1;
}

static void remove_tree_exec(napi_env env, void *data) {
    (void)env;
    remove_tree_ctx_t *ctx = (remove_tree_ctx_t *)data;
    long long t0 = mono_ms();
    if (!is_safe_game_tree_path(ctx->path)) {
        ctx->ok = 0;
        ctx->err = EINVAL;
        ctx->elapsed_ms = mono_ms() - t0;
        return;
    }
    char parent[4096];
    strncpy(parent, ctx->path, sizeof(parent) - 1);
    parent[sizeof(parent) - 1] = 0;
    size_t plen = strlen(parent);
    while (plen > 1 && parent[plen - 1] == '/') parent[--plen] = 0;
    char *slash = strrchr(parent, '/');
    if (!slash || !slash[1]) {
        ctx->ok = 0;
        ctx->err = EINVAL;
        ctx->elapsed_ms = mono_ms() - t0;
        return;
    }
    const char *base = slash + 1;
    *slash = 0;
    int pfd = open(parent[0] ? parent : "/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (pfd < 0) {
        ctx->ok = 0;
        ctx->err = errno;
        ctx->elapsed_ms = mono_ms() - t0;
        return;
    }
    struct stat st;
    if (fstatat(pfd, base, &st, AT_SYMLINK_NOFOLLOW) != 0) {
        ctx->ok = 0;
        ctx->err = errno;
        close(pfd);
        ctx->elapsed_ms = mono_ms() - t0;
        return;
    }
    if (S_ISDIR(st.st_mode)) {
        remove_dir_fd(pfd, base, 0, &ctx->removed, &ctx->err);
    } else if (unlinkat(pfd, base, 0) == 0) {
        ctx->removed++;
    } else {
        ctx->err = errno;
    }
    int still_there = (fstatat(pfd, base, &st, AT_SYMLINK_NOFOLLOW) == 0);
    close(pfd);
    ctx->ok = !still_there;
    ctx->elapsed_ms = mono_ms() - t0;
}

static void remove_tree_done(napi_env env, napi_status status, void *data) {
    (void)status;
    remove_tree_ctx_t *ctx = (remove_tree_ctx_t *)data;
    logi("napi: removeTree %s -> %d (%lld ms, %llu entries, err=%d)",
         ctx->path, ctx->ok, ctx->elapsed_ms, ctx->removed, ctx->err);
    napi_value out;
    napi_get_boolean(env, ctx->ok != 0, &out);
    napi_resolve_deferred(env, ctx->deferred, out);
    napi_delete_async_work(env, ctx->work);
    free(ctx);
}

static napi_value js_remove_tree(napi_env env, napi_callback_info info) {
    napi_value argv[1] = {0};
    size_t argc = 1;
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    remove_tree_ctx_t *ctx = (remove_tree_ctx_t *)calloc(1, sizeof *ctx);
    napi_value promise = NULL;
    if (!ctx || napi_create_promise(env, &ctx->deferred, &promise) != napi_ok) {
        free(ctx);
        napi_value f;
        napi_get_boolean(env, false, &f);
        return f;
    }
    if (argc < 1 || arg_str(env, argv[0], ctx->path, sizeof ctx->path) || !ctx->path[0]) {
        napi_value f;
        napi_get_boolean(env, false, &f);
        napi_resolve_deferred(env, ctx->deferred, f);
        free(ctx);
        return promise;
    }
    napi_value wname = NULL;
    napi_create_string_utf8(env, "dmhost.removeTree", NAPI_AUTO_LENGTH, &wname);
    if (napi_create_async_work(env, NULL, wname, remove_tree_exec, remove_tree_done, ctx, &ctx->work) != napi_ok ||
        napi_queue_async_work(env, ctx->work) != napi_ok) {
        napi_value f;
        napi_get_boolean(env, false, &f);
        napi_resolve_deferred(env, ctx->deferred, f);
        if (ctx->work) napi_delete_async_work(env, ctx->work);
        free(ctx);
        return promise;
    }
    return promise;
}

// treeSize(path: string): Promise<number> — async recursive POSIX size calculation on a libuv worker thread.
// Avoids blocking the ArkTS UI thread on 300k+ file games (e.g. TOTK), never truncates to a misleading partial
// sum, handles raw non-UTF-8 byte filenames safely, and uses O_NOFOLLOW/AT_SYMLINK_NOFOLLOW against symlink loops.
typedef struct {
    napi_async_work work;
    napi_deferred deferred;
    char path[4096];
    int64_t bytes;
    unsigned long long entries;
    long long elapsed_ms;
    int err;
} tree_size_ctx_t;

static int is_safe_tree_size_path(const char *path) {
    if (!path || path[0] != '/') return 0;
    if (strstr(path, "/../") != NULL) return 0;
    size_t len = strlen(path);
    if (len >= 3 && strcmp(path + len - 3, "/..") == 0) return 0;
    return strstr(path, "/files/games") != NULL || strstr(path, "/files/save") != NULL;
}

static int sum_dir_fd(int dfd, const char *name, int depth, uint64_t *total, unsigned long long *entries, int *first_err) {
    if (depth > REMOVE_TREE_MAX_DEPTH) {
        if (*first_err == 0) *first_err = ELOOP;
        return -1;
    }
    int subfd = openat(dfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (subfd < 0) {
        if (errno == ENOENT) return 0;
        if (*first_err == 0) *first_err = errno;
        return -1;
    }
    DIR *dir = fdopendir(subfd);
    if (!dir) {
        int e = errno;
        close(subfd);
        if (*first_err == 0) *first_err = e;
        return -1;
    }
    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        (*entries)++;
        struct stat st;
        if (fstatat(subfd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (sum_dir_fd(subfd, de->d_name, depth + 1, total, entries, first_err) != 0 && *first_err == ELOOP) {
                closedir(dir);
                return -1;
            }
        } else if (S_ISREG(st.st_mode) && st.st_size > 0) {
            *total += (uint64_t)st.st_size;
        }
    }
    closedir(dir);
    return 0;
}

static void tree_size_exec(napi_env env, void *data) {
    (void)env;
    tree_size_ctx_t *ctx = (tree_size_ctx_t *)data;
    long long t0 = mono_ms();
    if (!is_safe_tree_size_path(ctx->path)) {
        ctx->bytes = -1;
        ctx->err = EINVAL;
        ctx->elapsed_ms = mono_ms() - t0;
        return;
    }
    char parent[4096];
    strncpy(parent, ctx->path, sizeof(parent) - 1);
    parent[sizeof(parent) - 1] = 0;
    size_t plen = strlen(parent);
    while (plen > 1 && parent[plen - 1] == '/') parent[--plen] = 0;
    char *slash = strrchr(parent, '/');
    if (!slash || !slash[1]) {
        ctx->bytes = -1;
        ctx->err = EINVAL;
        ctx->elapsed_ms = mono_ms() - t0;
        return;
    }
    const char *base = slash + 1;
    *slash = 0;
    int pfd = open(parent[0] ? parent : "/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (pfd < 0) {
        ctx->bytes = -1;
        ctx->err = errno;
        ctx->elapsed_ms = mono_ms() - t0;
        return;
    }
    struct stat st;
    if (fstatat(pfd, base, &st, AT_SYMLINK_NOFOLLOW) != 0) {
        ctx->bytes = (errno == ENOENT) ? 0 : -1;
        ctx->err = errno;
        close(pfd);
        ctx->elapsed_ms = mono_ms() - t0;
        return;
    }
    uint64_t total = 0;
    if (S_ISDIR(st.st_mode)) {
        int rc = sum_dir_fd(pfd, base, 0, &total, &ctx->entries, &ctx->err);
        ctx->bytes = (rc == 0 || ctx->err != ELOOP) ? (int64_t)total : -1;
    } else if (S_ISREG(st.st_mode) && st.st_size > 0) {
        ctx->entries = 1;
        ctx->bytes = (int64_t)st.st_size;
    } else {
        ctx->bytes = 0;
    }
    close(pfd);
    ctx->elapsed_ms = mono_ms() - t0;
}

static void tree_size_done(napi_env env, napi_status status, void *data) {
    (void)status;
    tree_size_ctx_t *ctx = (tree_size_ctx_t *)data;
    logi("napi: treeSize %s -> %lld bytes (%lld ms, %llu entries, err=%d)",
         ctx->path, (long long)ctx->bytes, ctx->elapsed_ms, ctx->entries, ctx->err);
    napi_value out;
    napi_create_double(env, (double)ctx->bytes, &out);
    napi_resolve_deferred(env, ctx->deferred, out);
    napi_delete_async_work(env, ctx->work);
    free(ctx);
}

static napi_value js_tree_size(napi_env env, napi_callback_info info) {
    napi_value argv[1] = {0};
    size_t argc = 1;
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    tree_size_ctx_t *ctx = (tree_size_ctx_t *)calloc(1, sizeof *ctx);
    napi_value promise = NULL;
    if (!ctx || napi_create_promise(env, &ctx->deferred, &promise) != napi_ok) {
        free(ctx);
        napi_value errv;
        napi_create_double(env, -1.0, &errv);
        return errv;
    }
    if (argc < 1 || arg_str(env, argv[0], ctx->path, sizeof ctx->path) || !ctx->path[0]) {
        napi_value errv;
        napi_create_double(env, -1.0, &errv);
        napi_resolve_deferred(env, ctx->deferred, errv);
        free(ctx);
        return promise;
    }
    napi_value wname = NULL;
    napi_create_string_utf8(env, "dmhost.treeSize", NAPI_AUTO_LENGTH, &wname);
    if (napi_create_async_work(env, NULL, wname, tree_size_exec, tree_size_done, ctx, &ctx->work) != napi_ok ||
        napi_queue_async_work(env, ctx->work) != napi_ok) {
        napi_value errv;
        napi_create_double(env, -1.0, &errv);
        napi_resolve_deferred(env, ctx->deferred, errv);
        if (ctx->work) napi_delete_async_work(env, ctx->work);
        free(ctx);
        return promise;
    }
    return promise;
}

EXTERN_C_START
static napi_value dmhost_init(napi_env env, napi_value exports) {
    struct { const char *name; napi_callback fn; } fns[] = {
        {"setSurfaceId", js_set_surface}, {"surfaceLost", js_surface_lost}, {"startGame", js_start},
        {"startDemo", js_demo}, {"stopDemo", js_demo_stop}, {"stopGame", js_stop}, {"prepareExit", js_prepare_exit},
        {"removeTree", js_remove_tree}, {"treeSize", js_tree_size},
        {"setPad", js_set_pad}, {"setPadPlayer", js_set_pad_player}, {"setPadPlayers", js_set_pad_players}, {"log", js_log},
        {"getFps", js_get_fps}, {"setAudioVolume", js_set_audio_volume}, {"setAudioMuted", js_set_audio_muted},
        {"setOpMode", js_set_op_mode},
        {"flushInput", js_flush_input}, {"recording", js_recording},
        {"dumpFrames", js_dump_frames}, {"frameNumber", js_frame_number},
        {"getDiagStats", js_get_diag_stats}, {"getRecentLogs", js_get_recent_logs},
        {"getBuildInfo", js_get_build_info}, {"dumpState", js_dump_state},
        {"getCheatsState", js_get_cheats_state}, {"toggleCheat", js_toggle_cheat},
        {"setCheatsMaster", js_set_cheats_master}, {"reloadCheats", js_reload_cheats},
        {"restoreCheatsSafe", js_restore_cheats_safe}, {"setCheatValue", js_set_cheat_value},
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
