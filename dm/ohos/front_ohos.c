// HarmonyOS front end (the counterpart of dm/android/front_android.c and dm/ios/front_ios.m), implementing the host's front.h.
// It is much smaller than Android's because the window is not created here: the ArkTS page owns an XComponent and hands its surface
// id to napi_bridge.c, which calls dm_ohos_front_set_surface(). What is left is the win32-sized part the host actually needs:
//   - the window handle and its size (the Vulkan backend's dm_front_window()),
//   - front_run / front_metal_layer, since the guest runs on a thread this module starts, never on the ArkTS main thread,
//   - the paths and environment variables the host reads at startup (DM_ROOT / DM_ROMFS / DM_SAVE / DM_TEMP / DM_VK_SHADERS).
#include "dm.h"
#include "front.h"
#include <native_window/external_window.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static OHNativeWindow *g_win; static int g_win_w, g_win_h; static pthread_mutex_t g_win_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_op_mode_override = -1;   // -1 = follow profile/env.txt, 0 = handheld (720p), 1 = docked (900p/1080p)

void dm_ohos_set_op_mode(int mode) {
    g_op_mode_override = (mode == 0 || mode == 1) ? mode : -1;
}

OHNativeWindow *dm_front_window(void) { pthread_mutex_lock(&g_win_mu); OHNativeWindow *w = g_win; pthread_mutex_unlock(&g_win_mu); return w; }
void dm_ohos_surface_size(int *w, int *h) {
    pthread_mutex_lock(&g_win_mu);
    int a = g_win_w, b = g_win_h;
    if ((!a || !b) && g_win) OH_NativeWindow_NativeWindowHandleOpt(g_win, GET_BUFFER_GEOMETRY, &a, &b);
    pthread_mutex_unlock(&g_win_mu);
    if (w) *w = a; if (h) *h = b;
}
// gfx_vk_present_ohos.c / opengtx_ohos.c: dropped from a --gfx null build (build_ohos.py), which still links this file
void dm_ohos_window_resized(void) __attribute__((weak));
void dm_opengtx_shutdown(void) __attribute__((weak));
void dm_host_teardown(const char *why);
void dm_ohos_front_surface_lost(void);

void dm_ohos_diag_mark_expected_exit(void) __attribute__((weak));
void dm_ohos_diag_install_exit_guard(const char *root) __attribute__((weak));

// Pre-restart teardown called from napi_bridge.c's async worker thread before ArkTS calls restartApp(want).
// Flushes host state, drains graphics, deactivates OpenGTX, releases the native surface/swapchain, and removes
// any active replay scratch file.
void dm_ohos_prepare_exit(const char *why) {
    if (dm_ohos_diag_mark_expected_exit) dm_ohos_diag_mark_expected_exit();
    dm_host_teardown(why ? why : "user quit");
    if (dm_opengtx_shutdown) dm_opengtx_shutdown();
    dm_ohos_front_surface_lost();
    const char *root = getenv("DM_ROOT");
    if (root && *root) {
        char active[1240];
        snprintf(active, sizeof active, "%s/replay.keys.active", root);
        unlink(active);
    }
}

// Called by napi_bridge.c when the XComponent's ArkTS side reports (and repaints) its surface. w/h are the surface's pixels.
void dm_ohos_front_set_surface(uint64_t surface_id, int w, int h) {
    OHNativeWindow *win = NULL;
    int rc = OH_NativeWindow_CreateNativeWindowFromSurfaceId(surface_id, &win);
    if (rc || !win) { LOG("[ERR] front: surface %llu: no native window (rc=%d)", (unsigned long long)surface_id, rc); return; }
    pthread_mutex_lock(&g_win_mu); OHNativeWindow *old = g_win; g_win = win; g_win_w = w; g_win_h = h; pthread_mutex_unlock(&g_win_mu);
    LOG("front: surface %llu is up (%dx%d)", (unsigned long long)surface_id, w, h);
    if (dm_ohos_window_resized) dm_ohos_window_resized();   // drops the swapchain built on the old surface before that window is destroyed
    if (old && old != win) OH_NativeWindow_DestroyNativeWindow(old);
}
void dm_ohos_front_surface_lost(void) {
    pthread_mutex_lock(&g_win_mu); OHNativeWindow *old = g_win; g_win = NULL; pthread_mutex_unlock(&g_win_mu);
    if (dm_ohos_window_resized) dm_ohos_window_resized();
    if (old) OH_NativeWindow_DestroyNativeWindow(old);
    LOG("front: surface lost, waiting for the next one");
}

void front_run(void (*guest)(void)) { guest(); }   // the caller is already this module's own thread (napi_bridge.c)
void *front_metal_layer(void) { return dm_front_window(); }
int front_screen_max_fps(void) { return 0; }      // not known here; the present mode paces the game
// The screen's native rate before front_screen_match lowered it (front_mac.m / front_ios.m). OHOS never matches the
// screen - front_screen_match is a no-op here - so nothing was ever lowered and this is the same answer as
// front_screen_max_fps. hle_nvn.c's 40 fps check reads it: 0 means "not known", and it then falls back to the
// display's own rate (fps40_refused).
int front_screen_capable_fps(void) { return front_screen_max_fps(); }
void front_screen_match(int fps) { (void)fps; }
// ---- native software keyboard bridge (hle_swkbd.c <-> ArkTS Index.ets) -----------------------------------------------------------
static pthread_mutex_t g_kbd_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_kbd_cv = PTHREAD_COND_INITIALIZER;
static _Atomic int g_kbd_pending;   // 1 = request waiting for UI to pick up (lock-free fast path for poll)
static int g_kbd_state;             // 0 = idle, 1 = pending UI, 2 = shown by UI, 3 = answered
static int g_kbd_accepted;
static int g_kbd_min_chars;
static int g_kbd_max_chars;
static char g_kbd_title[256], g_kbd_sub[256], g_kbd_guide[256], g_kbd_initial[256], g_kbd_result[1024];

void dm_thread_native_wait(int entering) __attribute__((weak));

int dm_ohos_kbd_poll(char *title, size_t tcap, char *sub, size_t scap, char *guide, size_t gcap,
                     char *initial, size_t icap, int *min_chars, int *max_chars) {
    if (!atomic_load_explicit(&g_kbd_pending, memory_order_acquire)) return 0;
    pthread_mutex_lock(&g_kbd_mu);
    if (g_kbd_state != 1) {
        atomic_store_explicit(&g_kbd_pending, 0, memory_order_release);
        pthread_mutex_unlock(&g_kbd_mu);
        return 0;
    }
    snprintf(title, tcap, "%s", g_kbd_title);
    snprintf(sub, scap, "%s", g_kbd_sub);
    snprintf(guide, gcap, "%s", g_kbd_guide);
    snprintf(initial, icap, "%s", g_kbd_initial);
    if (min_chars) *min_chars = g_kbd_min_chars;
    if (max_chars) *max_chars = g_kbd_max_chars;
    g_kbd_state = 2;
    atomic_store_explicit(&g_kbd_pending, 0, memory_order_release);
    pthread_mutex_unlock(&g_kbd_mu);
    return 1;
}

void dm_ohos_kbd_submit(int accepted, const char *text) {
    pthread_mutex_lock(&g_kbd_mu);
    if (g_kbd_state == 1 || g_kbd_state == 2) {
        g_kbd_accepted = accepted ? 1 : 0;
        snprintf(g_kbd_result, sizeof g_kbd_result, "%s", text ? text : "");
        g_kbd_state = 3;
        atomic_store_explicit(&g_kbd_pending, 0, memory_order_release);
        pthread_cond_broadcast(&g_kbd_cv);
    }
    pthread_mutex_unlock(&g_kbd_mu);
}

int front_text_input(const char *title, const char *sub, const char *guide, const char *initial, int min_chars, int max_chars, char *out, int out_cap) {
    if (!dm_front_window() || !out || out_cap <= 0) return -1;
    if (dm_thread_native_wait) dm_thread_native_wait(1);
    pthread_mutex_lock(&g_kbd_mu);
    while (g_kbd_state != 0) pthread_cond_wait(&g_kbd_cv, &g_kbd_mu);
    snprintf(g_kbd_title, sizeof g_kbd_title, "%s", title ? title : "");
    snprintf(g_kbd_sub, sizeof g_kbd_sub, "%s", sub ? sub : "");
    snprintf(g_kbd_guide, sizeof g_kbd_guide, "%s", guide ? guide : "");
    snprintf(g_kbd_initial, sizeof g_kbd_initial, "%s", initial ? initial : "");
    g_kbd_min_chars = min_chars > 0 ? min_chars : 0;
    g_kbd_max_chars = max_chars > 0 ? max_chars : 0;
    g_kbd_accepted = 0;
    g_kbd_result[0] = 0;
    g_kbd_state = 1;
    atomic_store_explicit(&g_kbd_pending, 1, memory_order_release);
    while (g_kbd_state == 1 || g_kbd_state == 2) pthread_cond_wait(&g_kbd_cv, &g_kbd_mu);
    int ok = g_kbd_accepted;
    if (ok) snprintf(out, (size_t)out_cap, "%s", g_kbd_result);
    g_kbd_state = 0;
    pthread_cond_broadcast(&g_kbd_cv);
    pthread_mutex_unlock(&g_kbd_mu);
    if (dm_thread_native_wait) dm_thread_native_wait(0);
    return ok ? 1 : 0;
}
int front_user_select(const front_user *users, int count, int allow_create, int allow_skip) {
    (void)users; (void)count; (void)allow_create; (void)allow_skip;
    return FRONT_USER_CANCEL;   // no native account picker yet: front.h's no-window rule is cancel, never infer a user
}
void front_save_failed(int err) { LOG("[ERR] front: a save was not written (errno %d); the previous commit is unchanged", err); }

// ---- startup: paths, environment, the game thread ---------------------------------------------------------------------------------
static void mkdirs(const char *p) { char b[1024]; snprintf(b, sizeof b, "%s", p); for (char *s = b + 1; *s; s++) if (*s == '/') { *s = 0; mkdir(b, 0700); *s = '/'; } mkdir(b, 0700); }
static char g_buf[5][1024];
static void env_file(const char *path) {   // KEY=VALUE per line (# comments), as front_android.c: the pack's switches without a rebuild
    FILE *f = fopen(path, "r"); char line[1024];
    if (!f) { LOG("front: no %s", path); return; }
    while (fgets(line, sizeof line, f)) {
        char *e = line + strlen(line); while (e > line && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ')) *--e = 0;
        if (!line[0] || line[0] == '#') continue;
        char *eq = strchr(line, '='); if (!eq) continue; *eq = 0; setenv(line, eq + 1, 1);
    }
    fclose(f);
}
// A pack switch that names a file or folder in the pack is written relative to the pack's root, which only the app knows: Android's pack sits under
// /sdcard/Android/data/<package>/files and its env.txt is absolute, HarmonyOS's pack is staged into the app's sandbox by the ArkTS page, so its
// env.txt holds bare paths ('aoc', 'nintendo_ext.ttf') that are put under this root here. Every pack switch the host reads as a path belongs in this
// list (today DM_AOC_DIR, DM_SHARED_FONT_EXT and DM_FPS_LOCKS are all of them).
static void env_under_root(const char *key, const char *root, char *buf, size_t cap) {
    const char *v = getenv(key);
    if (!v || !v[0] || v[0] == '/') return;
    int n = snprintf(buf, cap, "%s/%s", root, v);
    if (n < 0 || (size_t)n >= cap) { LOG("[ERR] front: %s=%s does not fit in %zu bytes: left as it is", key, v, cap); return; }
    setenv(key, buf, 1);
    LOG("front: %s=%s", key, buf);
}

// A whole-file copy (the replay timeline is text, a few MB at most); 0 on success.
static int copy_whole(const char *src, const char *dst) {
    FILE *in = fopen(src, "rb"); if (!in) return -1;
    FILE *out = fopen(dst, "wb"); if (!out) { fclose(in); return -1; }
    char b[65536]; size_t n; int ok = 0;
    while ((n = fread(b, 1, sizeof b, in)) > 0) if (fwrite(b, 1, n, out) != n) { ok = -1; break; }
    if (ferror(in)) ok = -1;
    fclose(in); if (fclose(out)) ok = -1;
    if (ok) unlink(dst);
    return ok;
}

// Start the host: argv[1] is the directory the modules were placed in (load_modules reads the NSOs from there); the module names come
// from the game profile. Called on the thread napi_bridge.c created; returns when the game exits.
void dm_ohos_diag_prepare_launch(const char *root) __attribute__((weak));
void dm_ohos_game_start(const char *root, const char *save, const char *temp) {
    mkdirs(root);
    if (dm_ohos_diag_prepare_launch) dm_ohos_diag_prepare_launch(root);
    if (dm_ohos_diag_install_exit_guard) dm_ohos_diag_install_exit_guard(root);
    // Persist active title id in <files>/last_title.txt so EntryAbility hiAppEvent can route
    // system-captured APP_CRASH / APP_FREEZE payloads into the crashed game's folder.
    {
        const char *g = strstr(root, "/games/");
        const char *tid = g ? g + 7 : NULL;
        if (g && tid && *tid && !strchr(tid, '/')) {
            char lt[1200];
            size_t prefix = (size_t)(g - root);
            if (prefix + 16 < sizeof lt) {
                memcpy(lt, root, prefix);
                snprintf(lt + prefix, sizeof lt - prefix, "/last_title.txt");
                FILE *f = fopen(lt, "w");
                if (f) { fprintf(f, "%s\n", tid); fclose(f); }
            }
        }
    }
    setenv("DM_ROOT", root, 1);
    snprintf(g_buf[0], sizeof g_buf[0], "%s/RomFS", root);  setenv("DM_ROMFS", g_buf[0], 1);
    // The save belongs to the game, not to the app: DM_SAVE is <save>/<title id>, taken from the root's last
    // path component (files/games/<title>). With one shared directory a second game's save would overwrite the
    // first's - the guest mounts whatever DM_SAVE names and knows nothing of titles.
    {
        const char *slash = strrchr(root, '/');
        const char *title = slash ? slash + 1 : root;
        if (title && *title) snprintf(g_buf[4], sizeof g_buf[4], "%s/%s", save, title);
        else snprintf(g_buf[4], sizeof g_buf[4], "%s/default", save);
        mkdirs(g_buf[4]);
        setenv("DM_SAVE", g_buf[4], 1);
        LOG("front: save %s (per title)", g_buf[4]);
    }
    mkdirs(temp); setenv("DM_TEMP", temp, 1);
    snprintf(g_buf[1], sizeof g_buf[1], "%s/shaders.dmsv", root); setenv("DM_VK_SHADERS", g_buf[1], 1);
    {
        static char prof_buf[1200];
        snprintf(prof_buf, sizeof prof_buf, "%s/profile.tsv", root);
        if (access(prof_buf, R_OK) != 0) snprintf(prof_buf, sizeof prof_buf, "%s/game_profile.tsv", root);
        setenv("DM_GAME_PROFILE", prof_buf, 0);
    }
    // OHOS is a product that must have sound, as iOS: default to the real OHAudio renderer rather than the silent sink.
    // hle_audio.c's real_audio() defaults to TARGET_OS_IPHONE (0 here), so without this every output is silent. Set before
    // env.txt with no overwrite, so a pack may still choose DM_AUDIO=0 (tests / replay).
    setenv("DM_AUDIO", "1", 0);
    {
        static char ctl_buf[1200];
        snprintf(ctl_buf, sizeof ctl_buf, "%s/ctl.txt", root);
        setenv("DM_CTL", ctl_buf, 0);
    }
    snprintf(g_buf[2], sizeof g_buf[2], "%s/env.txt", root); env_file(g_buf[2]);
    { void nvn_prof_install(void) __attribute__((weak)); if (nvn_prof_install) nvn_prof_install(); }   // r8fix17: env.txt 里的 DM_NVN_PROF 需在构造函数之后补装
    // hle_hid.c's DM_CTL polls a file the PC appends commands to. The shell cannot create a file in this
    // sandbox (SELinux allows overwriting an existing one only), so create it here; an empty file costs
    // nothing and lets `hdc file send` deliver a runtime command such as "dump" or "env ...".
    { const char *ctl = getenv("DM_CTL"); if (ctl && *ctl) { FILE *f = fopen(ctl, "a"); if (f) fclose(f); } }
    // Input recording is off by default to avoid background flush thread & per-frame overhead during
    // normal play; env.txt may opt in via DM_REC=<path>, or the player can start it on demand from the
    // in-game menu (which lazily opens DM_REC_PATH). A replay.keys the PC placed is used for this launch
    // only, then renamed: the next launch is a normal run, not the same recording again.
    {
        char rec[1200], rep[1200], used[1240], active[1240], arg[1300];
        struct stat st;
        snprintf(rec, sizeof rec, "%s/input.keys", root);
        setenv("DM_REC_PATH", rec, 0);
        snprintf(rep, sizeof rep, "%s/replay.keys", root);
        snprintf(active, sizeof active, "%s/replay.keys.active", root);
        unlink(active);   // stale from a run that crashed before it could clean up
        if (!getenv("DM_KEYS") && !stat(rep, &st) && S_ISREG(st.st_mode) && !copy_whole(rep, active)) {
            // The host reads its input timeline during init, so the copy is what it opens; the
            // original is consumed now, which keeps the next launch a normal run even after a crash.
            snprintf(arg, sizeof arg, "@%s", active);
            setenv("DM_KEYS", arg, 0);
            snprintf(used, sizeof used, "%s.used", rep);
            if (rename(rep, used)) unlink(rep);
            LOG("front: replaying %s for this launch", used);
        }
    }
    // Crash reports and guest-thread dumps use stderr directly (unlike LOG, which goes to hilog): keep them beside the pack as Android does.
    snprintf(g_buf[2], sizeof g_buf[2], "%s/log.txt", root);
    if (freopen(g_buf[2], "w", stderr)) setvbuf(stderr, NULL, _IOLBF, 0);
    env_under_root("DM_AOC_DIR", root, g_buf[2], sizeof g_buf[2]);
    env_under_root("DM_FONT_DIR", root, g_buf[2], sizeof g_buf[2]);
    env_under_root("DM_SHARED_FONT", root, g_buf[2], sizeof g_buf[2]);
    env_under_root("DM_SHARED_FONT_EXT", root, g_buf[2], sizeof g_buf[2]);
    env_under_root("DM_FPS_LOCKS", root, g_buf[2], sizeof g_buf[2]);
    if (!getenv("DM_AOC_DIR")) {   // a pack with DLC that names no folder: the pack's own aoc/
        struct stat st; snprintf(g_buf[2], sizeof g_buf[2], "%s/aoc", root);
        if (!stat(g_buf[2], &st) && S_ISDIR(st.st_mode)) setenv("DM_AOC_DIR", g_buf[2], 1);
    }
    if (!getenv("DM_FONT_DIR") && !getenv("DM_SHARED_FONT")) {
        // HarmonyOS has no macOS Arial Unicode fallback: prefer pack-local fonts/, else the lightweight
        // system HarmonyOS_Sans.ttf (342 KB TrueType, fits nn::fontll work buffers).
        struct stat st;
        snprintf(g_buf[2], sizeof g_buf[2], "%s/fonts", root);
        if (!stat(g_buf[2], &st) && S_ISDIR(st.st_mode)) {
            setenv("DM_FONT_DIR", g_buf[2], 1);
        } else {
            static const char *const kSysFonts[] = {
                "/system/fonts/HarmonyOS_Sans.ttf",
                "/system/fonts/HarmonyOS_Sans_Condensed.ttf",
                "/system/fonts/NotoSans-Regular.ttf",
            };
            for (size_t i = 0; i < sizeof(kSysFonts) / sizeof(kSysFonts[0]); i++) {
                if (access(kSysFonts[i], R_OK) == 0) {
                    setenv("DM_SHARED_FONT", kSysFonts[i], 1);
                    LOG("front: default shared font %s", kSysFonts[i]);
                    break;
                }
            }
        }
    }
#ifdef DM_RELEASE
    /* BD2 debug session: keep DM_CTL alive in the release build so the trace env can be switched at runtime */
#endif
    if (g_op_mode_override == 0 || g_op_mode_override == 1) {
        setenv("DM_OPMODE", g_op_mode_override == 0 ? "0" : "1", 1);
        LOG("front: opmode override = %s", g_op_mode_override == 0 ? "0 (handheld)" : "1 (docked)");
    }
    LOG("front: root %s", root);
    for (int i = 0; i < 600 && !dm_front_window(); i++) usleep(20 * 1000);   // the XComponent surface normally arrives in a few frames
    if (!dm_front_window()) LOG("[ERR] front: no window after 12 s: the game starts headless (nothing will be shown)");
    // the same layout as the Android pack: mods/ holds the rewritten modules (load_modules reads <dir>/<name>.patched.bin)
    snprintf(g_buf[3], sizeof g_buf[3], "%s/mods", root);
    int argc = 2; static char *argv[8]; argv[0] = (char *)"dmhost"; argv[1] = g_buf[3];
    int main(int, char **);   // host/main.c
    main(argc, argv);
    {   // the replay copy is for this launch only; a crash leaves it, and the next start unlinks it
        char active[1240];
        snprintf(active, sizeof active, "%s/replay.keys.active", root);
        unlink(active);
    }
    LOG("front: the game returned");
}
