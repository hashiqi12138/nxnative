// OHOS backend shim: the part of main's NVN backend API (nvn_mtl.h / nvn_obj.h, implemented upstream in the Metal nvn_mtl.m)
// that the additive Vulkan backend (dm/gfx/vk) does not provide. Stats / capture / pipeline-archive / present-shape queries are
// inert here; the core calls forward to the Vulkan backend's existing entry points. The texture/program pin and queue-state
// calls are no-ops for bring-up (the Vulkan backend resolves descriptors immediately and replays one queue) — verify on device.
#include <stdint.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sys/mman.h>
#include "nvn_obj.h"
#include "nvn_mtl.h"
#include "nvn_capture.h"
#include "nvn_accel.h"
#include "nvn_raytrace.h"
#include "nvn_hmap.h"
#include "hle_movie_avc.h"

// ---- globals the Vulkan backend references (gfx_vk_core.c, gfx_vk_shader.c) ----
uint64_t g_nvn_discards[2];
void (*g_nvn_on_shader)(const uint8_t *, const void *, uint64_t, uint32_t);

// ---- memory pool ----
extern void vk_pool_mark_addressed(const void *mem, uint64_t size);
extern void vk_pool_set_flags(const void *mem, int flags);
void mtl_pool_addressed(const void *mem, uint64_t size) { vk_pool_mark_addressed(mem, size); }
void mtl_pool_replace(const void *const *del, int ndel, const void *const *add, const uint64_t *size, int nadd) {
    for (int i = 0; i < ndel; i++) mtl_pool_del(del[i]);
    for (int i = 0; i < nadd; i++) {
        mtl_pool_add(add[i], size[i]);
        vk_pool_set_flags(add[i], NVN_MEMORY_POOL_FLAGS_VIRTUAL | NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS);
    }
}
void mtl_sp_phys_gone(const void *mem, uint64_t size) { (void)mem; (void)size; }
void mtl_bbuf_add(const void *buf_obj, const void *pool, const void *mem, uint64_t size) { (void)buf_obj; (void)pool; (void)mem; (void)size; }
void mtl_bbuf_del(const void *buf_obj) { (void)buf_obj; }
void mtl_bbuf_drop_pool(const void *pool) { (void)pool; }
void mtl_alias_drop_range(const void *pool, const void *base, uint64_t off, uint64_t size) { (void)pool; (void)base; (void)off; (void)size; }
int mtl_addr_known(uint64_t addr, uint64_t len) { void *buf; uint64_t off; return mtl_addr(addr, len, &buf, &off); }

// ---- submit / queue / fence ----
void mtl_prepare(void) {}
void mtl_queue_activate(uint64_t serial) { (void)serial; }
void mtl_queue_forget(uint64_t serial) { (void)serial; }
uint64_t mtl_completed_fence(void) { return mtl_last_fence(); }
int mtl_wait_acq(uint64_t fence, uint64_t timeout_ns) { return mtl_wait(fence, timeout_ns); }
void mtl_arch_save(int wait_ms, int ending) { (void)wait_ms; (void)ending; }
void mtl_set_queue_origin_lower_left(int on) { (void)on; }
void mtl_wait_gl_event(void *event, uint64_t value) { (void)event; (void)value; }
// The Vulkan backend has no Metal shared event. GL syncs are not produced on OHOS, so this entry point stays inert.
// dm_gfx_suspend's drain worker (hle_nvn.c): wait for the GPU work already submitted, not for new work (the graphics
// gate is closed). The Vulkan backend's last fence is the newest submission; mtl_wait releases when it completes.
void mtl_suspend_drain(void) { mtl_wait(mtl_last_fence(), 3000000000ull); }

// ---- present ----
void mtl_present_layer(uint32_t w, uint32_t h) { (void)w; (void)h; }
void mtl_present_screen(uint32_t w, uint32_t h) { (void)w; (void)h; }
uint64_t mtl_present_screen_wait(double period) { (void)period; return 0; }
int mtl_present_screen_wait_timeout(double period, uint64_t timeout_ns, uint64_t *waited_ns) {
    (void)period; (void)timeout_ns; if (waited_ns) *waited_ns = 0; return 1;
}
void mtl_present_wait_texture(uint64_t ticket, uint64_t copy) { (void)copy; mtl_present_wait(ticket); }
extern void vk_present_progress(uint64_t *queued, uint64_t *done);
void mtl_present_progress(uint64_t *queued, uint64_t *done) { vk_present_progress(queued, done); }
static _Atomic uint64_t g_rec_frame;
void mtl_present_recorded(uint64_t frame) { uint64_t w = atomic_load(&g_rec_frame); while (frame > w && !atomic_compare_exchange_weak(&g_rec_frame, &w, frame)) {} }

// ---- HDR output, depth reset, replay-thread table and queue timing (upstream additions after 8e38d3e0) ----
// OHOS presents SDR only: DM_HDR is not read, and vi answers SDR (0 = SDR, no peak).
int mtl_hdr_requested(void) { return 0; }
int mtl_hdr_vi(uint16_t *peak) { if (peak) *peak = 0; return 0; }
int mtl_hdr_vi_answer(void) { return 0; }
// nvnDeviceInitialize resets the depth mode (upstream ec22116a: nvn/shaders reset depth state on device init and key
// the cache by depth). The Vulkan replay keeps its own g_depth_zero, and its initial value is 1 (near = 0, the D3D and
// Metal convention), so an empty body left every game on the wrong clip-space convention: k.clip_neg1 became 0, the
// vertex shaders kept the near=0 entry, and the geometry was clipped away - a black picture with the frame counter
// still running (Zelda: BotW on this port). Reset it to NVN's default the way nvn_mtl.m's does.
void mtl_device_reset_depth(void) {
    mtl_set_depth_zero(0);   // NVN's default: near = -w (GL); declared in nvn_mtl.h
}

// ---- immutable host program descriptors (nvn_owner.m own_prog_record, upstream 5cd94346) ----
// NVN reads an NVNprogram at BindProgram, so a game may finalize, reuse or unmap its guest storage before the command
// buffer is submitted (Xenoblade Chronicles 2 Switch 2 Edition, Torna). The Vulkan replay keeps the pointer in
// p_bind_program and reads the program again at replay (gfx_vk_exec.c bind_program calls prog_key on it), so it needs the
// same never-freed host copy nvn_owner.m makes for Metal. Keyed by the program's initialization serial: address reuse
// never aliases a newer program onto an older record, and a by-value copy (which carries the serial but not the
// address) finds the same entry.
enum { OHOS_PROG_SLAB_N = 256 };
typedef struct ohos_prog_slab { prog_t items[OHOS_PROG_SLAB_N]; struct ohos_prog_slab *next; } ohos_prog_slab;
static ohos_prog_slab *g_ohos_prog_slabs;
static unsigned g_ohos_prog_slab_used = OHOS_PROG_SLAB_N;
static nvn_hmap g_ohos_prog_desc = {.klen = 8};
static pthread_mutex_t g_ohos_prog_mu = PTHREAD_MUTEX_INITIALIZER;

static prog_t *ohos_prog_alloc_locked(const prog_t *src) {
    if (g_ohos_prog_slab_used >= OHOS_PROG_SLAB_N) {
        ohos_prog_slab *s = calloc(1, sizeof *s);
        if (!s) return NULL;
        s->next = g_ohos_prog_slabs; g_ohos_prog_slabs = s; g_ohos_prog_slab_used = 0;
    }
    prog_t *dst = &g_ohos_prog_slabs->items[g_ohos_prog_slab_used++];
    *dst = *src;
    return dst;
}

const prog_t *own_prog_record(const prog_t *p) {
    if (!p) return NULL;
    uint64_t ser = p->serial;
    pthread_mutex_lock(&g_ohos_prog_mu);
    if (!ser) {   // never initialized with a serial: no key to file it under, so every call gets its own snapshot
        const prog_t *copy = ohos_prog_alloc_locked(p);
        pthread_mutex_unlock(&g_ohos_prog_mu);
        return copy;
    }
    const prog_t *have = nvn_hm_get(&g_ohos_prog_desc, &ser);
    if (have && !memcmp(have, p, sizeof *p)) { pthread_mutex_unlock(&g_ohos_prog_mu); return have; }
    // A different descriptor under the same serial (a caller mutated fields without minting a new serial, as the unit
    // tests do): keep its own snapshot without displacing the canonical entry.
    const prog_t *copy = ohos_prog_alloc_locked(p);
    if (!have) nvn_hm_put(&g_ohos_prog_desc, &ser, (void *)copy);
    pthread_mutex_unlock(&g_ohos_prog_mu);
    return copy;
}

const prog_t *own_prog_find(uint64_t serial) {
    if (!serial) return NULL;
    pthread_mutex_lock(&g_ohos_prog_mu);
    const prog_t *have = nvn_hm_get(&g_ohos_prog_desc, &serial);
    pthread_mutex_unlock(&g_ohos_prog_mu);
    return have;
}
// The Metal replay thread's address-to-pool table (nvn_mtl.m pc_tab); the Vulkan replay has no such cache.
void mtl_pc_claim(void) { }
// Queue timing comes from the Metal submission path; the Vulkan backend logs its own present breakdown instead.
double mtl_gpu_queue_ms(uint64_t f) { (void)f; return -1; }
int mtl_present_queue_ms(uint64_t n, double *ms) { (void)n; if (ms) *ms = 0; return 0; }

// ---- display link ----
uint64_t mtl_link_drain_take_ns(void) { return 0; }
int mtl_link_rate(void) { return 60; }
int mtl_link_screen_slow(int rate) { (void)rate; return 0; }
int mtl_link_stalled(void) { return 0; }
int mtl_link_tick(uint64_t n, double *target, double *lead_ms, int *ticks, double *gap_ms) {
    (void)n; if (target) *target = 0; if (lead_ms) *lead_ms = 0; if (ticks) *ticks = 0; if (gap_ms) *gap_ms = 0; return 0;
}
int mtl_link_wait_ticks(int ticks, uint64_t timeout_ns) { (void)ticks; (void)timeout_ns; return 1; }
// The readiness check the acquire waits on upstream (vnv_mtl.m: a CVDisplayLink tick). OHOS has no display link - the
// present mode paces the game (front_screen_max_fps returns 0 for that reason) - so every hold is already over and the
// acquire never waits. Returning 1 is what "the link's tick has passed" means here.
int mtl_link_ready_tick(int vsyncs) { (void)vsyncs; return 1; }
int mtl_link_ready_ticks(int ticks) { (void)ticks; return 1; }
// The present-queue readiness checks. Upstream they compare the presented frame counter with what the swapchain has
// retired; here every present is synchronous on the Vulkan replay (mtl_present_wait above waits inline), so by the time
// the caller asks, the frame it asks about is already on screen. 1 is "nothing to wait for".
int mtl_present_screen_ready(void) { return 1; }
int mtl_present_texture_ready(uint64_t ticket, uint64_t copy) { (void)ticket; (void)copy; return 1; }
int mtl_snap_acquire_ready(void) { return 1; }   // snapshots are off (mtl_snap_on is 0), and upstream returns 1 then
// The fine frame step only changes how a late frame of a 30 fps cap is shown on a 60 Hz link. The Vulkan replay's
// present mode decides pacing, so there is nothing to switch.
void mtl_set_fstep_fine(int on) { (void)on; }
// Active host frame-rate cap (upstream 1d74ab7d6, Metal GPU clock keeper); Vulkan replay paces on FIFO present.
void mtl_set_present_cap_fps(int fps) { (void)fps; }
// Packaged-texture spares and the sparse-pool counter are Metal bookkeeping; the Vulkan replay holds neither.
void mtl_spare_stats(uint64_t *held, uint64_t *trimmed, uint64_t *trimmed_mb) {
    if (held) *held = 0; if (trimmed) *trimmed = 0; if (trimmed_mb) *trimmed_mb = 0;
}
void mtl_pkg_edge_stats(uint64_t *allocs, uint64_t *bytes, uint64_t *peak_bytes, uint64_t *fails, uint64_t *fail_bytes) {
    if (allocs) *allocs = 0; if (bytes) *bytes = 0; if (peak_bytes) *peak_bytes = 0;
    if (fails) *fails = 0; if (fail_bytes) *fail_bytes = 0;
}
void mtl_sparse_alias_delta(int delta) { (void)delta; }
// hle_hid.c's "memtrim" console command asks the backend to give memory back. The Vulkan replay has no prewarm or
// spare pool to trim, so there is nothing to release; the command stays accepted and does nothing.
void dm_gfx_memtrim(void) { }

// ---- textures / programs / samplers ----
void mtl_set_samp_pool_n(int n) { (void)n; }
void mtl_tex_pin(uint64_t serial) { (void)serial; }
void mtl_tex_unpin(uint64_t serial) { (void)serial; }
// NVN image handles are texture-pool indices (nvnDeviceGetImageHandle returns the id as-is, hle_nvn.c BindImage stores it),
// so a RegisterImage registration must land in the same ID table the descriptor path looks up. As a no-op, every texture the
// game registered only as an image was unknown to vk_tex_by_id and its storage-image slots got the dummy view: the draws ran
// and their OpImageWrite stores went nowhere. FINAL FANTASY TACTICS - The Ivalice Chronicles composites its whole UI that way,
// in attachment-less passes that write the window texture through image slots only, so the window stayed black (2026-12-28).
// The Vulkan image carries STORAGE usage for every colour format anyway (gfx_vk_tex.c img_new), so unlike the Metal path the
// IMAGE flag is not forced into the storage key: the image must stay the same vkimg_t the present path looks up.
void mtl_reg_image(int id, const tex_t *t, const view_t *v) { mtl_reg_tex(id, t, v); }
void mtl_tex_gpu_written(const tex_t *t) { (void)t; }
void mtl_tex_linear_cpu_written(const tex_t *t) { (void)t; }
void mtl_prog_unpin(prog_t *p) { (void)p; }
// the queue rebinds the record to this job-owned copy (nvn_queue.inc); without the struct copy replay sees a zeroed prog_t and skips every draw. Vulkan resolves shaders by key, so no Metal library pinning
void mtl_prog_snapshot(prog_t *copy, const prog_t *source) { *copy = *source; }// Streaming submissions (upstream nvn_queue.inc nvn_queue_submit): the job is published before its remaining recording is copied, so
// the worker replays closed nodes while the game thread still records. 0.8.9 keeps streaming off for the Vulkan replay (it fills one
// command buffer per submission serially) and coalesces consecutive jobs instead; DM_NVN_SUB_STREAM=1 re-enables our r8fix switch
// (in a heavy battle the guest's nvnQueueSubmitCommands waited on g_sub_mu ~12 ms) for A/B against that path.
int mtl_sub_stream_on(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("DM_NVN_SUB_STREAM"); v = e && atoi(e); }
    return v;
}
extern int vk_sub_can_coalesce(int has_write);
extern void vk_sub_coalesce_step(void);
int mtl_sub_can_coalesce(int has_write) { return vk_sub_can_coalesce(has_write); }
void mtl_sub_coalesce_step(int sync_barrier, int ub_changed, int queue_switch) {
    (void)sync_barrier; (void)ub_changed; (void)queue_switch;
    vk_sub_coalesce_step();
}uint64_t mtl_reg_gen_now(void) { return 0; }
void mtl_sub_set_reg_gen(uint64_t rg) { (void)rg; }
extern int vk_cs_sb_masks(uint64_t serial, uint32_t *ro, uint32_t *wr);
void mtl_cs_sb_masks(uint64_t serial, uint32_t *ro, uint32_t *wr) {
    if (ro) *ro = 0;
    if (wr) *wr = 0xffffu;
    if (ro && wr) (void)vk_cs_sb_masks(serial, ro, wr);
}
// Reached only for a job already open for streaming (j->open), which never happens here; the snapshot itself is the same copy.
void mtl_prog_snapshot_pin(prog_t *copy, const prog_t *source) { *copy = *source; }
void mtl_prog_prefetch(const prog_t *p) { (void)p; }
void mtl_prog_forget(const prog_t *p) { (void)p; }
void mtl_dlss_forget(uint64_t serial) { (void)serial; }
int mtl_tex_init_gl(tex_t *t, uint32_t name) { (void)t; (void)name; return 0; }
int mtl_tex_movie_write(const tex_t *t, const void *src, int w, int h, size_t row) {
    (void)t; (void)src; (void)w; (void)h; (void)row; return 0;
}
int mtl_tex_movie_active(const tex_t *t) { (void)t; return 0; }
void mtl_tex_movie_drop(const tex_t *t) { (void)t; }

// ---- lifecycle / stats hooks of the upstream Metal side (dm_gfx_quit_begin, the frame summary's geometry line, counter timestamps) ----
// The OHOS backend has no prewarm and no submission timestamps; the geocomp stats are empty (the Vulkan replay's geometry path reports through its own logs)
void mtl_warm_stop(void) { }   // dm_gfx_quit_begin: no pipeline prewarm to stop on OHOS
void mtl_sub_ready(uint64_t guest_ns) { (void)guest_ns; }   // the submission's ready time: no counter-timestamp spans on OHOS
int mtl_gpu_done(uint64_t frame, uint64_t *end) { (void)frame; if (end) *end = 0; return -1; }
uint64_t mtl_geocomp_stats(char *out, size_t cap) { (void)out; (void)cap; return 0; }   // geometry compute-path stats: none on the Vulkan replay

// ---- snapshots / probes / prebuild ----
int mtl_snap_on(void) { return 0; }
uint64_t mtl_snap_acquire_wait(void) { return 0; }
int mtl_snap_acquire_wait_timeout(uint64_t timeout_ns, uint64_t *waited_ns) { (void)timeout_ns; if (waited_ns) *waited_ns = 0; return 1; }
int mtl_probe_ramp_on(void) { return 0; }
int mtl_pso_prebuild_tool(void) { return 0; }
void mtl_ab_gpu(uint64_t f, double gpu_ms, double frame_ms) { (void)f; (void)gpu_ms; (void)frame_ms; }

// ---- stats (inert) ----
unsigned mtl_cpu_tex_count(void) { return 0; }
uint64_t mtl_pkg_edge_skips(void) { return 0; }
void mtl_sm_stats(uint64_t *a, uint64_t *b, uint64_t *c) { *a = *b = *c = 0; }
void mtl_fb_stats(uint64_t *a, uint64_t *b, uint64_t *c, uint64_t *d) { *a = *b = *c = *d = 0; }
void mtl_dbnd_stats(uint64_t *a, uint64_t *b, uint64_t *c, uint64_t *d) { *a = *b = *c = *d = 0; }   // VK replays depth bounds without the Metal encoder's stats
void mtl_dispatch_barrier_stats(uint64_t *a, uint64_t *b, uint64_t *c, uint64_t *d) { *a = *b = *c = *d = 0; }
void mtl_hybrid_stats(uint64_t *a, uint64_t *b, uint64_t *c) { *a = *b = *c = 0; }
void mtl_gsb_stats(uint64_t *a, uint64_t *b) { *a = *b = 0; }
void mtl_tf_stats(uint64_t v[4]) { for (int i = 0; i < 4; i++) v[i] = 0; }
void mtl_pool_stats(uint64_t s[POOL_STATS]) { for (int i = 0; i < POOL_STATS; i++) s[i] = 0; }
void mtl_cshoist_stats(uint64_t *a, uint64_t *b, uint64_t *c) { *a = *b = 0; for (int i = 0; i < 8; i++) c[i] = 0; }
void mtl_geohoist_stats(uint64_t *a, uint64_t *b, uint64_t *c) { *a = *b = 0; for (int i = 0; i < 6; i++) c[i] = 0; }
void mtl_geomesh_stats(uint64_t *a, uint64_t *b, uint64_t *c, uint64_t *d, uint64_t *e) { *a = *b = *c = *d = 0; for (int i = 0; i < 4; i++) e[i] = 0; }
void mtl_pso_line(char *out, size_t n) { if (n) out[0] = 0; }

// ---- capture (inert) ----
void nvn_cap_submit(int n, const uint64_t *handles) { (void)n; (void)handles; }
void nvn_cap_present(const tex_t *t, const int crop[4]) { (void)t; (void)crop; }
void nvn_cap_queue(uint64_t serial, int waits) { (void)serial; (void)waits; }

// ---- dirty-tracking wrappers (the core lives in nvn_dirty.c; these are the backend's retirement / defrag hooks) ----
// Must route through dm_guest_write_prepare (nvn_dirty.c prep_write) rather than raw mprotect(RW):
// raw mprotect(RW) flips the kernel VMA writable while leaving nvn_dirty's page state at PG_PROT,
// so later CPU writes never fault and vk_pools_sync_() permanently stops syncing those pages in
// copied pools (causing strobing black/corrupted frames once vk_tex_sweep/img_drop runs).
extern void dm_guest_write_prepare(void *addr, size_t len);
void nvn_dirty_release(const void *addr, size_t len) {
    if (!len) return;
    dm_guest_write_prepare((void *)addr, len);
}
uint64_t nvn_dirty_released(void) { return 0; }
int nvn_dirty_runs(void) { return 0; }
int nvn_dirty_defrag(int (*remap_ro)(void *, size_t)) { (void)remap_ro; return 0; }

// ---- host front end / movie / debug hooks ----
int front_ctrl_support(int min, int max) { (void)min; (void)max; return 0; }   // no controller applet on OHOS
int front_fullscreen_handoff(void) { return -1; }
void vk_tex_pool_move(int from, int to, int count);
void mtl_tex_pool_move(int from, int to, int count) { vk_tex_pool_move(from, to, count); }
// mavc_bt709 is implemented in movie_avc_ohos.c alongside the OH_VideoDecoder backend.
// Upstream's post-first-use question for a registered texture (nvn_ft_poll): the Metal backend answers from its storage copy.
// Forward tex_dirty_upload rewrites (nvn_ft_poll) into the Vulkan texture cache so CPU-filled
// textures written without an NVN flush (e.g. TotK's 121-layer ASTC terrain arrays) get uploaded.
int vk_tex_cpu_rewritten(const tex_t *t);
int mtl_tex_cpu_rewritten(const tex_t *t) { return vk_tex_cpu_rewritten(t); }
int mtl_tex_cpu_flushed(const tex_t *t) { return vk_tex_cpu_rewritten(t); }
// The display link's pacing mode (120 fps following the screen): a Metal-only pacer. The OHOS present is FIFO-paced instead,
// so the mode is accepted and ignored.
void mtl_link_mode_set(int mode) { (void)mode; }
void dm_gfx_restop(void) {}
void dm_gfx_bufsnap(const char *key, uint64_t a, size_t n, const char *path) { (void)key; (void)a; (void)n; (void)path; }

// ---- Objective-C runtime (no ObjC on OHOS; the shared sources' autorelease pools are inert) ----
void *objc_autoreleasePoolPush(void) { return NULL; }
void objc_autoreleasePoolPop(void *p) { (void)p; }

// ---- NVN2 ray tracing (upstream 8d62601f, nvn_raytrace.h / nvn_accel.h) ----
// The Vulkan backend has no acceleration-structure path: a game that builds one gets sizes of 0 and a program
// that fails to initialize, which is what the caller already handles for a device without the extension. The
// group handle writes nothing, so its 16-byte token prefix stays zero as the API's contract allows.
void mtl_as_sizes(const nvn_as_build *build, uint64_t *storage, uint64_t *scratch, uint64_t *update) {
    (void)build; if (storage) *storage = 0; if (scratch) *scratch = 0; if (update) *update = 0;
}
int mtl_rt_program_set(prog_t *program, int count, const NVNshaderData *modules,
                       uint32_t trace_depth, uint32_t callable_depth, uint32_t flags) {
    (void)program; (void)count; (void)modules; (void)trace_depth; (void)callable_depth; (void)flags;
    return 0;   // no ray-tracing pipeline: the program is not initialized
}
void mtl_rt_group_handle(const prog_t *program, const int32_t indices[3], void *out16) {
    (void)program; (void)indices; (void)out16;   // the token prefix stays zero
}
