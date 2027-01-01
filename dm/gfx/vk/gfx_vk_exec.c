// Android port, Vulkan backend: the command replay (mtl_exec, see gfx_vk.h and nvn_obj.h's record format).
// State records update a shadow of the NVN state; a draw or dispatch turns it into a pipeline (cached by everything that shapes it), descriptor sets (one per
// stage, filled from the shader's reflection: uniform slots, the shader's c1, the driver's c0 / c2 segments, textures and samplers by handle, images, storage
// buffers) and the draw. Render passes open lazily at the first draw or clear after SetRenderTargets and close before anything that is not drawing.
// Version 1 orders everything with whole-pipeline barriers around passes, copies and dispatches.
#if defined(DM_OHOS)
#include <malloc.h>
#endif
#include "gfx_vk.h"
#include "gfx_vk_gbuf_defer.h"
#include "dmsh_abi.h"
#include "nvn_primitive.h"
#include "nvn_dbnd.h"
#include "nvn_hmap.h"
#include <math.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#include <sys/resource.h>
#include <unistd.h>

// OHOS port: the refactor branch's crash helpers, mapped to main's crash.c. The pipeline-build note becomes the dump hook;
// a thread's name comes from /proc (main's crash.c has no per-thread name lookup).
static void crash_add_note_hook(void (*fn)(void)) { extern void crash_set_dump_hook(void (*)(void)); crash_set_dump_hook(fn); }
static void crash_thread_name(unsigned tid, char *out, size_t n) {
    char p[64]; snprintf(p, sizeof p, "/proc/self/task/%u/comm", tid); out[0] = 0;
    FILE *f = fopen(p, "r"); if (f) { if (fgets(out, (int)n, f)) out[strcspn(out, "\n")] = 0; fclose(f); }
    if (!out[0]) snprintf(out, n, "?");
}

VkPipelineLayout vk_pipeline_layout(VkDescriptorSetLayout sets[5], int nsets);
void vk_shader_c1(vkshader_t *s, VkBuffer *buf, VkDeviceSize *off, VkDeviceSize *len);
VkBufferView vk_tbuf_view(const tex_t *t);
void vk_sub_update(uint64_t dst, const void *data, uint64_t n);
int prog_key(const prog_t *p, unsigned st, uint8_t key[8]);

// ---------------- NVN state shadow ----------------
static struct {
    const prog_t *prog; vkshader_t *sh[6]; int prog_ok;
    p_bind_buf ubo[6][16], ssbo[6][16];
    uint64_t tex[6][256], samp[6][128], img[6][32], tex_sseq[6][256], samp_sseq[6][128];   // *_sseq: the sampler registrations made before the bind (gfx_vk_tex.c vk_samp_at)
    blend_st blend[8]; color_st color; chmask_st chmask; ms_st ms; poly_st poly; ds_st ds;
    uint32_t vattr[16]; vs_st vstream[16]; NVNbufferRange vbuf[16];
    float vp[16][4]; float dnear, dfar; p_scissor sc; int sc_set; uint8_t vp_sw[16][4];   // vp_sw: viewport swizzles XOR the identity (p_vp_swizzle)
    int sref[2], smask[2], swmask[2];
    p_poly_offset pofs; float blendc[4]; int depth_clamp, rast_discard, prim_restart;
    tex_t rt_col[8], rt_dep; view_t rt_cview[8], rt_dview; uint8_t rt_has_col[8], rt_has_cview[8], rt_has_dep, rt_has_dview; int rt_n; uint32_t rt_bad[8];   // rt_bad: the first word of a colour slot that is not a texture object (traces)
    int64_t row_stride, image_stride;
    uint8_t push[2][0x800];   // NVN2 push constants (c[24]): graphics [0], compute [1] (8 x 256-byte banks)
    // the open render pass
    int pass_open; uint32_t pass_w, pass_h; VkFormat cfmt[8], dfmt; VkImageAspectFlags daspect; uint32_t samples; int ncol;
    VkPipeline bound_pipe; int rp_pass;   // rp_pass: the open pass began with vkCmdBeginRenderPass
#if defined(DM_OHOS)
    int rt_depth_hidden;   // DM_VK_RT_SUB_DEPTH: [C, D] -> [C] / [C] -> [C, D] continuation; depth stays physically attached, tests/writes disabled
    uint8_t rt_col_hidden; // DM_VK_RT_SUB_DEPTH: bitmask of physically attached color slots logically unbound (wmask forced 0)
#endif
    uint8_t dup_prefer;    // preferred attached slots when S.rt_col aliases one subresource at several colour slots (upstream nvn_mtl.m rt_dup_omit)
    uint8_t dup_omit;      // bitmask of colour slots omitted as exact-subresource duplicates in the open pass
    int tex_base, samp_base;
    p_depth_bounds dbnd;
    float line_width;
} S;
static int dbnd_hw_on(void) { static int on = -1; if (on < 0) { const char *e = getenv("DM_VK_DBND"); on = e ? atoi(e) != 0 : (V.has_depth_bounds && V.props.vendorID != 0x19e5u); } return on; }
static int wline_hw_on(void) { static int on = -1; if (on < 0) { const char *e = getenv("DM_VK_WLINE"); on = e ? atoi(e) != 0 : V.has_wide_lines; } return on; }
static p_tf_bind g_tf[4]; static uint64_t g_tf_off[4]; static int g_tf_on, g_tf_in_pass; static uint32_t g_tf_verts;   // transform feedback: buffers, bytes written into each, capture on, a capture in the open pass (xfb_begin), vertices captured since Begin
static int g_depth_zero = 1, g_lower_left;
void mtl_set_depth_zero(int on) { g_depth_zero = on; }
void mtl_set_origin_lower_left(int on) { g_lower_left = on; }
// NVN's upper-left mode has clip space y up (as Metal and D3D): it is drawn with a flipped viewport over the same top-left rectangle, lower-left mode without
// one; the scissor is then never flipped and the winding follows nvn_mtl.m's. Drawn the other way, every blit flipped the picture (NEO docked: upside down)
// and the winding had to be inverted. DM_VK_FLIPY=0 brings the old way back
#include <dlfcn.h>
static int g_flipy;
// Lower-left mode then stores the window image bottom-up (GL's rows), so the present flips it as nvn_mtl.m does (Celeste's MonoGame keeps NVN's default lower-left origin)
int vk_window_bottom_up(void) { return g_lower_left && g_flipy; }
static void state_reset(void) {
    memset(&S, 0, sizeof S);
    S.dnear = 0; S.dfar = 1;
    S.chmask.mask = 0xffffffffu;
    S.color.logic_op = 3;
    S.poly.front = 1; S.poly.mode = 2;
    S.ds.dw = 1; S.ds.df = 2; S.ds.sf_f = S.ds.sf_b = 8; S.ds.fail_f = S.ds.zfail_f = S.ds.zpass_f = S.ds.fail_b = S.ds.zfail_b = S.ds.zpass_b = 1;
    S.smask[0] = S.smask[1] = S.swmask[0] = S.swmask[1] = 0xff;
    for (int i = 0; i < 8; i++) { S.blend[i].target = i; S.blend[i].src_rgb = S.blend[i].src_a = 2; S.blend[i].dst_rgb = S.blend[i].dst_a = 1; S.blend[i].eq_rgb = S.blend[i].eq_a = 1; }
}
static void prewarm_start(void); static void compute_warm_start(void); static void build_dump(void);
static uint64_t g_set_epoch = 1;   // the submission the descriptor set cache belongs to (stage_set)
static int32_t g_pass_bb[4];   // bounding box of the scissors the open pass's draws used (x0 y0 x1 y1)
static int g_cb_draws;   // draws in the command buffer being recorded (vk_cmd_split after DM_VK_CB_DRAWS draws, 0 = never)
static int g_psplit, g_psplit_depth, g_psplit_now, g_ord_parts, g_setsplit;   // DM_VK_PASS_SPLIT / _DEPTH (prepare_draw); g_psplit_now: the pass being begun goes on with the one just ended (begin_pass cuts before it);
                                                                    // g_ord_parts: ordinary DM_VK_CB_DRAWS cuts in this submission, kept to the old 15 (MAIN_CBS was 16): the extra parts are for pass splits
static int g_var_now;   // the bisection's change for the draw being recorded (see g_bis_var)
static int g_tracing;   // the draw being recorded is the one the bisection found (its descriptors are logged)
// replay counters, printed by gfx_vk_present.c every 600 presents (draws done and skipped by reason, passes, clears folded into load ops, dispatches)
struct { uint64_t draws, skip_prog, skip_rt, skip_pipe, passes, folded, dispatches, pipes_built, rt_kept, ns_exec, ns_desc, ns_pipe, max_pass_draws; } g_vkst; static uint64_t g_pass_draws;   // ns_*: time in the replay, its descriptor sets, its pipeline keys and lookups
static inline uint64_t tnow(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
// The per-draw timers (about 10 a draw, ~3,000 draws a frame): the arm64 counter register read directly, a few ns against clock_gettime's ~20-40, in ns
static inline uint64_t tick(void) {
#if defined(__aarch64__)
    static uint64_t q; if (!q) { uint64_t f; __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f)); q = (1000000000ull << 32) / f; }
    uint64_t c; __asm__ volatile("mrs %0, cntvct_el0" : "=r"(c)); return (uint64_t)(((unsigned __int128)c * q) >> 32);
#else
    return tnow();
#endif
}
// Measurement switches, read again at every submission so DM_CTL "env" lines change them while the game runs (never for normal play: they draw wrong):
// DM_VK_X_NOBAR=1 no barrier before a pass, DM_VK_X_DEPTH=1 depth neither loaded nor stored, DM_VK_X_COLOR=1 colour not loaded unless cleared
static int g_x_nobar, g_x_depth, g_x_color, g_x_cbdraws, g_x_tracepass = -1, g_sub_pass;   // DM_VK_TRACE_PASS=n: log every draw of the submission's pass n (once)
static int g_x_listpasses;
static int g_trace_brief;   // DM_VK_TRACE_BRIEF=1: with DM_VK_TRACE_PASS=-2 only the "--- pass" lines (skip ended-from / barrier / dispatch lines), for long windows
static unsigned long long g_trace_from, g_trace_to = ~0ull;   // DM_VK_TRACE_FROM/_TO: pass listing only between these presents (release builds cache env once, so a window set at launch)
uint64_t vk_replay_ns(void) { return g_vkst.ns_exec; }   // the replay time so far (gfx_vk_present.c: a frame's cost for the adaptive rate)
// flicker experiments (DM_CTL env lines, read every submission): DM_VK_X_NOSETC no descriptor set reuse, DM_VK_X_NODRVC no driver segment reuse, DM_VK_X_LANDCUT deferred
// uniform updates land at each cut, DM_VK_X_NOKEEP no pass kept for the same targets, DM_VK_X_NOSHC no shadow reuse
static int g_fdz;  // DM_VK_FDZ（实时）：Adreno 深度剔除规避默认仅对 Qualcomm 开启，显式环境变量优先（pipeline key fdz）
static int g_x_nosetc, g_x_nodrvc, g_x_landcut, g_x_nokeep, g_x_nocd, g_x_nobc, g_x_cutany, g_lrz_touch, g_xfb_on = 1, g_x_nogs, g_spv_alt, g_x_noclipmap; int g_x_noshc;   // g_xfb_on: DM_VK_XFB=0 captures no transform feedback (A/B)
static int g_x_nosetmemo, g_x_setverify;   // DM_VK_X_NOSETMEMO=1 (live, A/B): no per-stage set memo; DM_VK_X_SETVERIFY=1 (live): one memo hit in 64 checked (see stage_set)
int vk_bar_clean;   // r8fix14: 上一条记录的命令是全命令屏障且其后无 GPU 工作：下一次 begin_pass 的前置全屏障重复，可跳过
static int g_x_nobarclean;   // DM_VK_X_NOBARCLEAN=1 (live, A/B): 不跳过 begin_pass 的重复全屏障（r8fix14 开关，默认 0）
static int g_memo_prof;   // DM_VK_MEMO_PROF: report descriptor memo counters every 300 submissions
static void memo_prof_report(void);
static int g_x_batchw = 1;   // DM_VK_X_BATCHW=0 (live, A/B): write a new set's descriptors one vkUpdateDescriptorSets per descriptor (the old Maleoon workaround); default one call for the whole set
static int g_x_rtdup;   // DM_VK_RT_DUP (live): 1 changes dynamic stores only; 2 removes exact duplicate views in traditional render passes
static int g_x_rtalias;   // DM_VK_RT_ALIAS (live, default 1): aliased colour slots store through a scratch image copied back after the pass
static int g_x_rtaliasfmt;   // DM_VK_RT_ALIAS_FMT (live): force the scratch's VkFormat (diagnostic; copy-back skipped when it differs from the target)
static int g_x_rtmaxcol;   // DM_VK_RT_MAXCOL (live): colour slots at/above this ordinal store through a scratch image copied back after the pass (0 = off)
// mode 8 (default on Maleoon 0x19e5): the fog pass renders with the aliased slot dropped (five colour attachments, which the Maleoon tile store handles), then a
// second one-attachment pass re-runs the captured draws writing only that slot, so its true store lands (a layer copy would be wrong: the shader writes different data per layer).
static struct { int idxed; p_draw d; p_draw_idx di; } P_sp[16]; static int P_nsp, P_sp_capture, P_sp_owe, P_sp_slot;
// 3D-attachment pass (a 3D texture drawn into by slices, e.g. Brave Default II's 32x32x32 colour-grading LUT): Maleoon ignores gl_Layer layered rendering
// (every instance landed in slice 0, verified by dumping the slices). So after such a pass, re-run its captured draws once per slice through a one-layer
// 2D-array view of that slice (min_layer = L, nlayers = 1), with the draw's instance count cut to L + 1 so that the LAST instance written to the slice is
// instance L (the shader's layer value is InstanceIndex - BaseInstance). DM_VK_X_LAYER3D=0 (live, A/B): off
static struct { int idxed; p_draw d; p_draw_idx di; } g_lyr[8]; static int g_lyr_n, g_lyr_cap, g_lyr_need, g_x_layer3d = 1;
static int g_x_fsoutmask = 1;   // DM_VK_FS_OUT_MASK=0 (live, A/B): disable zeroing wmask/blend on attachment slots the fragment shader does not declare (upstream nvn_mtl.m:20218)
static int g_skip_coarse_zpre;   // DM_VK_SKIP_COARSE_ZPRE (live, default 1 only on older Maleoon drivers < 0x4916ea83): skip coarse biased depth-only pre-passes in colour passes
static int g_x_gbuf_defer = 1;   // DM_VK_GBUF_DEFER=0 (live, A/B): disable deferring full-active-mask opaque G-buffer draws past subset opaque draws
typedef struct {
    VkPipeline pipe;
    VkPipelineLayout lay;
    uint32_t nsets, ndofs, at[6], dof_base;
    VkDescriptorSet sets[5];
    uint32_t nbind;
    uint32_t bind_slot[16];
    VkBuffer vb[16];
    VkDeviceSize vo[16];
    VkViewport vp;
    VkRect2D sc;
    float bc[4];
    int sm[2], sw[2], sr[2];
    p_poly_offset po;
    float lw, db[2];
    int has_db;
    int indexed;
    VkBuffer ib;
    VkDeviceSize io;
    VkIndexType it;
    uint32_t count, inst, first, first_inst;
    int32_t voff;
} gd_entry_t;
static gd_entry_t g_gd[VK_GD_MAX];
static uint32_t g_gd_n;
static uint32_t *g_gd_dofs;
static uint32_t g_gd_dofs_n, g_gd_dofs_cap;
static vk_gd_pass_t g_gd_pass;
static vk_gd_hint_t g_gd_hints[VK_GD_HINT_CAP];
static uint64_t g_gd_hint_clk;
static gd_entry_t g_gd_cap;
static int g_gd_req_ind, g_gd_req_tf;
static void gbuf_defer_reset_pass(void) { g_gd_n = 0; g_gd_dofs_n = 0; memset(&g_gd_pass, 0, sizeof g_gd_pass); }
static int gbuf_defer_dofs_push(const uint32_t *src, uint32_t n, uint32_t *base_out) {
    if (!n) { *base_out = g_gd_dofs_n; return 1; }
    if (g_gd_dofs_n + n > g_gd_dofs_cap) {
        uint32_t ncap = g_gd_dofs_cap ? g_gd_dofs_cap * 2u : 4096u;
        while (ncap < g_gd_dofs_n + n) ncap *= 2u;
        uint32_t *p = (uint32_t *)realloc(g_gd_dofs, (size_t)ncap * sizeof(uint32_t));
        if (!p) return 0;
        g_gd_dofs = p; g_gd_dofs_cap = ncap;
    }
    memcpy(g_gd_dofs + g_gd_dofs_n, src, (size_t)n * sizeof(uint32_t));
    *base_out = g_gd_dofs_n; g_gd_dofs_n += n;
    return 1;
}
static int draw_may_write_mem(void) {
    for (int st = 0; st < 3; st++) {
        vkshader_t *sh = S.sh[st]; if (!sh) continue;
#if defined(DM_OHOS)
        if (sh->sb_rw_mask) return 1;
#endif
        for (int i = 0; i < sh->nbind; i++) {
            uint8_t d = sh->b[i].desc;
            if (d == RD_STORAGE || d == RD_STORAGE_TBUF) return 1;
#if !defined(DM_OHOS)
            if (d == RD_SSBO) return 1;
#endif
        }
    }
    return 0;
}
static void gbuf_defer_flush(VkCommandBuffer cb);
#if defined(DM_OHOS)
static int g_rt_sub_depth;       // DM_VK_RT_SUB_DEPTH (live, default 1 on Maleoon): continue TBDR render pass across [C, D] -> [C] -> [C, D] / MRT subsets
static int g_cs_hoist;           // DM_VK_CS_HOIST (live, default 1 on Maleoon): hoist RT-disjoint compute dispatches ahead of render pass open
static const uint8_t *g_hoisted_disp[16]; static int g_nhoisted_disp;
static const uint8_t *g_hoisted_bar[16];  static int g_nhoisted_bar;
#endif
static uint64_t g_x_depthvs; static unsigned g_x_depthfunc;   // DM_VK_X_DEPTHFUNC=VS十六进制:NVN比较函数；仅诊断，默认关闭
static int g_vbound = 1;   // DM_VK_VBOUND (see vbuf_bound)
// DM_VK_PROF_SLOW=1 (live): a submission whose replay took over 40 ms logs where it went: pipelines built on the replay thread, textures (vk_tex: images made and
// packaged uploads, the latter also apart), the copied pools' sync before it, shader modules, and the rest
int g_prof_on; uint64_t g_prof_ns[8]; static uint64_t g_prof_t0, g_prof_pkg0, g_prof_npkg0, g_prof_pipes0;
static int g_async_pipe = 1;   // DM_VK_ASYNC_PIPE (see async_pipe)
static int g_lin_back = 1;   // DM_VK_LIN_BACK (see lin_back)
static int g_samp_snap = 1;   // DM_NVN_SAMP_SNAP=0 (live): samplers as registered now, not as the bind saw them (gfx_vk_tex.c vk_samp_at)
static uint64_t g_x_logfs;   // DM_VK_LOG_FS=<fragment shader key> (live): one line per draw with it, with its samplers as the draw sees them
static int g_rd_touch = 1, g_x_rdkeep, g_x_nskipvs; static uint64_t g_x_skipvs[8];   // DM_VK_RD_TOUCH, DM_VK_X_RDKEEP, DM_VK_X_SKIPVS (see prepare_draw)
static char g_x_tracesize[40], g_x_traceframe[40], g_x_tracepsize[40]; static int g_x_traceframe_on, g_x_tp_ok = 1;
// DM_VK_WATCH=<pool offset, hex>[#n] (live): log the next n (20) uses of images at that offset of their pool (attachment, sampled, copy), with the pass and present
// numbers, to find what fills a texture a pass reads
static long long g_watch_off = -1; static int g_watch_n; extern uint64_t g_tex_frame;
// DM_VK_UBO_LOG=<shader key, hex>[#n] (live): log the next n (40) uniform buffers that shader reads (present, stage, register, address, a hash and the first 16 words)
static uint64_t g_ubolog_key; static int g_ubolog_n;
static void ubo_log(const vkshader_t *s, int st, int reg, uint64_t a, uint64_t n) {
    if (!g_ubolog_key || s->key != g_ubolog_key || g_ubolog_n <= 0) return;
    g_ubolog_n--; uint8_t buf[4096]; if (n > sizeof buf) n = sizeof buf; void vk_ubd_read(uint64_t a, uint64_t n, uint8_t *dst); vk_ubd_read(a, n, buf);
    uint64_t h = 1469598103934665603ull; for (uint64_t i = 0; i < n; i++) h = (h ^ buf[i]) * 1099511628211ull; float f[16] = {0}; memcpy(f, buf, n < 64 ? n : 64);
    char t[4096]; int k = 0; uint32_t nw = (uint32_t)(n < 512 ? n : 512) / 4; (void)f;   // every word up to 512 bytes, as floats
    for (uint32_t i = 0; i < nw && k < (int)sizeof t - 24; i++) { float v; memcpy(&v, buf + 4 * i, 4); k += snprintf(t + k, sizeof t - k, "%s%g", i ? (i % 4 ? " " : " | ") : "", v); }
    if (st == 0 && reg == 0 && S.vbuf[0].address) {   // the vertex stream 0 the draw reads, hashed the same way (CPU view at replay)
        uint64_t vn = S.vbuf[0].size > sizeof buf ? sizeof buf : S.vbuf[0].size, vh = 1469598103934665603ull; memcpy(buf, (const void *)(uintptr_t)S.vbuf[0].address, vn);
        for (uint64_t i = 0; i < vn; i++) vh = (vh ^ buf[i]) * 1099511628211ull;
        float v[6] = {0}; memcpy(v, buf, vn < 24 ? vn : 24);
        if (S.rt_has_dep) VKLOG("ubo: present %llu pass %d depth target pool %#llx+%#llx serial %llu; depth test %d func %d", (unsigned long long)g_tex_frame, g_sub_pass - 1,
                                (unsigned long long)(uintptr_t)S.rt_dep.pool, (unsigned long long)S.rt_dep.off, (unsigned long long)S.rt_dep.serial, S.ds.dt, S.ds.df);
        VKLOG("ubo: present %llu vertex stream 0 %#llx +%llu hash %016llx: %g %g %g %g %g %g", (unsigned long long)g_tex_frame, (unsigned long long)S.vbuf[0].address, (unsigned long long)S.vbuf[0].size,
              (unsigned long long)vh, v[0], v[1], v[2], v[3], v[4], v[5]);
        void vk_ubd_read(uint64_t a, uint64_t n, uint8_t *dst); vk_ubd_read(a, n, buf); }
    VKLOG("ubo: present %llu pass %d stage %d c%d %#llx +%llu hash %016llx: %s", (unsigned long long)g_tex_frame, g_sub_pass - 1, st, reg, (unsigned long long)a, (unsigned long long)n, (unsigned long long)h, t);
    { uint32_t nw2 = (uint32_t)(n / 4);
      for (uint32_t i0 = 0; i0 < nw2; i0 += 48) {
          char t2[900]; int k2 = 0;
          for (uint32_t i = i0; i < nw2 && i < i0 + 48; i++) { float v; memcpy(&v, buf + 4 * i, 4); k2 += snprintf(t2 + k2, sizeof t2 - k2, "%s%g", i == i0 ? "" : " ", v); }
          VKLOG("ubofull: present %llu stage %d c%d f%u: %s", (unsigned long long)g_tex_frame, st, reg, i0, t2);
      } }
}
// DM_VK_TEXDUMP=<pool hex>+<offset hex> (read when a pass dump starts; the trace prints both): during the dump, the first sampled image there is blitted (level 0, up to 6 layers)
// into RGBA16F images and dumped with the passes, so a compressed texture (BC6H cube maps...) can be looked at decoded by the GPU
static int g_pd_state;
static long long g_td_off = -1; static unsigned long long g_td_pool; static vkimg_t *g_td_im; static int g_td_done;
void vk_texdump_note(vkimg_t *im) {
    if (g_pd_state != 1 || !im || g_td_done || g_td_im) return;
    // 同时给地址和尺寸时必须全部匹配，避免抓到同一内存上的另一张图。
    const char *sz = getenv("DM_VK_TEXDUMP_SIZE"), *fmt = getenv("DM_VK_TEXDUMP_FMT"), *layers = getenv("DM_VK_TEXDUMP_LAYERS");
    if (g_td_off < 0 && !(sz && *sz)) return;
    if (g_td_off >= 0 && (im->off != g_td_off || im->pool != g_td_pool)) return;
    if (sz && *sz) { unsigned w = 0, h = 0; char extra;
        if (sscanf(sz, "%ux%u%c", &w, &h, &extra) != 2 || im->w != w || im->h != h) return; }
    if (fmt && *fmt && (unsigned)im->fmt != strtoul(fmt, NULL, 0)) return;
    if (layers && *layers && im->layers != strtoul(layers, NULL, 0)) return;
    g_td_im = im;
}
void vk_watch(const vkimg_t *im, const char *what) {
    if (g_watch_off < 0 || !im || im->off != g_watch_off || g_watch_n <= 0) return;
    g_watch_n--; VKLOG("watch: present %llu pass %d (%ux%u): %s %ux%u fmt %d pool %#llx+%#llx (image %p, nvn flags %#x, %d overlapping)", (unsigned long long)g_tex_frame, g_sub_pass - 1, S.pass_w, S.pass_h, what, im->w, im->h, im->fmt,
                       (unsigned long long)im->pool, (unsigned long long)im->off, (const void *)im, im->flags, im->novl);
}
static void x_read(void) {
    g_sub_pass = 0;
#if defined(DM_OHOS)
    // Release builds unset DM_CTL, so live env-var toggling is off: cache the 50+ getenv() calls
    // after the first submission (hiperf measured ~108M cycles / 6s spent in getenv on NVN queue replay).
    static int x_cached = 0;
    if (x_cached) return;
    const char *ctl_env = getenv("DM_CTL");
    if (!ctl_env || !*ctl_env) x_cached = 1;
#endif
#if defined(DM_OHOS)
    // Maleoon: cut the submission into smaller command buffers so the GPU starts on early parts while the replay
    // records the rest. FFT battle A/B on Mate 60: 128 -> 56.5 ms, 0 (no cuts) -> 75 ms, 64 -> 52 ms, 32 -> 51 ms.
    // Maleoon 935 (Mate 80): 32 made the title background and UI elements flicker (black/logo alternating); 128 is clean there.
    // Maleoon 910 (Mate 60) stays on 32 (the A/B above). DM_VK_CB_DRAWS still overrides either way.
    const char *c = getenv("DM_VK_CB_DRAWS"); g_x_cbdraws = c ? atoi(c) : (V.props.deviceID == 0x10001000u ? 32 : 128);
#else
    const char *c = getenv("DM_VK_CB_DRAWS"); g_x_cbdraws = c ? atoi(c) : 128;
#endif
    const char *fy = getenv("DM_VK_FLIPY"); g_flipy = !(fy && !atoi(fy));   // on unless DM_VK_FLIPY=0
    { const char *ta = getenv("DM_VK_TRACE_AT");
      if (ta && *ta && g_tex_frame >= strtoull(ta, NULL, 10)) {
          setenv("DM_VK_TRACE_PASS", "-2", 1); setenv("DM_VK_TRACE_FRAME", "1920x1080", 1); setenv("DM_VK_TRACE_AT", "", 1);
      } }
    if (g_x_listpasses) { g_x_listpasses = 0; setenv("DM_VK_TRACE_PASS", "-1", 1); }
    const char *tp = getenv("DM_VK_TRACE_PASS"); g_x_tracepass = tp ? atoi(tp) : -1;
    { const char *f = getenv("DM_VK_TRACE_FROM"); g_trace_from = f && *f ? strtoull(f, NULL, 10) : 0; const char *t = getenv("DM_VK_TRACE_TO"); g_trace_to = t && *t ? strtoull(t, NULL, 10) : ~0ull; const char *tb = getenv("DM_VK_TRACE_BRIEF"); g_trace_brief = tb && atoi(tb); }
    { const char *w = getenv("DM_VK_WATCH"); static char last[40]; if (!w || !*w || !strcmp(w, "0")) g_watch_off = -1;
      else if (strcmp(w, last)) { g_watch_off = strtoll(w, NULL, 16); const char *h = strchr(w, '#'); g_watch_n = h ? atoi(h + 1) : 20; }
      snprintf(last, sizeof last, "%s", w ? w : ""); }
    { const char *w = getenv("DM_VK_UBO_LOG"); static char last[40]; if (!w || !*w || !strcmp(w, "0")) g_ubolog_key = 0;
      else if (strcmp(w, last)) { g_ubolog_key = strtoull(w, NULL, 16); const char *h = strchr(w, '#'); g_ubolog_n = h ? atoi(h + 1) : 40; }
      snprintf(last, sizeof last, "%s", w ? w : ""); }
    if (g_x_traceframe_on) { g_x_traceframe_on = 0; setenv("DM_VK_TRACE_FRAME", "", 1); }   // one submission traced
    { const char *tf = getenv("DM_VK_TRACE_FRAME"); snprintf(g_x_traceframe, sizeof g_x_traceframe, "%s", tf && strcmp(tf, "0") ? tf : ""); }
    { const char *tz = getenv("DM_VK_TRACE_SIZE"); snprintf(g_x_tracesize, sizeof g_x_tracesize, "%s", tz ? tz : ""); } { const char *tpz = getenv("DM_VK_TRACE_PSIZE"); snprintf(g_x_tracepsize, sizeof g_x_tracepsize, "%s", tpz ? tpz : ""); } const char *e; g_x_nobar = (e = getenv("DM_VK_X_NOBAR")) && atoi(e); g_x_depth = (e = getenv("DM_VK_X_DEPTH")) && atoi(e); g_x_color = (e = getenv("DM_VK_X_COLOR")) && atoi(e); g_x_nobarclean = (e = getenv("DM_VK_X_NOBARCLEAN")) && atoi(e);
    g_x_nosetc = (e = getenv("DM_VK_X_NOSETC")) && atoi(e); g_x_nodrvc = (e = getenv("DM_VK_X_NODRVC")) && atoi(e); g_x_landcut = (e = getenv("DM_VK_X_LANDCUT")) && atoi(e);
    g_x_batchw = !((e = getenv("DM_VK_X_BATCHW")) && !atoi(e));
    g_x_nokeep = (e = getenv("DM_VK_X_NOKEEP")) && atoi(e); g_x_nocd = (e = getenv("DM_VK_X_NOCD")) && atoi(e); g_x_nobc = (e = getenv("DM_VK_X_NOBC")) && atoi(e); g_x_noshc = (e = getenv("DM_VK_X_NOSHC")) && atoi(e); g_x_cutany = (e = getenv("DM_VK_X_CUTANY")) && atoi(e); g_x_nogs = (e = getenv("DM_VK_X_NOGS")) && atoi(e); g_spv_alt = (e = getenv("DM_VK_SPV_ALT")) && atoi(e); g_x_noclipmap = (e = getenv("DM_VK_X_NOCLIPMAP")) && atoi(e); g_rd_touch = !((e = getenv("DM_VK_RD_TOUCH")) && !atoi(e));
    g_lrz_touch = (e = getenv("DM_VK_LRZ_TOUCH")) ? !!atoi(e) : (V.props.vendorID == 0x5143u); g_fdz = (e = getenv("DM_VK_FDZ")) ? (atoi(e) == 2 ? 2 : !!atoi(e)) : V.props.vendorID == 0x5143u; g_xfb_on = !((e = getenv("DM_VK_XFB")) && !atoi(e));
    g_psplit = (e = getenv("DM_VK_PASS_SPLIT")) ? atoi(e) : 0;
#if defined(DM_OHOS)
    g_setsplit = (e = getenv("DM_VK_SETSPLIT")) ? atoi(e) : (V.props.vendorID == 0x19e5u ? 1 : 0);
#else
    g_setsplit = (e = getenv("DM_VK_SETSPLIT")) && atoi(e);
#endif
    g_psplit_depth = (e = getenv("DM_VK_PASS_SPLIT_DEPTH")) && atoi(e);
    g_x_rdkeep = (e = getenv("DM_VK_X_RDKEEP")) && atoi(e); g_vbound = !((e = getenv("DM_VK_VBOUND")) && !atoi(e)); g_x_logfs = (e = getenv("DM_VK_LOG_FS")) ? strtoull(e, NULL, 16) : 0; g_samp_snap = !((e = getenv("DM_NVN_SAMP_SNAP")) && !atoi(e)); g_lin_back = !((e = getenv("DM_VK_LIN_BACK")) && !atoi(e)); g_async_pipe = !((e = getenv("DM_VK_ASYNC_PIPE")) && !atoi(e)); g_prof_on = (e = getenv("DM_VK_PROF_SLOW")) && atoi(e); { extern volatile int g_vk_samp_log; if ((e = getenv("DM_VK_SAMP_LOG")) && atoi(e) > 0) { g_vk_samp_log = atoi(e); setenv("DM_VK_SAMP_LOG", "0", 1); } } g_x_nosetmemo = (e = getenv("DM_VK_X_NOSETMEMO")) && atoi(e); g_x_setverify = (e = getenv("DM_VK_X_SETVERIFY")) && atoi(e); g_memo_prof = (e = getenv("DM_VK_MEMO_PROF")) && atoi(e);
    g_x_rtdup = (e = getenv("DM_VK_RT_DUP")) ? atoi(e) : (V.props.vendorID == 0x19e5u ? 8 : 0);
    g_x_rtalias = (e = getenv("DM_VK_RT_ALIAS")) ? atoi(e) : 1;
    g_x_rtaliasfmt = (e = getenv("DM_VK_RT_ALIAS_FMT")) ? atoi(e) : 0;
    g_x_rtmaxcol = (e = getenv("DM_VK_RT_MAXCOL")) ? atoi(e) : 0;
    g_x_layer3d = !((e = getenv("DM_VK_X_LAYER3D")) && !atoi(e));
    g_x_fsoutmask = !((e = getenv("DM_VK_FS_OUT_MASK")) && !atoi(e));
    // Driver 0x4916ea83+ no longer shows the black cliff patches from e2cbb1ed5, and skipping BotW's
    // coarse terrain z-prepass (362679b14007e5cc) lets occluded emissive draws leak into target 5.
    g_skip_coarse_zpre = (e = getenv("DM_VK_SKIP_COARSE_ZPRE")) ? atoi(e) : (V.props.vendorID == 0x19e5u && V.props.driverVersion < 0x4916ea83u ? 1 : 0);
    g_x_gbuf_defer = !((e = getenv("DM_VK_GBUF_DEFER")) && !atoi(e));
#if defined(DM_OHOS)
    g_rt_sub_depth = (e = getenv("DM_VK_RT_SUB_DEPTH")) ? atoi(e) : (V.props.vendorID == 0x19e5u ? 1 : 0);
    g_cs_hoist = (e = getenv("DM_VK_CS_HOIST")) ? atoi(e) : (V.props.vendorID == 0x19e5u ? 1 : 0);
#endif
    g_x_depthvs = 0; g_x_depthfunc = 0;
    if ((e = getenv("DM_VK_X_DEPTHFUNC"))) { unsigned long long vs; unsigned func;
        if (sscanf(e, "%llx:%u", &vs, &func) == 2 && func >= 1 && func <= 8) { g_x_depthvs = vs; g_x_depthfunc = func; } }
    g_x_nskipvs = 0; for (const char *q = getenv("DM_VK_X_SKIPVS"); q && *q && g_x_nskipvs < 8;) { char *n; uint64_t v = strtoull(q, &n, 16); if (n == q) break; if (v) g_x_skipvs[g_x_nskipvs++] = v; q = *n ? n + 1 : n; } }
// ---------------- conditional rendering (profile render_cond) ----------------
// As nvn_mtl.m (OP_RENDER_COND): SetRenderEnableConditional draws while the 64-bit counters of the reports at addr and addr + 16 are equal / differ, until SetRenderEnable(true).
// Evaluated on the CPU at replay from the records in memory: a report replayed earlier in this submission is not written yet (that happens when the GPU completes), so a timestamp
// one counts with its known counter 0 (vk_sub_complete writes 0 there under the key) and any other one is unknown, which keeps drawing. Inside a block evaluated false, draws and
// clears are dropped. Mario vs. Donkey Kong (gsys, as Tears of the Kingdom and Animal Crossing) clears its HDR scene target under such a condition after lighting it: drawn
// anyway, its levels were black under the HUD
static int g_rc_skip;   // a render-enable block evaluated false is active
#define RC_PEND 256
static struct { uint64_t addr; int kind; } g_rc_pend[RC_PEND]; static int g_rc_npend;   // reports replayed in this submission: kind 1 = timestamp (counter 0), 2 = another counter (unknown)
static uint64_t g_rc_occ[4096];   // addresses ever written by a non-timestamp report (open addressing): conditions on them keep drawing
static void rc_occ_add(uint64_t a) { for (uint32_t i = (uint32_t)(a >> 4) & 4095, k = 0; k < 4096; k++, i = (i + 1) & 4095) { if (g_rc_occ[i] == a) return; if (!g_rc_occ[i]) { g_rc_occ[i] = a; return; } } }
static int rc_occ_has(uint64_t a) { for (uint32_t i = (uint32_t)(a >> 4) & 4095, k = 0; k < 4096; k++, i = (i + 1) & 4095) { if (g_rc_occ[i] == a) return 1; if (!g_rc_occ[i]) return 0; } return 0; }
static void rc_note(uint64_t a, int kind) {
    if (kind == 2) rc_occ_add(a);
    for (int i = 0; i < g_rc_npend; i++) if (g_rc_pend[i].addr == a) { g_rc_pend[i].kind = kind; return; }
    if (g_rc_npend < RC_PEND) { g_rc_pend[g_rc_npend].addr = a; g_rc_pend[g_rc_npend++].kind = kind; }
}
static int rc_value(uint64_t a, uint64_t *v) {   // 0 = unknown at replay time
    if (rc_occ_has(a)) return 0;
    for (int i = g_rc_npend - 1; i >= 0; i--) if (g_rc_pend[i].addr == a) { if (g_rc_pend[i].kind != 1) return 0; *v = 0; return 1; }
    *v = *(const volatile uint64_t *)(uintptr_t)a; return 1;
}
static void render_cond(const p_render_cond *rc) {
    if (rc->mode >= 2) { g_rc_skip = rc->mode == 3; return; }
    uint64_t x = 0, y = 0; int known = rc_value(rc->addr, &x) & rc_value(rc->addr + 16, &y);
    g_rc_skip = known && (rc->mode ? x == y : x != y);
}

#if defined(DM_OHOS)
static vkimg_t *g_last_cs_img, *g_last_rt_img;
static uint64_t g_last_rt_draws;
static struct { VkImage img; VkDeviceMemory mem; VkImageView view; VkFormat fmt; uint32_t w, h, layers, levels; VkImageViewType vtype; } P_fb_cache[16];
static int P_nfb_cache;
static struct { vkimg_t *im; VkImage img; VkImageView view; } P_fb[8];
static int P_nfb;
#endif
#if defined(DM_OHOS)
int vk_pass_is_open(void) { return S.pass_open != 0; }
#endif
void vk_exec_reset(void) {   // a new submission: NVN state does not carry over between command buffers, the replay starts from the defaults
    static int inited; if (!inited) { inited = 1; state_reset(); crash_add_note_hook(build_dump); prewarm_start(); compute_warm_start(); }
#if defined(DM_OHOS)
    g_last_cs_img = NULL;
    P_nfb = 0;
    S.rt_depth_hidden = 0;
    S.rt_col_hidden = 0;
    g_nhoisted_disp = 0;
    g_nhoisted_bar = 0;
    vk_seen_poll();
    vk_pframe_set_check();
#endif
    g_rc_npend = 0; g_rc_skip = 0; gbuf_defer_reset_pass();
    S.pass_open = 0; S.bound_pipe = VK_NULL_HANDLE; S.dup_prefer = 0; S.dup_omit = 0; g_cb_draws = 0; g_ord_parts = 0; g_psplit_now = 0; P_sp_capture = 0; P_sp_owe = 0; P_nsp = 0; g_lyr_cap = 0; g_lyr_n = 0; g_lyr_need = 0; g_set_epoch++; vk_bar_clean = 0; x_read();
    if (g_memo_prof) { static unsigned submissions; if (++submissions % 300 == 0) memo_prof_report(); }
    if (g_prof_on) { extern uint64_t g_pkg_ns, g_pkg_n; memset(g_prof_ns, 0, sizeof g_prof_ns); g_prof_t0 = tick(); g_prof_pkg0 = g_pkg_ns; g_prof_npkg0 = g_pkg_n; g_prof_pipes0 = g_vkst.pipes_built; }
    { extern volatile int g_vk_samp_log; if (g_vk_samp_log > 0) VKLOG("submission begins (present %llu, thread %d)", (unsigned long long)g_tex_frame, (int)gettid()); }
    { extern void vk_tex_watch_pkg(void); vk_tex_watch_pkg(); }   // recently uploaded packaged textures written again after the upload (gfx_vk_tex.c)
}

// ---------------- render passes ----------------
// A pass is begun lazily: begin_pass() only sets it up (pass_open 2), and the first command that must run inside it begins it (pass_commit, pass_open 1).
// Until then a clear of a whole attachment becomes that attachment's load op, so a tiler clears in tile memory instead of loading the
// attachment from memory and clearing it with a draw; a pass that is set up and never used is dropped.
static VkRenderingAttachmentInfo P_ca[8], P_da, P_sa; static VkRenderingInfo P_ri; static int P_cleared;
// Render passes. Adreno's driver spent about 40 µs in each vkCmdBeginRendering (a quarter of the replay thread in Xenoblade Chronicles 3's battles, 128 passes a
// frame); a VkRenderPass is made once per set of formats and load operations, and an imageless framebuffer once per set of attachment descriptions, and passes
// then begin with vkCmdBeginRenderPass (the battle's replay went from about 20 to 17.5 ms a frame). Pipelines are made against a compatible render pass (the same
// formats, every load operation LOAD). DM_VK_RP=0 (start-up): dynamic rendering
typedef struct { uint32_t ncol, cfmt[8], cload[8], dfmt, dload, sload, dstore, samples; } rpkey;
typedef struct { VkRenderPass rp; uint32_t w, h, layers, n; struct { uint32_t usage, flags, w, h, layers, fmt, fmt2; } a[9]; } fbkey;   // fmt2: a format-listed image's second format (an imageless framebuffer names the image's whole list)
static nvn_hmap g_rps = {.klen = sizeof(rpkey)}, g_fbs = {.klen = sizeof(fbkey)}; static pthread_mutex_t g_rp_mu = PTHREAD_MUTEX_INITIALIZER;
// Without dynamic rendering (a Vulkan 1.1 / 1.2 device, V.has_dynrender) passes must be render pass objects, whatever DM_VK_RP says (vk_init refuses a device with neither)
static int rp_on(void) { static int on = -1; if (on < 0) { const char *e = getenv("DM_VK_RP"); on = V.has_imageless && (!V.has_dynrender || !(e && !atoi(e))); VKLOG("passes: %s", on ? "render pass objects with imageless framebuffers" : "dynamic rendering"); } return on; }
static int fmt_has_depth(uint32_t f) { return f && f != VK_FORMAT_S8_UINT; }
static int fmt_has_stencil(uint32_t f) { return f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT || f == VK_FORMAT_S8_UINT || f == VK_FORMAT_D16_UNORM_S8_UINT; }
static VkRenderPass rp_get(const rpkey *k) {
    pthread_mutex_lock(&g_rp_mu); VkRenderPass rp = nvn_hm_get(&g_rps, k);
    if (!rp) {
        VkAttachmentDescription2 ad[9]; VkAttachmentReference2 cr[8], dr; uint32_t na = 0;
        for (uint32_t i = 0; i < k->ncol; i++) {
            if (!k->cfmt[i]) { cr[i] = (VkAttachmentReference2){VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, NULL, VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_ASPECT_COLOR_BIT}; continue; }
            ad[na] = (VkAttachmentDescription2){VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2, NULL, 0, (VkFormat)k->cfmt[i], (VkSampleCountFlagBits)k->samples, (VkAttachmentLoadOp)k->cload[i], VK_ATTACHMENT_STORE_OP_STORE,
                VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL};
            cr[i] = (VkAttachmentReference2){VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, NULL, na++, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_ASPECT_COLOR_BIT};
        }
        if (k->dfmt) {
            int hd = fmt_has_depth(k->dfmt), hs = fmt_has_stencil(k->dfmt);
            ad[na] = (VkAttachmentDescription2){VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2, NULL, 0, (VkFormat)k->dfmt, (VkSampleCountFlagBits)k->samples,
                hd ? (VkAttachmentLoadOp)k->dload : VK_ATTACHMENT_LOAD_OP_DONT_CARE, hd ? (VkAttachmentStoreOp)k->dstore : VK_ATTACHMENT_STORE_OP_DONT_CARE,
                hs ? (VkAttachmentLoadOp)k->sload : VK_ATTACHMENT_LOAD_OP_DONT_CARE, hs ? (VkAttachmentStoreOp)k->dstore : VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL};
            dr = (VkAttachmentReference2){VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, NULL, na++, VK_IMAGE_LAYOUT_GENERAL, (hd ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (hs ? VK_IMAGE_ASPECT_STENCIL_BIT : 0)};
        }
        VkSubpassDescription2 sd = {VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2, NULL, 0, VK_PIPELINE_BIND_POINT_GRAPHICS, 0, 0, NULL, k->ncol, k->ncol ? cr : NULL, NULL, k->dfmt ? &dr : NULL, 0, NULL};
        VkRenderPassCreateInfo2 ci = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2, NULL, 0, na, na ? ad : NULL, 1, &sd, 0, NULL, 0, NULL};
        if (vkCreateRenderPass2(V.dev, &ci, NULL, &rp)) { VKRED_ONCE(70, "vkCreateRenderPass2 failed"); rp = VK_NULL_HANDLE; } else nvn_hm_put(&g_rps, k, rp);
    }
    pthread_mutex_unlock(&g_rp_mu); return rp;
}
static VkRenderPass rp_compat(uint32_t ncol, const uint32_t *cfmt, uint32_t dfmt, uint32_t samples) {   // for pipelines: every load operation LOAD
    rpkey k; memset(&k, 0, sizeof k); k.ncol = ncol; for (uint32_t i = 0; i < ncol && i < 8; i++) { k.cfmt[i] = cfmt[i]; k.cload[i] = VK_ATTACHMENT_LOAD_OP_LOAD; }
    k.dfmt = dfmt; k.dload = k.sload = VK_ATTACHMENT_LOAD_OP_LOAD; k.dstore = VK_ATTACHMENT_STORE_OP_STORE; k.samples = samples ? samples : 1; return rp_get(&k);
}
static VkFramebuffer fb_get(const fbkey *k) {
    pthread_mutex_lock(&g_rp_mu); VkFramebuffer fb = nvn_hm_get(&g_fbs, k);
    if (!fb) {
        VkFramebufferAttachmentImageInfo ai[9]; VkFormat vf[9][2];
        for (uint32_t i = 0; i < k->n; i++) { vf[i][0] = (VkFormat)k->a[i].fmt; vf[i][1] = (VkFormat)k->a[i].fmt2;
            ai[i] = (VkFramebufferAttachmentImageInfo){VK_STRUCTURE_TYPE_FRAMEBUFFER_ATTACHMENT_IMAGE_INFO, NULL, k->a[i].flags, k->a[i].usage, k->a[i].w, k->a[i].h, k->a[i].layers, k->a[i].fmt2 ? 2u : 1u, vf[i]}; }
        VkFramebufferAttachmentsCreateInfo aci = {VK_STRUCTURE_TYPE_FRAMEBUFFER_ATTACHMENTS_CREATE_INFO, NULL, k->n, ai};
        VkFramebufferCreateInfo ci = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, k->n ? &aci : NULL, k->n ? VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT : 0, k->rp, k->n, NULL, k->w, k->h, k->layers};
        if (vkCreateFramebuffer(V.dev, &ci, NULL, &fb)) { VKRED_ONCE(71, "vkCreateFramebuffer failed"); fb = VK_NULL_HANDLE; } else nvn_hm_put(&g_fbs, k, fb);
    }
    pthread_mutex_unlock(&g_rp_mu); return fb;
}
// the attachments begin_pass found, for the render pass begin: each colour slot's (and the depth's) image, view, view format and layers, size at the view's level
static struct { vkimg_t *im; vkimg_t *oim; VkImageView v; uint32_t fmt, layers, w, h; } P_att[9];
static int P_dup_owner[8];   // diagnostic mode 2: exact-view duplicates retain their colour slot as UNUSED
// Aliased colour attachments: the same image bound twice in one pass through different layer views (BOTW's fog history array as MRT2 layer0 + MRT3 layer1).
// Maleoon's tile store corrupts the pass's OTHER targets in that configuration (whole 16x8 zero tiles in the scene's fog target). The later slot renders into a
// scratch image of the same format instead and its store is copied back onto its layer after the pass, so every write still lands. DM_VK_RT_ALIAS=0 leaves the alias as is.
static struct { VkImage img; VkDeviceMemory mem; VkImageView view; uint32_t slot, fmt, w, h, layers; vkimg_t im; } P_scr[64]; static int P_nscr;
static struct { vkimg_t *dst; VkImage src; uint32_t ly, nly, w, h, fmt; } P_alias[8]; static int P_nalias;
static struct { vkimg_t *im; uint32_t src_ly, dst_ly, w, h; } P_dupcopy[8]; static int P_ndupcopy;   // mode 6: dropped dup slot's layer restored from its owner's layer after the pass
static VkImageView alias_scratch(int slot, VkCommandBuffer cb, VkFormat fmt, uint32_t w, uint32_t h, uint32_t layers, vkimg_t **im_out, VkImage *img_out) {
    for (int i = 0; i < P_nscr; i++) if (P_scr[i].slot == (uint32_t)slot && P_scr[i].fmt == (uint32_t)fmt && P_scr[i].w == w && P_scr[i].h == h && P_scr[i].layers == layers) {
        *im_out = &P_scr[i].im; *img_out = P_scr[i].img; return P_scr[i].view; }
    if (P_nscr == 64) { static int said; if (!said++) VKLOG("RT_ALIAS: scratch pool exhausted; alias left as is"); return VK_NULL_HANDLE; }
    typeof(P_scr[0]) *s = &P_scr[P_nscr];
    VkImageUsageFlags u = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkImageCreateInfo ic = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, fmt, {w, h, 1}, 1, layers, VK_SAMPLE_COUNT_1_BIT,
        VK_IMAGE_TILING_OPTIMAL, u, VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
    if (vkCreateImage(V.dev, &ic, NULL, &s->img)) return VK_NULL_HANDLE;
    VkMemoryRequirements rq; vkGetImageMemoryRequirements(V.dev, s->img, &rq);
    VkMemoryAllocateInfo ma = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, rq.size, vk_mem_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0)};
    if (vkAllocateMemory(V.dev, &ma, NULL, &s->mem) || vkBindImageMemory(V.dev, s->img, s->mem, 0)) { vkDestroyImage(V.dev, s->img, NULL); s->img = VK_NULL_HANDLE; return VK_NULL_HANDLE; }
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, s->img, VK_IMAGE_VIEW_TYPE_2D, fmt,
        {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers}};
    if (vkCreateImageView(V.dev, &vi, NULL, &s->view)) { vkDestroyImage(V.dev, s->img, NULL); vkFreeMemory(V.dev, s->mem, NULL); s->img = VK_NULL_HANDLE; return VK_NULL_HANDLE; }
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, s->img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers}};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    s->slot = (uint32_t)slot; s->fmt = (uint32_t)fmt; s->w = w; s->h = h; s->layers = layers;
    s->im.usage = u; s->im.img = s->img; s->im.mem = s->mem; s->im.fmt = fmt;
    s->im.vtype = VK_IMAGE_VIEW_TYPE_2D; s->im.aspect = VK_IMAGE_ASPECT_COLOR_BIT; s->im.w = w; s->im.h = h; s->im.d = 1; s->im.layers = layers; s->im.levels = 1; s->im.samples = 1; s->im.layout = VK_IMAGE_LAYOUT_GENERAL;
    P_nscr++; *im_out = &s->im; *img_out = s->img; return s->view;
}

// Before a pass that goes on with a depth buffer (loads it), one texel of its depth is copied out: a transfer read makes Adreno's driver drop the buffer's
// low-resolution depth (LRZ), which it otherwise kept from earlier passes even within one command buffer. NEO's menu → field wipe drew whole 32x32 squares of
// its old frame brown for two frames (the overlay's tiles rejected); with the read, never. Copying the colour target out instead, or a barrier alone, did not help.
// Depth-only buffers too: 13 Sentinels: Aegis Rim draws its frame (206 sprites, depth test off) and then copies it to the window in one quad, both passes on one
// D32; the quad's second triangle came out as a checkerboard of stale bins in every frame (either diagonal; a command-buffer cut or this read cleared it, the
// depth attachment not loaded did not). write: the texel is also written back (unchanged), a transfer write. DM_VK_LRZ_TOUCH=0 (a DM_CTL "env" line) leaves both touches out
static void lrz_touch(vkimg_t *im, int write) {
    static VkBuffer b; static VkDeviceMemory m;
    if (!im || !(im->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) || im->samples > 1) return;   // (multisampled images cannot be copied to a buffer)
    if (!b) { VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 256, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_SHARING_MODE_EXCLUSIVE};
        VKCHK(vkCreateBuffer(V.dev, &bi, NULL, &b)); VkMemoryRequirements rq; vkGetBufferMemoryRequirements(V.dev, b, &rq);
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, rq.size, vk_mem_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0)};
        VKCHK(vkAllocateMemory(V.dev, &ai, NULL, &m)); VKCHK(vkBindBufferMemory(V.dev, b, m, 0)); }
    VkCommandBuffer cb = vk_cmd();
    VkBufferImageCopy c = {0, 0, 0, {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1}, {0, 0, 0}, {1, 1, 1}};
    vkCmdCopyImageToBuffer(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, b, 1, &c); vk_img_barrier_all(cb);   // (begin_pass's barrier already ordered it after the writes)
    if (write) { vkCmdCopyBufferToImage(cb, b, im->img, VK_IMAGE_LAYOUT_GENERAL, 1, &c); vk_img_barrier_all(cb); }
}
// The depth image of the last pass that had one. When a pass draws with another, that one gets the texel written back: Adreno otherwise applied its LRZ in later
// passes on other depth buffers and rejected whole triangles there. Xenoblade Chronicles 3's cloud layer (one 720-index dome drawn into a 200x112 target, its D32
// depth downsampled from the scene's 776x440 D24S8 by a shader writing gl_FragDepth) lost whole triangles while the camera turned and kept losing them with the
// camera still at some angles: a primitive-ID dump showed whole triangles missing, triangles reaching past the screen edge kept, the same with the dome's depth
// forced to a constant; the dome drawn with gl_FragDepth written (no LRZ for it) lost none in 47 frames. Reading the dome's depth buffer before its pass (the
// read above), or writing it back, did not help; writing back every depth buffer before every pass that loads one did (0 broken frames of 53 against 17 of 46,
// GPU +1 ms), as did writing back only the one a pass switches away from (0 genuine drops in about 140 frames, GPU +0.6-0.8 ms of 13-18)
static vkimg_t *g_lrz_prev;
void vk_lrz_forget(vkimg_t *im) {
    if (g_lrz_prev == im) g_lrz_prev = NULL;
#if defined(DM_OHOS)
    if (g_last_cs_img == im) g_last_cs_img = NULL;
    if (g_last_rt_img == im) { g_last_rt_img = NULL; g_last_rt_draws = 0; }
    for (int i = 0; i < P_nfb; i++) if (P_fb[i].im == im) P_fb[i].im = NULL;
#endif
}   // an image dropped (gfx_vk_tex.c img_drop)
// 0: no pass could be begun (no render pass or framebuffer, and no dynamic rendering to fall back on): the caller records nothing that needs one
// RGB9E5Float stores R, G, B with one shared 5-bit exponent and no alpha channel: map partial masks to whole write or none (upstream 9404c516c).
static inline uint32_t vk_col_write_mask(uint32_t fmt, uint32_t m) {
    if (fmt == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32) return (m & 0x7u) ? 0xfu : 0u;
    return m & 0xfu;
}
static inline int col_clear_bits_eq(const VkClearColorValue *a, const uint32_t b[4]) {
    return !memcmp(a->uint32, b, 16);
}
static inline void img_col_dirty(vkimg_t *im) { if (im) im->col_clean_valid = 0; }
// Upstream 1c623e9c0: skip marking stencil dirty when neither face can actually change stored stencil bits.
static inline int stencil_face_may_write(unsigned func, unsigned sfail, unsigned zfail, unsigned zpass, unsigned wmask, unsigned rmask, int dt) {
    if (!wmask) return 0;
    if (func == 1) return sfail != 1;   // NEVER: only sfail runs (1 == KEEP)
    if (func == 8 && !dt) return zpass != 1;   // ALWAYS without depth test: only zpass runs
    if (func == 3) {   // EQUAL: pass writes match ref under rmask; fail is sfail
        int fail_w = sfail != 1;
        int zfail_w = zfail != 1;
        int pass_w = zpass != 1 && !(zpass == 3 && (wmask & ~rmask) == 0);   // REPLACE (3) with wmask subset of rmask is a no-op on EQUAL
        return fail_w || zfail_w || pass_w;
    }
    return sfail != 1 || zfail != 1 || zpass != 1;
}
static inline int stencil_draw_may_write(int dt) {
    return stencil_face_may_write(S.ds.sf_f, S.ds.fail_f, S.ds.zfail_f, S.ds.zpass_f, (unsigned)S.swmask[0], (unsigned)S.smask[0], dt) ||
           stencil_face_may_write(S.ds.sf_b, S.ds.fail_b, S.ds.zfail_b, S.ds.zpass_b, (unsigned)S.swmask[1], (unsigned)S.smask[1], dt);
}
static int pass_commit(void) {
    if (S.pass_open != 2) return S.pass_open == 1;
    vkimg_t *dim = S.daspect ? P_att[8].im : NULL;
    if (g_lrz_touch && dim && g_lrz_prev && g_lrz_prev != dim) lrz_touch(g_lrz_prev, 1);
    if (dim) g_lrz_prev = dim;
    if (g_lrz_touch && dim && P_da.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) lrz_touch(dim, 0);
    if (dim) {
        if (dim->levels == 1 && dim->layers == 1) {
            if (P_da.imageView && P_da.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) {
                dim->ds_clean_mask |= 1u; dim->ds_clean_d = P_da.clearValue.depthStencil.depth;
            }
            if (P_sa.imageView && P_sa.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) {
                dim->ds_clean_mask |= 2u; dim->ds_clean_s = P_sa.clearValue.depthStencil.stencil;
            }
        } else {
            dim->ds_clean_mask = 0;
        }
    }
    for (uint32_t i = 0; i < P_ri.colorAttachmentCount && i < 8; i++) {
        vkimg_t *im = P_att[i].im;
        if (!im || !P_ca[i].imageView) continue;
        if (P_ca[i].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR && im == P_att[i].oim && im->levels == 1 && im->layers == 1) {
            im->col_clean_valid = 1;
            memcpy(im->col_clean_val, P_ca[i].clearValue.color.uint32, 16);
        } else if (im->levels != 1 || im->layers != 1) {
            im->col_clean_valid = 0;
        }
    }
#if defined(DM_OHOS)
    for (uint32_t i = 0; i < P_ri.colorAttachmentCount; i++) {
        vkimg_t *oim = P_att[i].oim;
        if (!oim) continue;
        if (oim->zero_pending) {
            if (P_ca[i].imageView && P_ca[i].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD && P_att[i].im == oim && !g_x_color) {
                P_ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                memset(&P_ca[i].clearValue, 0, sizeof P_ca[i].clearValue);
                VKLOG("zero_pending: pass %d attach %d cleared to zero", g_sub_pass, i);
            }
            oim->zero_pending = 0;
        }
        vk_tex_mark_write(oim);
    }
    if (dim) vk_tex_mark_write(dim);
#endif
    void vk_pass_ts(int end, uint32_t w, uint32_t h, uint32_t fmt, uint32_t draws); vk_pass_ts(0, 0, 0, 0, 0);
    if (rp_on()) {
        rpkey k; memset(&k, 0, sizeof k); k.ncol = P_ri.colorAttachmentCount; k.samples = S.samples ? S.samples : 1;
        fbkey fk; memset(&fk, 0, sizeof fk); VkImageView views[9]; VkClearValue cv[9]; uint32_t na = 0;
        for (uint32_t i = 0; i < k.ncol; i++) if (P_ca[i].imageView) {
            k.cfmt[i] = P_att[i].fmt; k.cload[i] = P_ca[i].loadOp; cv[na] = P_ca[i].clearValue; views[na] = P_ca[i].imageView;
            fk.a[na].usage = P_att[i].im->usage; fk.a[na].flags = P_att[i].im->cflags; fk.a[na].w = P_att[i].w; fk.a[na].h = P_att[i].h; fk.a[na].layers = P_att[i].layers;
            fk.a[na].fmt = P_att[i].im->fmt2 ? (uint32_t)P_att[i].im->fmt : P_att[i].fmt; fk.a[na].fmt2 = (uint32_t)P_att[i].im->fmt2; na++; }   // (a format-listed image (DM_VK_UBWC): its whole list, as imageless framebuffers require)
        if (P_ri.pDepthAttachment || P_ri.pStencilAttachment) {
            k.dfmt = P_att[8].fmt; k.dload = P_da.loadOp; k.sload = P_sa.imageView ? P_sa.loadOp : VK_ATTACHMENT_LOAD_OP_DONT_CARE; k.dstore = P_da.storeOp;
            cv[na] = P_da.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR ? P_da.clearValue : P_sa.clearValue; if (P_sa.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) cv[na].depthStencil.stencil = P_sa.clearValue.depthStencil.stencil;
            views[na] = P_da.imageView;
            fk.a[na].usage = P_att[8].im->usage; fk.a[na].flags = P_att[8].im->cflags; fk.a[na].w = P_att[8].w; fk.a[na].h = P_att[8].h; fk.a[na].layers = P_att[8].layers; fk.a[na].fmt = P_att[8].fmt; na++; }
        VkRenderPass rp = rp_get(&k);
        fk.rp = rp_compat(k.ncol, k.cfmt, k.dfmt, k.samples); fk.w = P_ri.renderArea.extent.width; fk.h = P_ri.renderArea.extent.height; fk.layers = P_ri.layerCount; fk.n = na;
        VkFramebuffer fb = rp && fk.rp ? fb_get(&fk) : VK_NULL_HANDLE;
        if (fb) { VkRenderPassAttachmentBeginInfo abi = {VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO, NULL, na, views};
            VkRenderPassBeginInfo rbi = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, na ? &abi : NULL, rp, fb, P_ri.renderArea, na, na ? cv : NULL};
            vkCmdBeginRenderPass(vk_cmd(), &rbi, VK_SUBPASS_CONTENTS_INLINE); S.rp_pass = 1; }
        else if (g_x_rtdup == 2) { VKRED_ONCE(76, "RT_DUP mode 2: render pass or framebuffer failed; dynamic fallback disabled"); return 0; }
        else if (V.has_dynrender) { vkCmdBeginRendering(vk_cmd(), &P_ri); S.rp_pass = 0; }
        else { VKRED_ONCE(76, "render pass or framebuffer failed without dynamic rendering: pass skipped"); return 0; }   // (still pass_open 2: vk_end_pass drops it)
    } else { vkCmdBeginRendering(vk_cmd(), &P_ri); S.rp_pass = 0; }
    S.pass_open = 1; g_vkst.passes++; g_sub_pass++;
    if (getenv("DM_VK_LOG_CLEAR")) VKLOG("pass %d begins: %ux%u loadOp %d %d, cleared-fold %d", g_sub_pass - 1, S.pass_w, S.pass_h, P_ri.colorAttachmentCount > 0 ? (int)P_ca[0].loadOp : -1, P_ri.colorAttachmentCount > 1 ? (int)P_ca[1].loadOp : -1, P_cleared);
    for (int i = 0; i < 9; i++) { vkimg_t *a = P_att[i].im; if (a && a->rt_last != g_tex_frame + 1) { a->rt_frames = a->rt_last == g_tex_frame ? a->rt_frames + 1 : 1; a->rt_last = g_tex_frame + 1; } }   // (async_pipe)
    { extern uint64_t g_cmd_gen; g_cmd_gen++; }   // the bind cache starts empty in each pass: Adreno does not keep the state a pass's draws set for the next pass (XC3 drew its lighting black)
    if (g_x_tracepass == -2 && g_tex_frame >= g_trace_from && g_tex_frame <= g_trace_to) { g_x_listpasses = 1; VKLOG("--- pass %d: %ux%u, colour formats %d %d, depth format %d", g_sub_pass - 1, S.pass_w, S.pass_h, S.cfmt[0], S.cfmt[1], S.dfmt); }
    else if (g_x_tracepass == -2) g_x_listpasses = 0;
    if (g_x_traceframe[0]) {   // DM_VK_TRACE_FRAME=WxH[:fmt[:fmt]] (live): trace every pass of the next submission whose targets match (a whole effect chain in one log)
        char b[48]; snprintf(b, sizeof b, "%ux%u:%d:%d", S.pass_w, S.pass_h, S.cfmt[0], S.cfmt[1]);
        g_x_tracepass = !strncmp(b, g_x_traceframe, strlen(g_x_traceframe)) ? g_sub_pass - 1 : -1; g_x_traceframe_on = 1; }
    if (g_x_tracesize[0] && g_x_tracepass < 0) {   // DM_VK_TRACE_SIZE=WxH[:format[:format]] (live): trace the next pass whose first colour target is that (passes are numbered anew each frame)
        char b[48]; snprintf(b, sizeof b, "%ux%u:%d:%d", S.pass_w, S.pass_h, S.cfmt[0], S.cfmt[1]);
        const char *h = strchr(g_x_tracesize, '#'); size_t l = h ? (size_t)(h - g_x_tracesize) : strlen(g_x_tracesize);   // #n: the (n+1)th such pass
        if (!strncmp(b, g_x_tracesize, l)) { if (h && atoi(h + 1) > 0) { snprintf(g_x_tracesize + l, sizeof g_x_tracesize - l, "#%d", atoi(h + 1) - 1); setenv("DM_VK_TRACE_SIZE", g_x_tracesize, 1); }
            else { g_x_tracepass = g_sub_pass - 1; g_x_tracesize[0] = 0; setenv("DM_VK_TRACE_SIZE", "", 1); } } }
    if (g_x_tracepass >= 0 && g_sub_pass - 1 == g_x_tracepass) {   // DM_VK_TRACE_PSIZE=WxH[:fmt[:fmt]]: TRACE_PASS only matches a pass whose targets start with this, at present TRACE_FROM..TRACE_TO; other passes are skipped, not consumed
        g_x_tp_ok = 1;
        if (g_x_tracepsize[0]) { char tb[48]; snprintf(tb, sizeof tb, "%ux%u:%d:%d", S.pass_w, S.pass_h, S.cfmt[0], S.cfmt[1]);
            if (strncmp(tb, g_x_tracepsize, strlen(g_x_tracepsize)) || (g_trace_from && g_tex_frame < g_trace_from) || g_tex_frame > g_trace_to) g_x_tp_ok = 0; }
        if (g_x_tp_ok) VKLOG("=== traced pass %d: %ux%u, colour formats %d %d, depth format %d", g_x_tracepass, S.pass_w, S.pass_h, S.cfmt[0], S.cfmt[1], S.dfmt);
    } else g_x_tp_ok = 0; g_pass_draws = 0; g_pass_bb[0] = g_pass_bb[1] = INT32_MAX; g_pass_bb[2] = g_pass_bb[3] = INT32_MIN;
    return 1;
}
void vk_ubd_land(VkCommandBuffer cb); int vk_ubd_shadow(uint64_t a, uint64_t n, VkBuffer *buf, VkDeviceSize *off); void vk_ubd_read(uint64_t a, uint64_t n, uint8_t *dst);
// DM_VK_PASSDUMP=1 (a DM_CTL "env" line; =N waits N - 1 presents first): the next submissions' passes each leave their first colour target in a buffer (up to 48 passes), written as
// DM_ROOT/pass_NN.ppm when the GPU is done (RGBA8 as is, RGBA16F clamped to 0..1, with its NaN / infinite pixel count logged)
// DM_VK_PASSDUMP_SKIP=n (read when a dump starts): leave out each submission's first n passes, to reach a frame's later passes (Xenoblade Chronicles 3's title frame has about 200);
// =WxH: start at the first pass of that size (pass numbers move by tens from frame to frame)
// DM_VK_PASSDUMP_SIZE=WxH[,WxH...] (read when a dump starts): only passes whose first colour target has one of these sizes, over every submission of the frame (no depth),
// to follow one effect's targets when the pass numbers move from frame to frame (Xenoblade Chronicles 3's 384x216 clouds)
// DM_VK_PASSDUMP_FRAMES=N (read when a dump starts): keep dumping for N presents (up to 96 dumps in all), to catch an effect that is wrong in single frames
typedef struct { VkBuffer b; VkDeviceMemory m; void *p; uint32_t w, h; VkFormat f; uint64_t fence; int pass; uint64_t present, serial, pool, off; VkDeviceSize nbytes; VkMemoryPropertyFlags memory_flags; uint32_t level, layer; VkImageAspectFlags aspect; } pdump_t;
enum { PD_MAX = 96 };
static pdump_t g_pd[PD_MAX]; static int g_npd, g_pd_skip, g_pd_frames; static char g_pd_size[128], g_pd_from[32];   // state 0 off, 1 dumping this submission's passes, 2 waiting to write
static void pass_dump_depth(void);
static void texdump_flush(void);
static void pass_dump(void) {
    texdump_flush();
    if (g_pd_state == 1 && g_sub_pass - 1 < g_pd_skip) return;   // (a submission with fewer passes dumps nothing, and the next one is tried)
    { const char *pp = getenv("DM_VK_PASSDUMP_PASS"); if (g_pd_state == 1 && pp && *pp) {   // DM_VK_PASSDUMP_PASS=n[,n...] (live): only these pass numbers of each submission,
        int hit = 0; for (const char *q = pp; *q;) { char *e; long v = strtol(q, &e, 10); if (e == q) break; if (v == g_sub_pass - 1) hit = 1; q = *e ? e + 1 : e; }   // to follow a few passes
        if (!hit) return; } }                                                                                                                                       // over many frames
    { const char *pf = getenv("DM_VK_PASSDUMP_FMT"); int a, b;   // DM_VK_PASSDUMP_FMT=a/b (live): only passes whose first two colour formats are VkFormat a and b (pass numbers move)
      if (g_pd_state == 1 && pf && sscanf(pf, "%d/%d", &a, &b) == 2 && ((int)S.cfmt[0] != a || (int)S.cfmt[1] != b)) return; }
    if (g_pd_state == 1 && g_pd_from[0]) { char wh[32]; snprintf(wh, sizeof wh, "%ux%u", S.pass_w, S.pass_h); if (strcmp(wh, g_pd_from)) return; g_pd_from[0] = 0; }
    if (!g_pd_size[0]) pass_dump_depth();
    int ci = 0; while (ci < S.ncol && ci < 8 && !S.rt_has_col[ci]) ci++;   // the first colour target bound (Pokémon Legends: Arceus's G-buffer leaves colour 0 unbound)
    const char *pt = getenv("DM_VK_PASSDUMP_TARGET"); if (pt && *pt && atoi(pt) >= 0 && atoi(pt) < 8 && S.rt_has_col[atoi(pt)]) ci = atoi(pt);   // =n: colour target n where the pass has one
    if (g_pd_state != 1 || g_npd >= PD_MAX || !S.ncol || ci >= S.ncol || ci >= 8) return;
    vkimg_t *im = vk_tex(&S.rt_col[ci]);
    if (im && g_pd_size[0]) { char wh[32]; snprintf(wh, sizeof wh, "%ux%u", im->w, im->h); const char *f = strstr(g_pd_size, wh); size_t l = strlen(wh);
        if (!f || (f != g_pd_size && f[-1] != ',') || (f[l] && f[l] != ',')) return;
        const char *dd = getenv("DM_VK_PASSDUMP_DEPTH"); if (dd && atoi(dd)) pass_dump_depth(); }   // DM_VK_PASSDUMP_DEPTH=1: the size-filtered passes' depth too
    if (!im || (im->fmt != VK_FORMAT_R8G8B8A8_UNORM && im->fmt != VK_FORMAT_R8G8B8A8_SRGB && im->fmt != VK_FORMAT_R16G16B16A16_SFLOAT && im->fmt != VK_FORMAT_B8G8R8A8_UNORM &&
                                                    im->fmt != VK_FORMAT_B10G11R11_UFLOAT_PACK32 && im->fmt != VK_FORMAT_R16_SFLOAT && im->fmt != VK_FORMAT_R8_UNORM && im->fmt != VK_FORMAT_A2B10G10R10_UNORM_PACK32 && im->fmt != VK_FORMAT_R16G16_SFLOAT && im->fmt != VK_FORMAT_R32_SFLOAT)) return;
    const view_t *cv = S.rt_has_cview[ci] ? &S.rt_cview[ci] : NULL;   // the view's level and layer (a cube face of an array, a mip)
    uint32_t lv = cv && cv->set_levels ? cv->base_level : 0, ly = cv && cv->set_layers ? cv->min_layer : 0, w = im->w >> lv ? im->w >> lv : 1, h = im->h >> lv ? im->h >> lv : 1;
    if (lv >= im->levels || ly >= im->layers) lv = ly = 0, w = im->w, h = im->h;
    uint32_t bpp = im->fmt == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : im->fmt == VK_FORMAT_R16_SFLOAT ? 2 : im->fmt == VK_FORMAT_R8_UNORM ? 1 : 4; VkDeviceSize n = (VkDeviceSize)w * h * bpp;
    pdump_t *d = &g_pd[g_npd++]; d->w = w; d->h = h; d->f = im->fmt; d->pass = g_sub_pass - 1; d->present = g_tex_frame;
    d->serial = S.rt_col[ci].serial; d->pool = (uint64_t)(uintptr_t)S.rt_col[ci].pool; d->off = (uint64_t)S.rt_col[ci].off;
    d->nbytes = n; d->level = lv; d->layer = ly; d->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, n, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE};
    VKCHK(vkCreateBuffer(V.dev, &bi, NULL, &d->b)); VkMemoryRequirements rq; vkGetBufferMemoryRequirements(V.dev, d->b, &rq);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, rq.size, vk_mem_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0)};
    d->memory_flags = V.mem.memoryTypes[ai.memoryTypeIndex].propertyFlags;
    VKCHK(vkAllocateMemory(V.dev, &ai, NULL, &d->m)); VKCHK(vkBindBufferMemory(V.dev, d->b, d->m, 0)); VKCHK(vkMapMemory(V.dev, d->m, 0, VK_WHOLE_SIZE, 0, &d->p));
    VkCommandBuffer cb = vk_cmd(); vk_img_barrier_all(cb);
    VkBufferImageCopy c = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, lv, ly, 1}, {0, 0, 0}, {w, h, 1}};
    if (getenv("DM_VK_TEST_CLEAR")) {   // readback A/B: a known colour separates GPU output from a broken image→buffer path
        VkClearColorValue magenta = {{1, 0, 1, 1}}; VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, lv, 1, ly, 1};
        vkCmdClearColorImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, &magenta, 1, &rg); vk_img_barrier_all(cb);
    }
    vkCmdCopyImageToBuffer(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, d->b, 1, &c); vk_img_barrier_all(cb);
}
static void texdump_flush(void) {   // DM_VK_TEXDUMP: outside a render pass (pass_dump runs after its end)
    vkimg_t *im = g_td_im; if (!im || g_pd_state != 1) return; g_td_im = NULL; g_td_done = 1;
    VkFormatProperties fp; vkGetPhysicalDeviceFormatProperties(V.pd, im->fmt, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT)) { VKLOG("texdump: format %d cannot be blitted", im->fmt); return; }
    const char *tl = getenv("DM_VK_TEXDUMP_LEVEL"); uint32_t lv = tl && *tl ? (uint32_t)atoi(tl) : 0; if (lv >= im->levels) lv = im->levels - 1;   // =n: that mip level instead of level 0
    uint32_t w = im->w >> lv ? im->w >> lv : 1, h = im->h >> lv ? im->h >> lv : 1;
    VkCommandBuffer cb = vk_cmd(); vk_img_barrier_all(cb);
    // 3D images: im->layers is 1 and the depth (im->d) is the slice count: dump slices 0..5 (their baseArrayLayer is the z slice in VkImageBlit).
    uint32_t nsl = im->d > 1 ? im->d : im->layers;
    for (uint32_t ly = 0; ly < nsl && ly < 6 && g_npd < PD_MAX; ly++) {
        VkImageCreateInfo ic = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_R16G16B16A16_SFLOAT, {w, h, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT,
            VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
        VkImage ti; VKCHK(vkCreateImage(V.dev, &ic, NULL, &ti)); VkMemoryRequirements rq; vkGetImageMemoryRequirements(V.dev, ti, &rq);
        VkMemoryAllocateInfo ma = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, rq.size, vk_mem_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0)};
        VkDeviceMemory tm; VKCHK(vkAllocateMemory(V.dev, &ma, NULL, &tm)); VKCHK(vkBindImageMemory(V.dev, ti, tm, 0));
        VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, ti, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
        // 3D images take the slice in the blit's z offsets (srcSubresource must be baseArrayLayer 0, layerCount 1 for them)
        int is3d = im->d > 1;
        VkImageBlit r = {{VK_IMAGE_ASPECT_COLOR_BIT, lv, is3d ? 0 : ly, 1}, {{0, 0, is3d ? (int32_t)ly : 0}, {(int32_t)w, (int32_t)h, is3d ? (int32_t)ly + 1 : 1}}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {(int32_t)w, (int32_t)h, 1}}};
        vkCmdBlitImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, ti, VK_IMAGE_LAYOUT_GENERAL, 1, &r, VK_FILTER_NEAREST); vk_img_barrier_all(cb);
        pdump_t *d = &g_pd[g_npd++]; d->w = w; d->h = h; d->f = VK_FORMAT_R16G16B16A16_SFLOAT; d->pass = -100 - (int)ly; d->present = g_tex_frame;
        d->serial = 0; d->pool = im->pool; d->off = (uint64_t)im->off;
        d->nbytes = (VkDeviceSize)w * h * 8; d->level = lv; d->layer = ly; d->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, (VkDeviceSize)w * h * 8, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE};
        VKCHK(vkCreateBuffer(V.dev, &bi, NULL, &d->b)); vkGetBufferMemoryRequirements(V.dev, d->b, &rq);
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, rq.size, vk_mem_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0)};
        d->memory_flags = V.mem.memoryTypes[ai.memoryTypeIndex].propertyFlags;
        VKCHK(vkAllocateMemory(V.dev, &ai, NULL, &d->m)); VKCHK(vkBindBufferMemory(V.dev, d->b, d->m, 0)); VKCHK(vkMapMemory(V.dev, d->m, 0, VK_WHOLE_SIZE, 0, &d->p));
        VkBufferImageCopy c = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {w, h, 1}};
        vkCmdCopyImageToBuffer(cb, ti, VK_IMAGE_LAYOUT_GENERAL, d->b, 1, &c); vk_img_barrier_all(cb);
        vk_defer_free_image(ti, tm);
    }
    VKLOG("texdump: %ux%u fmt %d layers %u d %u levels %u (level %u, %u slices dumped) at pool %#llx+%#llx: dumps with pass -100 - layer", im->w, im->h, im->fmt, im->layers, im->d, im->levels, lv, nsl < 6 ? nsl : 6, (unsigned long long)im->pool, (unsigned long long)im->off);
}
static void pass_dump_depth(void) {   // the pass's depth (D24S8 / D32 / D16) as a pdump_t with f = the depth format; written as a grayscale stretched between its min and max
    if (g_pd_state != 1 || g_npd >= PD_MAX || !S.rt_has_dep) return;
    vkimg_t *im = vk_tex(&S.rt_dep); if (!im || !(im->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) return;
    uint32_t bpp = im->fmt == VK_FORMAT_D16_UNORM ? 2 : 4; VkDeviceSize n = (VkDeviceSize)im->w * im->h * bpp;
    pdump_t *d = &g_pd[g_npd++]; d->w = im->w; d->h = im->h; d->f = im->fmt; d->pass = g_sub_pass - 1; d->present = g_tex_frame;
    d->serial = 0; d->pool = im->pool; d->off = (uint64_t)im->off;
    d->nbytes = n; d->level = 0; d->layer = 0; d->aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, n, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE};
    VKCHK(vkCreateBuffer(V.dev, &bi, NULL, &d->b)); VkMemoryRequirements rq; vkGetBufferMemoryRequirements(V.dev, d->b, &rq);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, rq.size, vk_mem_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0)};
    d->memory_flags = V.mem.memoryTypes[ai.memoryTypeIndex].propertyFlags;
    VKCHK(vkAllocateMemory(V.dev, &ai, NULL, &d->m)); VKCHK(vkBindBufferMemory(V.dev, d->b, d->m, 0)); VKCHK(vkMapMemory(V.dev, d->m, 0, VK_WHOLE_SIZE, 0, &d->p));
    VkCommandBuffer cb = vk_cmd(); vk_img_barrier_all(cb);
    VkBufferImageCopy c = {0, 0, 0, {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1}, {0, 0, 0}, {im->w, im->h, 1}};
    vkCmdCopyImageToBuffer(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, d->b, 1, &c); vk_img_barrier_all(cb);
}
// DM_VK_VDUMP=1 (live): the inputs of the first draw of passes 0 and 2 of every present, two ways each. "Replay": what the replay thread would give
// the draw, read from the NVN state at the draw (every uniform buffer S.ubo has bound for the stage/registers, every vertex stream, the index buffer;
// vk_ubd_read: guest memory with the in-flight copies and the deferred updates applied; the buffer the binding or descriptor names, a shadow when
// deferred updates overlap a uniform buffer). "GPU": the bytes as the GPU has them when the pass is over (a copy out of that same buffer and offset,
// recorded after the pass, read once its fence passed). DM_ROOT/vdraw.txt gets a line per differing range, count lines every 120 presents, and with
// DM_VK_VDUMP=2 one line per present for the vertex stage's first uniform buffer and one for the streams and the index buffer (first words as floats
// or hex, both ways; 300 presents). The file stops at 8 MB. Nothing goes to host.log beyond the counts (a capped log must not stop this).
// (FFT's title flicker on 0.8.9: one game frame slot in three draws its art with another transform than the game wrote, same commands)
typedef struct { uint64_t a; VkBuffer buf; VkDeviceSize off; uint32_t n, gbase; uint8_t kind; int8_t st; int16_t reg; int8_t shad; } vd_range_t;   // kind 0 uniform buffer, 1 vertex stream, 2 index buffer
enum { VD_RMAX = 24, VD_BYTES = 65536 + 4096 };
typedef struct { vd_range_t r[VD_RMAX]; int nr; uint32_t nb; uint8_t cpu[VD_BYTES], raw[VD_BYTES]; VkBuffer b; VkDeviceMemory m; uint8_t *p; uint64_t fence, present; int ready, pass; } vdump_t;
static vdump_t g_vd[16]; static int g_vd_n; static uint64_t g_vd_checked, g_vd_diff, g_vd_last, g_vd_file_bytes, g_vd_verbose; static uint64_t g_vd_armed_at = ~0ull, g_vd_armed; static vdump_t *g_vd_cur;
int vk_sub_open(void);
static void vd_range(uint8_t kind, int st, int reg, uint64_t a, uint32_t n) {
    vdump_t *d = g_vd_cur; if (!d || d->b == VK_NULL_HANDLE || d->nr >= VD_RMAX || !a || !n) return;
    if (d->nb + n > VD_BYTES) n = VD_BYTES - d->nb;
    if (!n) return;
    VkBuffer buf = VK_NULL_HANDLE; VkDeviceSize off = 0; int shad = 0;
    if (kind == 0) shad = vk_ubd_shadow(a, n, &buf, &off);   // as cbuf_desc: a deferred update over it is read through its shadow
    if (shad) { buf = VK_NULL_HANDLE; off = 0; }   // a shadow is no transfer source (the ring is a uniform buffer only: a copy from it crashed the driver): the replay side alone
    else if (!vk_buf_at(a, n, &buf, &off)) return;
    vd_range_t *r = &d->r[d->nr]; *r = (vd_range_t){a, buf, off, n, d->nb, kind, (int8_t)st, (int16_t)reg, (int8_t)shad};
    vk_ubd_read(a, n, d->cpu + d->nb);
    if (!shad) memcpy(d->raw + d->nb, (const void *)(uintptr_t)a, n);   // the guest's bytes as they are (no in-flight copy, no deferred update)
    d->nb += n; d->nr++;
}
static void vd_arm(void) {   // prepare_draw: the first draw of a watched pass of this present
    if (g_vd_armed_at != g_tex_frame) {   // a new present: an entry still open was never closed (its pass was kept open past the hook): it is dropped
        g_vd_armed_at = g_tex_frame; g_vd_armed = 0;
        if (g_vd_cur) { vkUnmapMemory(V.dev, g_vd_cur->m); vkDestroyBuffer(V.dev, g_vd_cur->b, NULL); vkFreeMemory(V.dev, g_vd_cur->m, NULL); g_vd_cur = NULL; } }
    int pass = g_sub_pass - 1; if (pass < 0 || pass > 30 || (g_vd_armed >> pass & 1)) return;
    const char *e = getenv("DM_VK_VDUMP"); if (!e || !atoi(e) || atoi(e) == 3) return;
    int on = pass == 0;
    { const char *ps = getenv("DM_VK_VDUMP_PASSES"); if (ps && *ps) { char q[16]; snprintf(q, sizeof q, ",%d,", pass); on = strstr(ps, q) != NULL; } }
    if (!on) return;
    g_vd_armed |= 1u << pass;
    if (g_vd_n >= 16 || g_vd_cur) return;
    vdump_t *d = &g_vd[g_vd_n]; memset(d, 0, sizeof *d);
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, VD_BYTES, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE};
    if (vkCreateBuffer(V.dev, &bi, NULL, &d->b) != VK_SUCCESS) { d->b = VK_NULL_HANDLE; return; }
    VkMemoryRequirements rq; vkGetBufferMemoryRequirements(V.dev, d->b, &rq);
    uint32_t mt = vk_mem_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
    if (mt == 0xffffffffu) mt = vk_mem_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, rq.size, mt};
    if (mt == 0xffffffffu || vkAllocateMemory(V.dev, &ai, NULL, &d->m) != VK_SUCCESS) { vkDestroyBuffer(V.dev, d->b, NULL); d->b = VK_NULL_HANDLE; return; }
    vkBindBufferMemory(V.dev, d->b, d->m, 0); vkMapMemory(V.dev, d->m, 0, VK_WHOLE_SIZE, 0, (void **)&d->p);
    d->present = g_tex_frame; d->pass = pass; g_vd_cur = d;
    for (int st = 0; st < 6; st++) for (int reg = 0; reg < 16; reg++) { const p_bind_buf *u = &S.ubo[st][reg]; if (u->addr) { uint32_t cap = st == 0 ? 65536u : 256u, n = u->size && u->size < cap ? (uint32_t)u->size : cap; vd_range(0, st, reg, u->addr, n); } }   // a binding without a size is a 64 KB range (as cbuf_desc reads it)   // the vertex stage's first two buffers whole (FFT's UI draws: 608 bytes and 64 KB), the others 256 bytes
    for (int b = 0; b < 16; b++) if (S.vbuf[b].address && S.vbuf[b].size) vd_range(1, b, 0, S.vbuf[b].address, S.vbuf[b].size < 256 ? (uint32_t)S.vbuf[b].size : 256u);
}
static void vd_log(const char *fmt, ...) {
    const char *root = getenv("DM_ROOT"); char path[1024]; snprintf(path, sizeof path, "%s/vdraw.txt", root ? root : ".");
    FILE *f = fopen(path, "a"); if (!f) return;
    va_list ap; va_start(ap, fmt); int n = vfprintf(f, fmt, ap); va_end(ap); fputc('\n', f); fclose(f);
    g_vd_file_bytes += (uint64_t)(n + 1);
}
static void vd_words(char *out, size_t cap, const uint8_t *p, int hex) {
    int o = 0; uint32_t w[8]; memcpy(w, p, 32);
    for (int i = 0; i < 8 && (size_t)o < cap; i++) {
        if (hex) o += snprintf(out + o, cap - (size_t)o, "%s%08x", i ? " " : "", w[i]);
        else { float f; memcpy(&f, &w[i], 4); o += snprintf(out + o, cap - (size_t)o, "%s%.6g", i ? " " : "", f); }
    }
}
static void vd_poll(void) {   // between submissions (vk_pass_dump_poll: every present; vdump_pass_end: every pass end)
    uint64_t done = vk_fence_done();
    for (int i = 0; i < g_vd_n; i++) { vdump_t *d = &g_vd[i]; if (d->ready) continue;
        if (!d->fence) { if (vk_sub_open()) break; d->fence = mtl_last_fence(); }   // its submission closed: the fence it went out with
        if ((int64_t)(done - d->fence) < 0) break;
        d->ready = 1;
        if (g_vd_file_bytes < (8u << 20)) {
            int verbose = d->pass == 0 && g_vd_verbose < 300 && getenv("DM_VK_VDUMP") && atoi(getenv("DM_VK_VDUMP")) >= 2;
            if (verbose) g_vd_verbose++;
            char a[220], b[220];
            for (int k = 0; k < d->nr; k++) { vd_range_t *r = &d->r[k];
                const uint8_t *g = d->p + r->gbase, *c = d->cpu + r->gbase;
                if (!r->buf) {
                    if (verbose) { vd_words(a, sizeof a, c, r->kind == 0 ? 0 : 1); vd_log("present %llu %%3=%llu pass %d %s st %d r%d addr %#llx n %u (a shadow: the GPU side is not read): replay %s", (unsigned long long)d->present, (unsigned long long)(d->present % 3), d->pass, r->kind == 0 ? "ubo" : r->kind == 1 ? "vbuf" : "ibuf", r->st, r->reg, (unsigned long long)r->a, r->n, a); }
                    continue; }
                int diff = memcmp(g, c, r->n) != 0;
                if (diff) {
                    g_vd_diff++; vd_words(a, sizeof a, c, 0); vd_words(b, sizeof b, g, 0);
                    uint32_t fo = 0; while (fo < r->n && g[fo] == c[fo]) fo++; uint32_t fw[4], gw[4]; memcpy(fw, c + (fo & ~3u), 16); memcpy(gw, g + (fo & ~3u), 16);
                    if (fo >= 32) snprintf(a + strlen(a), sizeof a - strlen(a), " first difference at byte %u: replay %08x %08x %08x %08x", fo, fw[0], fw[1], fw[2], fw[3]), snprintf(b + strlen(b), sizeof b - strlen(b), " | at %u: gpu %08x %08x %08x %08x", fo, gw[0], gw[1], gw[2], gw[3]);
                    static const char *const kn[3] = {"ubo", "vbuf", "ibuf"};
                    vd_log("present %llu %%3=%llu pass %d DIFF %s st %d r%d addr %#llx n %u shad %d: replay %s | gpu %s", (unsigned long long)d->present, (unsigned long long)(d->present % 3), d->pass,
                           kn[r->kind < 3 ? r->kind : 0], r->st, r->reg, (unsigned long long)r->a, r->n, r->shad, a, b);
                }
                if (verbose && r->kind == 0 && r->st == 0 && r->reg == 0) { vd_words(a, sizeof a, c, 0); vd_words(b, sizeof b, g, 0);
                    vd_log("present %llu %%3=%llu pass %d c0 addr %#llx n %u shad %d%s%s: replay %s | gpu %s", (unsigned long long)d->present, (unsigned long long)(d->present % 3), d->pass,
                           (unsigned long long)r->a, r->n, r->shad, diff ? " DIFF" : "", memcmp(d->raw + r->gbase, c, r->n) ? " (raw memory differs from the replay's view)" : "", a, b); }
                if (verbose && r->kind == 0 && r->reg != 0) { uint32_t fo = 0; while (fo < r->n && g[fo] == c[fo]) fo++; vd_words(a, sizeof a, c, 0); vd_words(b, sizeof b, g, 0);
                    vd_log("present %llu %%3=%llu pass %d ubo st %d r%d addr %#llx n %u shad %d%s%s: first difference at byte %u; head replay %s | gpu %s", (unsigned long long)d->present, (unsigned long long)(d->present % 3), d->pass, r->st, r->reg,
                           (unsigned long long)r->a, r->n, r->shad, diff ? " DIFF" : "", memcmp(d->raw + r->gbase, c, r->n) ? " (raw memory differs from the replay's view)" : "", fo, a, b); }
                if (verbose && r->kind != 0) { vd_words(a, sizeof a, c, 1); vd_words(b, sizeof b, g, 1);
                    vd_log("present %llu %%3=%llu   %s st %d addr %#llx n %u%s%s: replay %s | gpu %s", (unsigned long long)d->present, (unsigned long long)(d->present % 3),
                           r->kind == 1 ? "vbuf" : "ibuf", r->st, (unsigned long long)r->a, r->n, diff ? " DIFF" : "", memcmp(d->raw + r->gbase, c, r->n) ? " (raw differs)" : "", a, b); }
            }
        }
        g_vd_checked++;
    }
    // no compaction while an entry is being filled past the in-flight ones: a shift would leave it at the wrong index (that double-freed entries and crashed the driver)
    while (!g_vd_cur && g_vd_n && g_vd[0].ready) { vkUnmapMemory(V.dev, g_vd[0].m); vkDestroyBuffer(V.dev, g_vd[0].b, NULL); vkFreeMemory(V.dev, g_vd[0].m, NULL); g_vd_n--; memmove(g_vd, g_vd + 1, sizeof(vdump_t) * (size_t)g_vd_n); }
    if (g_vd_checked >= g_vd_last + 120) { g_vd_last = g_vd_checked;
        vd_log("vdump: %llu pass records compared, %llu ranges where the GPU bytes differ from the replay's view", (unsigned long long)g_vd_checked, (unsigned long long)g_vd_diff);
        VKLOG("vdump: %llu pass records compared, %llu ranges differ, file bytes %llu", (unsigned long long)g_vd_checked, (unsigned long long)g_vd_diff, (unsigned long long)g_vd_file_bytes); }
}
static void vdump_pass_end(void) {   // vk_end_pass: no render pass is open
    const char *e = getenv("DM_VK_VDUMP"); if (!e || !atoi(e) || atoi(e) == 3) return;
    if (!g_vd_cur) return;   // the first pass end after the arming closes it, whatever the pass number is then (a pass kept open runs under the next number)
    vdump_t *d = g_vd_cur;
    for (int k = 0; k < d->nr; k++) { vd_range_t *r = &d->r[k]; if (!r->buf) continue; VkBufferCopy c = {r->off, r->gbase, r->n}; vkCmdCopyBuffer(vk_cmd(), r->buf, d->b, 1, &c); }
    g_vd_cur = NULL; if (d->nr) { d->fence = mtl_last_fence() + 1; g_vd_n++; }   // its submission is the next commit (as pass_dump's fences)
}
// DM_VK_VDUMP=3 (live): frame diff, the host's view alone (no GPU copy). Every draw and dispatch of a present becomes a record of what it reads: its parameters, the
// shader keys, every bound uniform buffer (vk_ubd_read, 1 KiB), storage buffer (256 B), texture, sampler and image handles, the vertex layout with 192 B of each
// stream, the index data (512 B) and the push constants; at each pass start a record of the targets and the fixed-function state. When the next present's first
// draw comes, the record is compared with the present before it and with the present three before (the game's same frame slot); DM_ROOT/vdraw.txt gets a line
// per differing record and field (48 lines a present, 90 presents). (FFT's title flicker on 0.8.9: the first draw's inputs are the same on the GPU and the host
// in the dark slot, so what the dark present reads differently is looked for over the whole present)
enum { VD3_BYTES = 2 << 20, VD3_MAX = 1024, VD3_PRESENTS = 90, VD3_LINES = 48 };
typedef struct { uint64_t present; uint32_t n, len, off[VD3_MAX]; uint8_t kind[VD3_MAX], pass[VD3_MAX]; uint8_t *buf; } vd3_t;
static vd3_t g_vd3[4]; static int g_vd3_cur = -1, g_vd3_last_pass = -1; static uint64_t g_vd3_logged, g_vd3_lines;
static uint8_t g_vd3_big[9 * sizeof(tex_t) + 8 * sizeof(view_t) + 6 * 256 * 24 + 4096];
static int vd3_on(void) { const char *e = getenv("DM_VK_VDUMP"); return e && atoi(e) == 3; }
static void vd3_put(vd3_t *r, uint8_t tag, const void *p, uint32_t n) {
    if (!r->buf || r->len + 3 + n > VD3_BYTES || n > 0xffff) return;
    r->buf[r->len++] = tag; r->buf[r->len++] = (uint8_t)n; r->buf[r->len++] = (uint8_t)(n >> 8);
    if (p) memcpy(r->buf + r->len, p, n); else memset(r->buf + r->len, 0, n);
    r->len += n;
}
static void vd3_mem(vd3_t *r, uint8_t tag, int st, int reg, uint64_t a, uint32_t n, uint32_t cap, int ubo) {   // one bound range: where, how big, its bytes (outside the pools: no bytes)
    uint8_t buf[1024 + 24]; int32_t s32 = (int32_t)st, r32 = (int32_t)reg; uint32_t m = n < cap ? n : cap;
    memcpy(buf, &s32, 4); memcpy(buf + 4, &r32, 4); memcpy(buf + 8, &a, 8); memcpy(buf + 16, &n, 4); memcpy(buf + 20, &m, 4);
    if (m) {
        if (ubo) vk_ubd_read(a, m, buf + 24);
        else { VkBuffer b; VkDeviceSize o; if (vk_buf_at(a, m, &b, &o)) memcpy(buf + 24, (const void *)(uintptr_t)a, m); else m = 0, memcpy(buf + 20, &m, 4); }
    }
    vd3_put(r, tag, buf, 24 + m);
}
static void vd3_handles(vd3_t *r, uint8_t tag, int row, int n, const uint64_t *h, const uint64_t *seq) {   // every bound handle of every stage: stage, register, handle (, registration sequence); row: a stage's slots
    uint32_t k = 0, es = seq ? 24 : 16;
    for (int st = 0; st < 6; st++) for (int i = 0; i < n; i++) if (h[st * row + i]) { int32_t a = st, b = i; memcpy(g_vd3_big + k, &a, 4); memcpy(g_vd3_big + k + 4, &b, 4); memcpy(g_vd3_big + k + 8, &h[st * row + i], 8); if (seq) memcpy(g_vd3_big + k + 16, &seq[st * row + i], 8); k += es; }
    vd3_put(r, tag, g_vd3_big, k);
}
static void vd3_rs(vd3_t *r) {   // the open pass's targets and the fixed-function state
    uint32_t k = 0;
#define VD3_RS(f) do { memcpy(g_vd3_big + k, &S.f, sizeof S.f); k += (uint32_t)sizeof S.f; } while (0)
    VD3_RS(rt_n); for (int i = 0; i < 8; i++) { VD3_RS(rt_col[i]); VD3_RS(rt_cview[i]); } VD3_RS(rt_dep); VD3_RS(rt_dview); VD3_RS(rt_has_col); VD3_RS(rt_has_cview); VD3_RS(rt_has_dep); VD3_RS(rt_has_dview);
    VD3_RS(row_stride); VD3_RS(image_stride); VD3_RS(vp); VD3_RS(dnear); VD3_RS(dfar); VD3_RS(sc); VD3_RS(sc_set); VD3_RS(vp_sw); VD3_RS(sref); VD3_RS(smask); VD3_RS(swmask); VD3_RS(pofs); VD3_RS(blendc);
    VD3_RS(depth_clamp); VD3_RS(rast_discard); VD3_RS(prim_restart); VD3_RS(blend); VD3_RS(color); VD3_RS(chmask); VD3_RS(ms); VD3_RS(poly); VD3_RS(ds); VD3_RS(dbnd); VD3_RS(line_width); VD3_RS(tex_base); VD3_RS(samp_base);
#undef VD3_RS
    vd3_put(r, 'r', g_vd3_big, k);
}
static void vd3_record(vd3_t *r, uint8_t kind, const void *dp) {
    if (kind == 2) { const p_dispatch *d = dp; int32_t v[4] = { d->x, d->y, d->z, 0 }; uint64_t in = d->ind; vd3_put(r, 'p', v, 16); vd3_put(r, 'p', &in, 8); }
    else if (kind == 1) { const p_draw_idx *d = dp; int32_t v[8] = { d->prim, d->itype, d->count, d->base_vertex, d->base_instance, d->instances, d->mdi_i, 0 }; uint64_t a[3] = { d->ibuf, d->ind, d->mdi_cnt }; vd3_put(r, 'p', v, 32); vd3_put(r, 'p', a, 24); }
    else { const p_draw *d = dp; int32_t v[7] = { d->prim, d->first, d->count, d->instances, d->base_instance, d->mdi_i, 0 }; uint64_t a[2] = { d->ind, d->mdi_cnt }; vd3_put(r, 'p', v, 28); vd3_put(r, 'p', a, 16); }
    uint64_t keys[6]; for (int st = 0; st < 6; st++) keys[st] = S.sh[st] ? S.sh[st]->key : 0; vd3_put(r, 's', keys, sizeof keys);
    for (int st = 0; st < 6; st++) for (int reg = 0; reg < 16; reg++) { const p_bind_buf *u = &S.ubo[st][reg]; if (u->addr) { uint32_t cap = st == 0 ? 65536u : 256u, n = u->size && u->size < cap ? (uint32_t)u->size : cap; vd3_mem(r, 'u', st, reg, u->addr, n, 1024, 1); } }   // as cbuf_desc reads a binding (no size: 64 KB)
    for (int st = 0; st < 6; st++) for (int reg = 0; reg < 16; reg++) { const p_bind_buf *b = &S.ssbo[st][reg]; if (b->addr) vd3_mem(r, 'b', st, reg, b->addr, b->size && b->size < 0x10000ull ? (uint32_t)b->size : 256u, 256, 0); }
    vd3_handles(r, 't', 256, 256, S.tex[0], S.tex_sseq[0]); vd3_handles(r, 'm', 128, 128, S.samp[0], S.samp_sseq[0]); vd3_handles(r, 'g', 32, 32, S.img[0], NULL);
    if (kind != 2) {
        vd3_put(r, 'v', S.vattr, sizeof S.vattr); vd3_put(r, 'v', S.vstream, sizeof S.vstream); vd3_put(r, 'v', S.vbuf, sizeof S.vbuf);
        for (int b = 0; b < 16; b++) if (S.vbuf[b].address && S.vbuf[b].size) vd3_mem(r, 'c', 0, b, S.vbuf[b].address, S.vbuf[b].size < 192 ? (uint32_t)S.vbuf[b].size : 192u, 192, 0);
        if (kind == 1) { const p_draw_idx *d = dp; uint32_t isz = d->itype == 0 ? 1 : d->itype == 1 ? 2 : 4, n = (uint32_t)d->count < 512 ? (uint32_t)d->count * isz : 512u; if (!d->ind && d->ibuf) vd3_mem(r, 'i', 0, 0, d->ibuf, n, 512, 0); }
    }
    vd3_put(r, 'c', S.push[kind == 2], sizeof S.push[0]);
}
static void vd3_field(const vd3_t *r, int back, uint32_t di, int fi, uint8_t tag, const uint8_t *was, const uint8_t *now, uint32_t n) {
    if (g_vd3_lines++ >= VD3_LINES) return;
    uint32_t fo = 0; while (fo < n && was[fo] == now[fo]) fo++;
    if (n >= 16) {
        uint32_t o = fo & ~3u; if (o + 16 > n) o = n - 16; uint32_t wa[4], wb[4]; memcpy(wa, was + o, 16); memcpy(wb, now + o, 16); char x[96], y[96]; int kx = 0, ky = 0;
        for (int i = 0; i < 4; i++) { kx += snprintf(x + kx, sizeof x - kx, "%s%08x", i ? " " : "", wa[i]); ky += snprintf(y + ky, sizeof y - ky, "%s%08x", i ? " " : "", wb[i]); }
        vd_log("fdiff: present %llu %%3=%llu vs -%d: record %u kind %u pass %d field %c#%d len %u: first difference at byte %u (word %u): was %s | now %s", (unsigned long long)r->present, (unsigned long long)(r->present % 3), back, di,
               r->kind[di], r->pass[di], tag, fi, n, fo, o / 4, x, y);
    } else vd_log("fdiff: present %llu %%3=%llu vs -%d: record %u kind %u pass %d field %c#%d len %u: differs (first difference at byte %u)", (unsigned long long)r->present, (unsigned long long)(r->present % 3), back, di,
                  r->kind[di], r->pass[di], tag, fi, n, fo);
}
static void vd3_compare(vd3_t *r) {   // the present that just ended: against the present before it and the present three before
    if (!r->buf || !r->n) return;
    for (int back = 1; back <= 3; back += 2) {
        vd3_t *p = &g_vd3[(r->present - back) & 3]; if (p == r || p->present != r->present - back || !p->buf) continue;
        if (g_vd3_logged >= VD3_PRESENTS) continue;
        g_vd3_logged++; g_vd3_lines = 0;
        uint32_t common = r->n < p->n ? r->n : p->n, nd = 0;
        for (uint32_t i = 0; i < common; i++) {
            uint32_t ao = r->off[i], bo = p->off[i], ae = i + 1 < r->n ? r->off[i + 1] : r->len, be = i + 1 < p->n ? p->off[i + 1] : p->len;
            if (ae - ao == be - bo && !memcmp(r->buf + ao, p->buf + bo, ae - ao)) continue;
            nd++;
            if (g_vd3_lines >= VD3_LINES) continue;
            if (r->kind[i] != p->kind[i] || r->pass[i] != p->pass[i]) { g_vd3_lines++; vd_log("fdiff: present %llu %%3=%llu vs -%d: record %u: kind/pass %u/%d against %u/%d", (unsigned long long)r->present, (unsigned long long)(r->present % 3), back, i,
                r->kind[i], r->pass[i], p->kind[i], p->pass[i]); continue; }
            uint32_t a = ao, b = bo; int fi = 0;
            while (a + 3 <= ae && b + 3 <= be) {
                uint8_t ta = r->buf[a], tb = p->buf[b]; uint32_t la = r->buf[a + 1] | ((uint32_t)r->buf[a + 2] << 8), lb = p->buf[b + 1] | ((uint32_t)p->buf[b + 2] << 8);
                if (ta != tb || la != lb) { g_vd3_lines++; vd_log("fdiff: present %llu %%3=%llu vs -%d: record %u: field %d: structure differs (%c %u against %c %u)", (unsigned long long)r->present, (unsigned long long)(r->present % 3), back, i, fi, ta, la, tb, lb); break; }
                a += 3; b += 3;
                if (memcmp(r->buf + a, p->buf + b, la)) vd3_field(r, back, i, fi, ta, p->buf + b, r->buf + a, la);
                a += la; b += lb; fi++;
            }
        }
        if (r->n != p->n) { nd += r->n > p->n ? r->n - p->n : p->n - r->n; if (g_vd3_lines++ < VD3_LINES) vd_log("fdiff: present %llu %%3=%llu vs -%d: %u records against %u", (unsigned long long)r->present, (unsigned long long)(r->present % 3), back, r->n, p->n); }
        vd_log("fdiff: present %llu %%3=%llu vs present %llu (%%3=%llu): %u of %u records differ", (unsigned long long)r->present, (unsigned long long)(r->present % 3), (unsigned long long)p->present, (unsigned long long)(p->present % 3), nd, common);
    }
}
static void vd3_draw(uint8_t kind, const void *dp) {   // draw, draw_idx and dispatch: after prepare_draw
    if (!vd3_on()) { g_vd3_cur = -1; return; }
    vd3_t *r = &g_vd3[g_tex_frame & 3];
    if (g_vd3_cur != (int)(g_tex_frame & 3) || r->present != g_tex_frame) {   // the first draw of a present
        if (g_vd3_cur >= 0 && r->present != g_tex_frame) vd3_compare(&g_vd3[g_vd3_cur]);
        if (!r->buf) { r->buf = malloc(VD3_BYTES); if (!r->buf) { g_vd3_cur = -1; return; } }
        r->present = g_tex_frame; r->n = 0; r->len = 0; g_vd3_cur = (int)(g_tex_frame & 3); g_vd3_last_pass = -1;
    }
    if (r->n >= VD3_MAX) return;
    int pass = g_sub_pass - 1;
    if (pass != g_vd3_last_pass) { uint32_t di = r->n++; r->off[di] = r->len; r->kind[di] = 3; r->pass[di] = (uint8_t)pass; g_vd3_last_pass = pass; vd3_rs(r); if (r->n >= VD3_MAX) return; }
    uint32_t di = r->n++; r->off[di] = r->len; r->kind[di] = kind; r->pass[di] = (uint8_t)pass;   // the draw's own record (without it its fields read as the pass record's)
    vd3_record(r, kind, dp);
}
static inline float half2f(uint16_t h) { uint32_t s = (uint32_t)(h >> 15) << 31, e = (h >> 10) & 31, m = h & 1023, f;
    if (!e) { if (!m) f = s; else { e = 1; while (!(m & 1024)) { m <<= 1; e--; } m &= 1023; f = s | ((e + 112) << 23) | (m << 13); } } else if (e == 31) f = s | 0x7f800000 | (m << 13); else f = s | ((e + 112) << 23) | (m << 13);
    float r; memcpy(&r, &f, 4); return r; }
void vk_pass_dump_poll(uint64_t done_fence) {   // gfx_vk_present.c, every present: start on the switch, write once the GPU finished
    vd_poll();
    const char *e = getenv("DM_VK_PASSDUMP");
    { const char *pf = getenv("DM_VK_PASSDUMP_FROM");   // DM_VK_PASSDUMP_FROM=<present>: start the dump at that present of this launch (release builds have no DM_CTL to switch it live); one shot
      if (g_pd_state == 0 && pf && *pf) { if (g_tex_frame < strtoull(pf, NULL, 10)) return; if (!e || !atoi(e)) e = "1"; setenv("DM_VK_PASSDUMP_FROM", "", 1); } }
    if (g_pd_state == 0 && e && atoi(e) > 1) { char n[16]; snprintf(n, sizeof n, "%d", atoi(e) - 1); setenv("DM_VK_PASSDUMP", n, 1); return; }   // =N: the frame after N - 1 more presents
    if (g_pd_state == 0 && e && atoi(e)) { const char *sk = getenv("DM_VK_PASSDUMP_SKIP"); g_pd_skip = sk && !strchr(sk, 'x') ? atoi(sk) : 0;
        snprintf(g_pd_from, sizeof g_pd_from, "%s", sk && strchr(sk, 'x') ? sk : "");
        const char *sz = getenv("DM_VK_PASSDUMP_SIZE"); snprintf(g_pd_size, sizeof g_pd_size, "%s", sz && strcmp(sz, "0") ? sz : "");
        { const char *td = getenv("DM_VK_TEXDUMP"); const char *pl = td ? strchr(td, '+') : NULL; g_td_pool = pl ? strtoull(td, NULL, 16) : 0; g_td_off = pl ? strtoll(pl + 1, NULL, 16) : -1; g_td_im = NULL; g_td_done = 0; }
        const char *fr = getenv("DM_VK_PASSDUMP_FRAMES"); g_pd_frames = fr && atoi(fr) > 1 ? atoi(fr) : 1;
        g_pd_state = 1; g_npd = 0; setenv("DM_VK_PASSDUMP", "0", 1); VKLOG("pass dump: the next submission's passes from pass %d", g_pd_skip); return; }
    if (g_pd_state == 1 && g_npd && --g_pd_frames > 0 && g_npd < PD_MAX - 8) return;   // DM_VK_PASSDUMP_FRAMES=N: N presents in a row (with DM_VK_PASSDUMP_SIZE)
    if (g_pd_state == 1 && g_npd) { g_pd_state = 2; for (int i = 0; i < g_npd; i++) g_pd[i].fence = mtl_last_fence() + 1; return; }
    if (g_pd_state != 2 || !g_npd || done_fence < g_pd[g_npd - 1].fence) return;
    const char *root = getenv("DM_ROOT");
    for (int i = 0; i < g_npd; i++) {
        pdump_t *d = &g_pd[i]; char path[1024]; snprintf(path, sizeof path, "%s/pass_%02d.ppm", root ? root : ".", i);
        VKLOG("pass dump %02d is the submission's pass %d (present %llu)", i, d->pass, (unsigned long long)d->present);
        // fence 完成后使非一致映射对 CPU 可见；整段映射避免 atom 对齐尾部错误。
        if (!(d->memory_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            VkMappedMemoryRange mr = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, NULL, d->m, 0, VK_WHOLE_SIZE};
            VkResult r = vkInvalidateMappedMemoryRanges(V.dev, 1, &mr);
            if (r != VK_SUCCESS) { VKLOG("pass dump %02d: invalidate failed %d", i, r); vkDestroyBuffer(V.dev, d->b, NULL); vkFreeMemory(V.dev, d->m, NULL); continue; }
        }
        VKLOG("pass dump %02d raw: format %d bytes %llu memory flags %#x level %u layer %u aspect %#x pool %#llx+%#llx", i, d->f, (unsigned long long)d->nbytes, d->memory_flags, d->level, d->layer, d->aspect, (unsigned long long)d->pool, (unsigned long long)d->off);
        { char rp[1100]; snprintf(rp, sizeof rp, "%s.raw", path); FILE *rf = fopen(rp, "wb"); if (rf) { fwrite(d->p, 1, (size_t)d->nbytes, rf); fclose(rf); } }
        FILE *f = fopen(path, "wb"); if (!f) { vkDestroyBuffer(V.dev, d->b, NULL); vkFreeMemory(V.dev, d->m, NULL); continue; } fprintf(f, "P6\n%u %u\n255\n", d->w, d->h);
        uint8_t *row = malloc((size_t)d->w * 3); uint64_t bad = 0; float mx = 0, mn = 0; double sum = 0;
        if (d->f == VK_FORMAT_R32_SFLOAT || d->f == VK_FORMAT_D24_UNORM_S8_UINT || d->f == VK_FORMAT_D32_SFLOAT || d->f == VK_FORMAT_D32_SFLOAT_S8_UINT || d->f == VK_FORMAT_D16_UNORM || d->f == VK_FORMAT_X8_D24_UNORM_PACK32) {
            size_t np = (size_t)d->w * d->h; float lo = 1e30f, hi = -1e30f; float *v = malloc(np * sizeof *v);
            for (size_t k = 0; k < np; k++) { float x;
                if (d->f == VK_FORMAT_D16_UNORM) x = ((const uint16_t *)d->p)[k] / 65535.f;
                else if (d->f == VK_FORMAT_R32_SFLOAT || d->f == VK_FORMAT_D32_SFLOAT || d->f == VK_FORMAT_D32_SFLOAT_S8_UINT) memcpy(&x, (const uint8_t *)d->p + 4 * k, 4);
                else x = (((const uint32_t *)d->p)[k] & 0xffffff) / 16777215.f;
                v[k] = x; if (isfinite(x)) { if (x < lo) lo = x; if (x > hi) hi = x; } }
            for (uint32_t y = 0; y < d->h; y++) { for (uint32_t x = 0; x < d->w; x++) { float t = hi > lo ? (v[(size_t)y * d->w + x] - lo) / (hi - lo) : 0; if (!isfinite(t)) t = 0; row[3 * x] = row[3 * x + 1] = row[3 * x + 2] = (uint8_t)(fminf(fmaxf(t, 0), 1) * 255); } fwrite(row, 1, (size_t)d->w * 3, f); }
            { char rp[1100]; snprintf(rp, sizeof rp, "%s.f32", path); FILE *rf = fopen(rp, "wb"); if (rf) { fwrite(v, sizeof *v, np, rf); fclose(rf); } }   // the values themselves
            free(v); free(row); fclose(f); VKLOG("pass dump %02d: depth %ux%u format %d, values %.6f .. %.9g → %s", i, d->w, d->h, d->f, lo, hi, path);
            vkDestroyBuffer(V.dev, d->b, NULL); vkFreeMemory(V.dev, d->m, NULL); continue;
        }
        if (d->f == VK_FORMAT_R16G16_SFLOAT) {   // signed two-channel fields (velocities): red and green around grey, 1/16 a step; the values themselves in .f32 (r, g a texel)
            size_t np = (size_t)d->w * d->h; float *v = malloc(np * 2 * sizeof *v), lo = 0, hi = 0; uint64_t nz = 0;
            for (size_t k = 0; k < np * 2; k++) { v[k] = half2f(((const uint16_t *)d->p)[k]); if (v[k] < lo) lo = v[k]; if (v[k] > hi) hi = v[k]; }
            for (uint32_t y = 0; y < d->h; y++) { for (uint32_t x = 0; x < d->w; x++) { const float *t = v + 2 * ((size_t)y * d->w + x); int on = t[0] != 0 || t[1] != 0; nz += on;
                for (int c = 0; c < 2; c++) { float q = 128 + t[c] * 16; row[3 * x + c] = (uint8_t)(q < 0 ? 0 : q > 255 ? 255 : q); } row[3 * x + 2] = on ? 255 : 128; }
                fwrite(row, 1, (size_t)d->w * 3, f); }
            { char rp[1100]; snprintf(rp, sizeof rp, "%s.f32", path); FILE *rf = fopen(rp, "wb"); if (rf) { fwrite(v, sizeof *v, np * 2, rf); fclose(rf); } }
            free(v); free(row); fclose(f); VKLOG("pass dump %02d: %ux%u RG16F, values %.3f .. %.3f, nonzero texels %llu → %s", i, d->w, d->h, lo, hi, (unsigned long long)nz, path);
            vkDestroyBuffer(V.dev, d->b, NULL); vkFreeMemory(V.dev, d->m, NULL); continue;
        }
        for (uint32_t y = 0; y < d->h; y++) { for (uint32_t x = 0; x < d->w; x++) {
            if (d->f == VK_FORMAT_R16G16B16A16_SFLOAT || d->f == VK_FORMAT_B10G11R11_UFLOAT_PACK32 || d->f == VK_FORMAT_R16_SFLOAT) { float v3[3];
                if (d->f == VK_FORMAT_R16G16B16A16_SFLOAT) { const uint16_t *p = (const uint16_t *)d->p + ((size_t)y * d->w + x) * 4; for (int c = 0; c < 3; c++) v3[c] = half2f(p[c]); }
                else if (d->f == VK_FORMAT_R16_SFLOAT) v3[0] = v3[1] = v3[2] = half2f(((const uint16_t *)d->p)[(size_t)y * d->w + x]);
                else { uint32_t w = ((const uint32_t *)d->p)[(size_t)y * d->w + x];   // 11-bit and 10-bit floats: a half's exponent and top mantissa bits
                    v3[0] = half2f((uint16_t)((w & 0x7ff) << 4)); v3[1] = half2f((uint16_t)((w >> 11 & 0x7ff) << 4)); v3[2] = half2f((uint16_t)((w >> 22 & 0x3ff) << 5)); }
                for (int c = 0; c < 3; c++) { float v = v3[c]; if (v != v || v > 65000.f || v < -65000.f) { bad++; v = 1; } if (v > mx) mx = v; if (v < mn) mn = v; sum += v; row[3 * x + c] = (uint8_t)(v <= 0 ? 0 : v >= 1 ? 255 : v * 255 + .5f); } }
            else if (d->f == VK_FORMAT_R8_UNORM) row[3 * x] = row[3 * x + 1] = row[3 * x + 2] = ((const uint8_t *)d->p)[(size_t)y * d->w + x];
            else if (d->f == VK_FORMAT_A2B10G10R10_UNORM_PACK32) { uint32_t w = ((const uint32_t *)d->p)[(size_t)y * d->w + x]; for (int c = 0; c < 3; c++) row[3 * x + c] = (uint8_t)((w >> (10 * c) & 0x3ff) >> 2); }
            else { const uint8_t *p = (const uint8_t *)d->p + ((size_t)y * d->w + x) * 4; int bgr = d->f == VK_FORMAT_B8G8R8A8_UNORM; row[3 * x] = p[bgr ? 2 : 0]; row[3 * x + 1] = p[1]; row[3 * x + 2] = p[bgr ? 0 : 2]; } }
            fwrite(row, 1, (size_t)d->w * 3, f); }
        free(row); fclose(f);
        VKLOG("pass dump %02d: %ux%u format %d serial %llu pool %#llx+%#llx → %s", i, d->w, d->h, d->f, (unsigned long long)d->serial, (unsigned long long)d->pool, (unsigned long long)d->off, path);
        if (d->f == VK_FORMAT_R16G16B16A16_SFLOAT || d->f == VK_FORMAT_B10G11R11_UFLOAT_PACK32 || d->f == VK_FORMAT_R16_SFLOAT) VKLOG("   NaN/inf channels %llu, finite values %.3f .. %.3f, mean %.5f", (unsigned long long)bad, mn, mx, sum / (3.0 * d->w * d->h));
        if (d->f == VK_FORMAT_B10G11R11_UFLOAT_PACK32 && d->w * d->h <= 4) { char t[200]; int k = 0;   // a tiny target (an exposure value): every texel
            for (uint32_t q = 0; q < d->w * d->h; q++) { uint32_t w = ((const uint32_t *)d->p)[q];
                k += snprintf(t + k, sizeof t - k, " (%g %g %g)", half2f((uint16_t)((w & 0x7ff) << 4)), half2f((uint16_t)((w >> 11 & 0x7ff) << 4)), half2f((uint16_t)((w >> 22 & 0x3ff) << 5))); }
            VKLOG("   texels:%s", t); }
        vkDestroyBuffer(V.dev, d->b, NULL); vkFreeMemory(V.dev, d->m, NULL);
    }
    g_npd = 0; g_pd_state = 0;
}
// DM_VK_CRUMBS=1 (start-up), for a device lost (a GPU hang): every pass end and dispatch writes {submission, pass} into host-visible memory after a full barrier, and the host
// keeps the shaders each pass drew with; when the device is lost (vk_crumbs_report), the last work the GPU finished and the passes after it are logged
static int g_crumbs = -1; static VkBuffer g_crumb_buf; static volatile uint32_t *g_crumb;
typedef struct { uint32_t sub; int pass, n; uint64_t k[8][3]; } crumb_t; static crumb_t g_cring[512]; static unsigned g_cn;
static int crumbs_on(void) {
    if (g_crumbs < 0) { const char *e = getenv("DM_VK_CRUMBS"); g_crumbs = e && atoi(e);
        if (g_crumbs) { VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 256, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE};
            VKCHK(vkCreateBuffer(V.dev, &bi, NULL, &g_crumb_buf)); VkMemoryRequirements rq; vkGetBufferMemoryRequirements(V.dev, g_crumb_buf, &rq);
            VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, rq.size, vk_mem_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0)};
            VkDeviceMemory m; VKCHK(vkAllocateMemory(V.dev, &ai, NULL, &m)); VKCHK(vkBindBufferMemory(V.dev, g_crumb_buf, m, 0)); void *p; VKCHK(vkMapMemory(V.dev, m, 0, VK_WHOLE_SIZE, 0, &p)); g_crumb = p; g_crumb[0] = 0; } }
    return g_crumbs;
}
static crumb_t *crumb_cur(void) { crumb_t *c = &g_cring[(g_cn ? g_cn - 1 : 0) % 512]; uint32_t sub = (uint32_t)mtl_last_fence() + 1;
    if (!g_cn || c->sub != sub || c->pass != g_sub_pass - 1) { c = &g_cring[g_cn++ % 512]; memset(c, 0, sizeof *c); c->sub = sub; c->pass = g_sub_pass - 1; } return c; }
static void crumb_draw(uint64_t a, uint64_t b, uint64_t c3) { if (!crumbs_on()) return; crumb_t *c = crumb_cur();
    for (int i = 0; i < c->n; i++) if (c->k[i][0] == a && c->k[i][1] == b && c->k[i][2] == c3) return; if (c->n < 8) { c->k[c->n][0] = a; c->k[c->n][1] = b; c->k[c->n][2] = c3; c->n++; } }
static void crumb_mark(int dispatch) { if (!crumbs_on()) return; VkCommandBuffer cb = vk_cmd(); vk_img_barrier_all(cb);
    vkCmdFillBuffer(cb, g_crumb_buf, 0, 4, ((uint32_t)(mtl_last_fence() + 1) & 0xffff) << 16 | (dispatch ? 0x8000u : 0) | ((uint32_t)(g_sub_pass - 1) & 0x7fff)); }
void vk_crumbs_report(void) {
    if (g_crumbs <= 0 || !g_crumb) return;
    uint32_t v = g_crumb[0], sub = v >> 16, pass = v & 0x7fff;
    VKLOG("[crumbs] the GPU last finished submission %u (low 16 bits) %s %u", sub, v & 0x8000 ? "a dispatch after pass" : "pass", pass);
    int shown = 0;
    for (unsigned i = g_cn > 512 ? g_cn - 512 : 0; i < g_cn && shown < 12; i++) { crumb_t *c = &g_cring[i % 512];
        if ((c->sub & 0xffff) < sub || ((c->sub & 0xffff) == sub && c->pass <= (int)pass)) continue;
        shown++; VKLOG("[crumbs] then submission %u pass %d:", c->sub, c->pass);
        for (int k = 0; k < c->n; k++) VKLOG("[crumbs]   shaders %016llx %016llx %016llx", (unsigned long long)c->k[k][0], (unsigned long long)c->k[k][1], (unsigned long long)c->k[k][2]); }
}
void vk_prof_end(void) {
    if (!g_prof_on || !g_prof_t0) return;
    extern uint64_t g_pkg_ns, g_pkg_n; uint64_t tot = tick() - g_prof_t0; g_prof_t0 = 0;
    { const char *th = getenv("DM_VK_PROF_MS"); uint64_t t = th ? (uint64_t)atoi(th) * 1000000ull : 40000000ull; if (tot < t) return; }
    double ms = 1e-6; uint64_t known = g_prof_ns[0] + g_prof_ns[1] + g_prof_ns[2] + g_prof_ns[3] + g_prof_ns[4] + g_prof_ns[5] + g_prof_ns[6] + g_prof_ns[7];
    { extern uint64_t g_set_hits, g_set_new, g_ns_set_build, g_ns_set_hash, g_ns_set_new, g_set_memo, g_set_memo_bad;
      VKLOG("sets (present %llu): %llu reused, %llu new; hash %.1f ms, collect %.1f ms, alloc+write %.1f ms",
          (unsigned long long)g_tex_frame, (unsigned long long)g_set_hits, (unsigned long long)g_set_new,
          g_ns_set_hash * 1e-6, g_ns_set_build * 1e-6, g_ns_set_new * 1e-6);
      extern uint64_t g_set_memo, g_set_memo_bad; VKLOG("  set memo: %llu hits (%llu differences in verify mode)", (unsigned long long)g_set_memo, (unsigned long long)g_set_memo_bad);
      extern uint64_t g_ubd_shadows, g_ubd_bytes; VKLOG("  ubd shadows: %llu (%.1f MB)", (unsigned long long)g_ubd_shadows, g_ubd_bytes * 1e-6); }
    VKLOG("slow replay (present %llu): %.1f ms; pipelines built here %llu in %.1f ms, textures %.1f ms (%llu packaged uploads, %.1f ms of it), pools sync %.1f ms, shader modules %.1f ms, pipeline binds %.1f ms, descriptor sets %.1f ms, cuts %.1f ms, compute pipelines %.1f ms, other %.1f ms",
          (unsigned long long)g_tex_frame, tot * ms, (unsigned long long)(g_vkst.pipes_built - g_prof_pipes0), g_prof_ns[0] * ms, g_prof_ns[1] * ms, (unsigned long long)(g_pkg_n - g_prof_npkg0),
          (g_pkg_ns - g_prof_pkg0) * ms, g_prof_ns[2] * ms, g_prof_ns[3] * ms, g_prof_ns[4] * ms, g_prof_ns[5] * ms, g_prof_ns[6] * ms, g_prof_ns[7] * ms, (tot > known ? tot - known : 0) * ms);
}
// Linear render targets (NVN LINEAR_RENDER_TARGET) are their storage on the Switch: the CPU can read what the GPU drew straight from the pool. Here a Vulkan image holds
// the drawing and the pool memory kept what it held before. Super Mario Odyssey's fluid surface (al::FluidSimulateWave: the Cap Kingdom ground fog's wave solver ends in a
// 128x128 RGBA16F linear target that the fog's vertex shader samples, and a 256x128 R32F one) is such a target. So a pass that drew into one copies each such colour
// target back to its storage, at its stride, marked as written by the GPU (the pools' copy-back carries it to the CPU). DM_VK_LIN_BACK=0 (live, A/B): not
static void lin_back(void) {
    for (int i = 0; i < S.ncol && i < 8; i++) {
        vkimg_t *im = P_att[i].oim; const tex_t *t = S.rt_has_col[i] ? &S.rt_col[i] : NULL; const vkfmt_t *f = t ? vk_fmt(t->d.format) : NULL;
        if (!im || !t || !t->mem || !(t->d.flags & NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET) || !f || !f->bpb || f->bw > 1 || im->levels != 1 || im->layers != 1 || im->d != 1) continue;
        size_t stride = t->d.stride ? t->d.stride : (size_t)im->w * f->bpb, len = stride * (im->h - 1) + (size_t)im->w * f->bpb; VkBuffer b; VkDeviceSize o;
        if (stride % f->bpb || stride < (size_t)im->w * f->bpb || !vk_buf_at((uint64_t)(uintptr_t)t->mem, len, &b, &o) || o % f->bpb) continue;
        VkCommandBuffer cb = vk_cmd(); vk_img_barrier_all(cb);
        VkBufferImageCopy r = {o, (uint32_t)(stride / f->bpb), 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {im->w, im->h, 1}};
        vkCmdCopyImageToBuffer(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, b, 1, &r); vk_img_barrier_all(cb);
        void vk_gpu_wrote(uint64_t a, uint64_t n); vk_gpu_wrote((uint64_t)(uintptr_t)t->mem, len);
        { static int n; if (n++ < 4) VKLOG("linear render target %ux%u (nvn format %#x, stride %zu) copied back to its storage %p", im->w, im->h, t->d.format, stride, (void *)t->mem); }
    }
}
static int begin_pass(void);
static void draw(const p_draw *d);
static void draw_idx(const p_draw_idx *d);
void vk_end_pass(void) {
    if (g_x_listpasses && !g_trace_brief && S.pass_open == 1) { Dl_info di; void *ra = __builtin_return_address(0); uintptr_t base = dladdr((void *)vk_end_pass, &di) ? (uintptr_t)di.dli_fbase : 0; VKLOG("    ended from %#llx (%llu draws)", (unsigned long long)((uintptr_t)ra - base), (unsigned long long)g_pass_draws); }   // (DM_VK_TRACE_PASS=-2: who ends each pass)
    if (S.pass_open == 2 && P_cleared) {   // only clears: the pass still runs, for its load ops
        // An attachment of a pass without a draw that is neither cleared nor kept through a scratch image is loaded and stored unchanged: on a tiler that is
        // the whole pass (BOTW's shrine: four such passes on 1600x900 target sets). Its load and store are dropped; DM_VK_X_NOCD=1 keeps them
        if (!g_x_nocd) {
            for (int i = 0; i < S.ncol; i++) if (P_ca[i].imageView && P_ca[i].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD && P_ca[i].resolveMode == VK_RESOLVE_MODE_NONE && P_dup_owner[i] < 0 && P_att[i].im == P_att[i].oim) P_ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, P_ca[i].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            if (P_da.imageView && P_da.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) P_da.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, P_da.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            if (P_sa.imageView && P_sa.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) P_sa.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, P_sa.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        }
        (void)pass_commit(); }
    if (S.pass_open == 1) { if (g_gd_n) gbuf_defer_flush(vk_cmd()); if (S.rp_pass) vkCmdEndRenderPass(vk_cmd()); else vkCmdEndRendering(vk_cmd()); void vk_pass_ts(int end, uint32_t w, uint32_t h, uint32_t fmt, uint32_t draws); vk_pass_ts(1, S.pass_w, S.pass_h, (uint32_t)S.cfmt[0], (uint32_t)g_pass_draws | (g_pass_draws ? (uint32_t)((g_pass_bb[2] - g_pass_bb[0]) & 0xffff) << 16 : 0));
#if defined(DM_OHOS)
        if (g_pass_draws && S.ncol > 0 && P_att[0].oim && P_att[0].oim->aspect == VK_IMAGE_ASPECT_COLOR_BIT &&
            P_att[0].oim->w >= 640 && P_att[0].oim->h >= 360 && P_att[0].oim->samples <= 1 &&
            (P_att[0].oim->fmt == VK_FORMAT_R8G8B8A8_UNORM || P_att[0].oim->fmt == VK_FORMAT_R8G8B8A8_SRGB ||
             P_att[0].oim->fmt == VK_FORMAT_B10G11R11_UFLOAT_PACK32 || P_att[0].oim->fmt == VK_FORMAT_R16G16B16A16_SFLOAT ||
             P_att[0].oim->fmt == VK_FORMAT_A2B10G10R10_UNORM_PACK32) &&
            (P_att[0].oim == g_last_rt_img || g_pass_draws >= g_last_rt_draws)) {
            g_last_rt_img = P_att[0].oim;
            if (g_pass_draws > g_last_rt_draws) g_last_rt_draws = g_pass_draws;
        }
#endif
        if (P_nalias) {   // the aliased slots' stores land on their layer now, before anything samples or dumps it
            VkCommandBuffer cb = vk_cmd(); vk_img_barrier_all(cb);
            for (int k = 0; k < P_nalias; k++) {
                img_col_dirty(P_alias[k].dst);
                if (P_alias[k].fmt != P_alias[k].dst->fmt) {
                    VkFormatProperties sf, df; vkGetPhysicalDeviceFormatProperties(V.pd, (VkFormat)P_alias[k].fmt, &sf); vkGetPhysicalDeviceFormatProperties(V.pd, P_alias[k].dst->fmt, &df);
                    if (!(sf.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) || !(df.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
                        static int saidb; if (!saidb++) VKLOG("RT_ALIAS: no blit %u -> %u; copy-back skipped", P_alias[k].fmt, P_alias[k].dst->fmt);
                        continue;
                    }
                    VkImageBlit bl = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, P_alias[k].nly}, {{0, 0, 0}, {(int32_t)P_alias[k].w, (int32_t)P_alias[k].h, 1}},
                                      {VK_IMAGE_ASPECT_COLOR_BIT, 0, P_alias[k].ly, P_alias[k].nly}, {{0, 0, 0}, {(int32_t)P_alias[k].w, (int32_t)P_alias[k].h, 1}}};
                    vkCmdBlitImage(cb, P_alias[k].src, VK_IMAGE_LAYOUT_GENERAL, P_alias[k].dst->img, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_NEAREST);
                    continue;
                }
                VkImageCopy r = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, P_alias[k].nly}, {0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, P_alias[k].ly, P_alias[k].nly}, {0, 0, 0}, {P_alias[k].w, P_alias[k].h, 1}};
                vkCmdCopyImage(cb, P_alias[k].src, VK_IMAGE_LAYOUT_GENERAL, P_alias[k].dst->img, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
            }
            vk_img_barrier_all(cb); P_nalias = 0;
        }
        if (P_ndupcopy) {   // mode 6: land the dropped dup slots' layers from their owners' layers, before anything samples or dumps them
            VkCommandBuffer cb = vk_cmd(); vk_img_barrier_all(cb);
            for (int k = 0; k < P_ndupcopy; k++) {
                img_col_dirty(P_dupcopy[k].im);
                VkImageCopy r = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, P_dupcopy[k].src_ly, 1}, {0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, P_dupcopy[k].dst_ly, 1}, {0, 0, 0}, {P_dupcopy[k].w, P_dupcopy[k].h, 1}};
                vkCmdCopyImage(cb, P_dupcopy[k].im->img, VK_IMAGE_LAYOUT_GENERAL, P_dupcopy[k].im->img, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
            }
            vk_img_barrier_all(cb); P_ndupcopy = 0;
        }
        pass_dump(); vdump_pass_end(); if (g_x_tracepass >= 0 && g_sub_pass - 1 == g_x_tracepass && g_x_tp_ok) { setenv("DM_VK_TRACE_PASS", "-1", 1); g_x_tracepass = -1; } }
    if (S.pass_open == 1 && g_lin_back && g_pass_draws) lin_back();
    if (S.pass_open == 1) crumb_mark(0);
    gbuf_defer_reset_pass();
    S.pass_open = 0; S.bound_pipe = VK_NULL_HANDLE; S.dup_omit = 0; g_tf_in_pass = 0;
#if defined(DM_OHOS)
    P_nfb = 0;
    S.rt_depth_hidden = 0;
    S.rt_col_hidden = 0;
#endif
    if (P_sp_owe) {   // mode 8: re-run the fog draws in a one-attachment pass so the dropped slot's true store lands
        P_sp_owe = 0; P_sp_capture = 0;
        uint8_t save[8]; memcpy(save, S.rt_has_col, sizeof save); int save_n = S.rt_n;
        for (int i = 0; i < 8; i++) S.rt_has_col[i] = (i == P_sp_slot);
        if (begin_pass()) {
            for (int k = 0; k < P_nsp; k++) { if (P_sp[k].idxed) draw_idx(&P_sp[k].di); else draw(&P_sp[k].d); }
            vk_end_pass();
        }
        memcpy(S.rt_has_col, save, sizeof save); S.rt_n = save_n; P_nsp = 0;
    }
    if (g_lyr_cap) {   // a pass into a 3D texture: replay its draws once per slice, each through a one-layer view of that slice (see g_lyr)
        g_lyr_cap = 0; int need = g_lyr_need; g_lyr_need = 0; int nd = g_lyr_n; g_lyr_n = 0;
        int ok = nd > 0 && need > 1 && need <= 64; for (int k = 0; ok && k < nd; k++) if ((g_lyr[k].idxed ? g_lyr[k].di.instances : g_lyr[k].d.instances) < need) ok = 0;
        if (ok && S.rt_has_cview[0]) {
            view_t sv = S.rt_cview[0];
            for (int L = 0; L < need; L++) {
                S.rt_cview[0].set_layers = 1; S.rt_cview[0].min_layer = (uint16_t)L; S.rt_cview[0].nlayers = 1;
                if (!begin_pass()) break;
                for (int k = 0; k < nd; k++) {
                    if (g_lyr[k].idxed) { p_draw_idx dd = g_lyr[k].di; dd.instances = L + 1; draw_idx(&dd); }
                    else { p_draw dd = g_lyr[k].d; dd.instances = L + 1; draw(&dd); }
                }
                vk_end_pass();
            }
            S.rt_cview[0] = sv;
            static int nr; if (nr++ < 4) VKLOG("3D target pass: %d slices replayed one by one (%d draws)", need, nd);
        } else if (nd) { static int nf; if (nf++ < 4) VKLOG("3D target pass: %d slices, NOT replayed (draws %d, instanced %d)", need, nd, ok); }
    }
}
// a pass end before something that reads or writes pool memory other than through a uniform binding (copies, fills, dispatches, buffer ↔ texture
// copies, the submission's end): the deferred uniform updates land first (draws read them through their shadows, so ordinary pass ends keep them)
void vk_end_pass_land(void) { vk_end_pass(); if (vk_sub_open()) vk_ubd_land(vk_cmd()); }
static int pass_whole(VkRect2D r) { return !r.offset.x && !r.offset.y && r.extent.width >= S.pass_w && r.extent.height >= S.pass_h; }
// Upstream nvn_mtl.m rt_dup_omit / rt_dup_next_omit semantics for exact-subresource duplicate colour slots
// (e.g. BotW G-buffer c1=c2, c3=c4; Tomodachi Life c0=c1 written only through c1).
static int rt_cur_slot_same(int a, int b) {
    if (a < 0 || b < 0 || a >= S.rt_n || b >= S.rt_n || !S.rt_has_col[a] || !S.rt_has_col[b]) return 0;
    if (S.rt_col[a].serial != S.rt_col[b].serial) return 0;
    uint32_t la = S.rt_has_cview[a] && S.rt_cview[a].set_levels ? S.rt_cview[a].base_level : 0;
    uint32_t lb = S.rt_has_cview[b] && S.rt_cview[b].set_levels ? S.rt_cview[b].base_level : 0;
    uint32_t ya = S.rt_has_cview[a] && S.rt_cview[a].set_layers ? S.rt_cview[a].min_layer : 0;
    uint32_t yb = S.rt_has_cview[b] && S.rt_cview[b].set_layers ? S.rt_cview[b].min_layer : 0;
    return la == lb && ya == yb;
}
static int rt_cur_slot_same_fmt(int a, int b) {
    if (a < 0 || b < 0 || a >= S.rt_n || b >= S.rt_n || !S.rt_has_col[a] || !S.rt_has_col[b]) return 0;
    uint32_t fa = S.rt_has_cview[a] && S.rt_cview[a].set_format ? S.rt_cview[a].format : S.rt_col[a].d.format;
    uint32_t fb = S.rt_has_cview[b] && S.rt_cview[b].set_format ? S.rt_cview[b].format : S.rt_col[b].d.format;
    return fa == fb;
}
static uint8_t rt_cur_dup_omit(uint8_t prefer) {
    uint8_t omit = 0, seen = 0;
    for (int i = 0; i < S.rt_n && i < 8; i++) {
        if (!S.rt_has_col[i] || (seen >> i & 1)) continue;
        uint8_t grp = (uint8_t)(1u << i);
        for (int j = i + 1; j < S.rt_n && j < 8; j++) if (rt_cur_slot_same(i, j)) grp |= (uint8_t)(1u << j);
        seen |= grp;
        if (grp == (uint8_t)(1u << i)) continue;
        uint8_t pick = (uint8_t)(grp & prefer);
        int owner = pick ? __builtin_ctz(pick) : i;
        omit |= (uint8_t)(grp & ~(1u << owner));
    }
    return omit;
}
static uint8_t rt_cur_dup_next_omit(uint8_t cur_omit, uint8_t want) {
    if (!(want & cur_omit)) return cur_omit;
    uint8_t prefer = 0, seen = 0;
    for (int i = 0; i < S.rt_n && i < 8; i++) {
        if (!S.rt_has_col[i] || (seen >> i & 1)) continue;
        uint8_t grp = (uint8_t)(1u << i);
        for (int j = i + 1; j < S.rt_n && j < 8; j++) if (rt_cur_slot_same(i, j)) grp |= (uint8_t)(1u << j);
        seen |= grp;
        if (grp == (uint8_t)(1u << i)) continue;
        uint8_t cur_own = (uint8_t)(grp & ~cur_omit);
        if ((want & cur_own) || !(want & grp)) prefer |= cur_own;
        else prefer |= (uint8_t)(1u << __builtin_ctz(want & grp));
    }
    return rt_cur_dup_omit(prefer);
}
static uint8_t rt_draw_write_slots(const vkshader_t *fs) {
    if (!fs || S.rast_discard) return 0;
    uint8_t want = 0;
    for (int i = 0; i < S.rt_n && i < 8; i++) {
        if (!S.rt_has_col[i]) continue;
        if (!((S.chmask.mask >> (4 * i)) & 0xf)) continue;
        if (fs->out_locs && !(fs->out_locs & (1u << i))) continue;
        want |= (uint8_t)(1u << i);
    }
    return want;
}
static int begin_pass(void) {
    if (S.pass_open) return 1;
    int psplit = g_psplit_now; g_psplit_now = 0;   // a pass split (prepare_draw): taken before any early return, so the flag never forces a later pass's cut
    VkCommandBuffer cb = vk_cmd();
    VkRenderingAttachmentInfo *ca = P_ca; memset(ca, 0, sizeof P_ca);
    memset(P_att, 0, sizeof P_att);
    P_nalias = 0; P_ndupcopy = 0;
#if defined(DM_OHOS)
    P_nfb = 0;
#endif
    for (int i = 0; i < 8; i++) P_dup_owner[i] = -1;
    uint8_t dup_omit = g_x_rtdup == 8 ? rt_cur_dup_omit(S.dup_prefer) : 0;
    S.dup_omit = 0;
    VkRenderingAttachmentInfo da = {0}, sa = {0};
    uint32_t w = UINT32_MAX, h = UINT32_MAX, layers = UINT32_MAX, samples = 1; int ncol = 0, have = 0, ord = 0;
    for (int i = 0; i < S.rt_n; i++) {
        S.cfmt[i] = VK_FORMAT_UNDEFINED;
        ca[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO; ca[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL; ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        if (!S.rt_has_col[i]) continue;
        vkimg_t *im; VkImageView v = vk_tex_view(&S.rt_col[i], S.rt_has_cview[i] ? &S.rt_cview[i] : NULL, 0xff, 0, 1, &im);
        if (!v) continue;
#if defined(DM_OHOS)
        vk_tex_prepare_rt(cb, im);
#else
        vk_tex_prepare(cb, im);
#endif
        uint32_t lv = S.rt_has_cview[i] && S.rt_cview[i].set_levels ? S.rt_cview[i].base_level : 0;
        uint32_t iw = im->w >> lv ? im->w >> lv : 1, ih = im->h >> lv ? im->h >> lv : 1;
        // a block-compressed texture drawn into through an uncompressed view (RGBA32UI over BC3: one texel per 4x4 block, Mario Kart 8 Deluxe compressing its
        // reflection cubemaps on the GPU) is that view's size in blocks: with the texel size the render area was 16 times the attachment, which Vulkan does not allow (the render area must lie within every attachment view)
        { const vkfmt_t *tf = vk_fmt(S.rt_col[i].d.format), *vf = S.rt_has_cview[i] && S.rt_cview[i].set_format ? vk_fmt(S.rt_cview[i].format) : tf;
          if (tf && vf && tf->compressed && !tf->dec && !vf->compressed && tf->bw && tf->bh) { iw = (iw + tf->bw - 1) / tf->bw; ih = (ih + tf->bh - 1) / tf->bh;
              static int said; if (!said++) VKLOG("colour target: block-compressed format %#x drawn through view format %#x: pass in blocks, %ux%u", S.rt_col[i].d.format, S.rt_cview[i].format, iw, ih); } }
        if (iw < w) w = iw; if (ih < h) h = ih; samples = im->samples; have = 1;
        ncol = i + 1;
        // Traditional render passes cannot use aliased attachments in one
        // subpass. Mode 2 removes exact duplicate views without renumbering
        // shader locations. Limit this diagnostic to the traditional path.
        if (g_x_rtdup == 2 && rp_on()) {
            for (int j = 0; j < i; j++) if (ca[j].imageView == v) { P_dup_owner[i] = j; break; }
            if (P_dup_owner[i] >= 0) {
                static int reports; if (reports++ < 8) VKLOG("RT_DUP mode 2: slot %d aliases slot %d view %p; UNUSED", i, P_dup_owner[i], (void *)v);
                continue;
            }
        }
        // Mode 3: drop any slot whose IMAGE already backs an earlier slot, even through a different layer view (BOTW's fog history array bound as
        // MRT2 layer0 + MRT3 layer1). Tests whether aliased attachments in one pass corrupt the Maleoon tile store for the other targets too.
        if (g_x_rtdup == 3) {
            int dup = 0; for (int j = 0; j < i; j++) if (P_att[j].im == im) { dup = 1; break; }
            if (dup) { static int reports3; if (reports3++ < 8) VKLOG("RT_DUP mode 3: slot %d repeats an earlier slot's image; UNUSED", i); continue; }
        }
        // Mode 6/7 (superseded diagnostics): drop dup-image slots like mode 3 and restore the dropped slot's layer by copying the owner's layer after the pass.
        // The copy removes the rectangles but ghosts (the fog shader writes DIFFERENT data per history layer); mode 8 re-renders the slot instead and is the fix.
        if (g_x_rtdup == 6 || g_x_rtdup == 7 || g_x_rtdup == 8) {
            if (g_x_rtdup == 8 && (dup_omit >> i & 1)) {
                int owner = -1;
                for (int j = 0; j < S.rt_n && j < 8; j++)
                    if (!(dup_omit >> j & 1) && rt_cur_slot_same(i, j)) { owner = j; break; }
                if (owner >= 0) {
                    if (rt_cur_slot_same_fmt(i, owner)) P_dup_owner[i] = owner;
                    S.dup_omit |= (uint8_t)(1u << i);
                    static int r8d; if (r8d++ < 8) VKLOG("RT_DUP mode 8: slot %d aliases slot %d's exact subresource (fmt %s); UNUSED", i, owner, P_dup_owner[i] >= 0 ? "same" : "diff");
                    continue;
                }
            }
            int owner = -1; for (int j = 0; j < i; j++) if (P_att[j].im == im && ca[j].imageView) { owner = j; break; }
            if (owner >= 0) {
                uint32_t sly = S.rt_has_cview[owner] && S.rt_cview[owner].set_layers ? S.rt_cview[owner].min_layer : 0;
                uint32_t dly = S.rt_has_cview[i] && S.rt_cview[i].set_layers ? S.rt_cview[i].min_layer : 0;
                uint32_t slv = S.rt_has_cview[owner] && S.rt_cview[owner].set_levels ? S.rt_cview[owner].base_level : 0;
                uint32_t dlv = S.rt_has_cview[i] && S.rt_cview[i].set_levels ? S.rt_cview[i].base_level : 0;
                if (g_x_rtdup == 8) {
                    if (im->layers == 2 && sly != dly) {
                        P_sp_owe = 1; P_sp_slot = i; P_sp_capture = 1; P_nsp = 0;
                        static int r8; if (r8++ < 8) VKLOG("RT_DUP mode 8: slot %d repeats slot %d's image; dropped, re-rendered in a second pass", i, owner);
                        continue;
                    }
                    // Fallback for distinct serials backing the same vkimg_t subresource.
                    if (sly == dly && slv == dlv) {
                        if (rt_cur_slot_same_fmt(i, owner)) P_dup_owner[i] = owner;
                        S.dup_omit |= (uint8_t)(1u << i);
                        static int r8f; if (r8f++ < 8) VKLOG("RT_DUP mode 8: slot %d aliases slot %d's exact image subresource (ly %u lv %u); UNUSED", i, owner, dly, dlv);
                        continue;
                    }
                } else if (g_x_rtdup == 6) {
                    if (sly != dly && P_ndupcopy < 8) {
                        P_dupcopy[P_ndupcopy].im = im; P_dupcopy[P_ndupcopy].src_ly = sly; P_dupcopy[P_ndupcopy].dst_ly = dly; P_dupcopy[P_ndupcopy].w = iw; P_dupcopy[P_ndupcopy].h = ih; P_ndupcopy++;
                        static int r6; if (r6++ < 8) VKLOG("RT_DUP mode 6: slot %d repeats slot %d's image; layer %u copied from layer %u after the pass", i, owner, dly, sly);
                    } else { static int r6b; if (r6b++ < 8) VKLOG("RT_DUP mode 6: slot %d repeats slot %d's image (same layer %u); UNUSED", i, owner, dly); }
                    continue;
                }
            }
        }
        // Mode 4: drop the last colour slot, aliased or not: separates "six attachments corrupt the tile store" from "the alias corrupts it".
        if (g_x_rtdup == 4 && i == S.rt_n - 1) { static int reports4; if (reports4++ < 8) VKLOG("RT_DUP mode 4: last colour slot %d UNUSED", i); continue; }
        // Mode 5: drop the second-to-last colour slot (neither aliased nor sampled): isolates the attachment-count hypothesis.
        if (g_x_rtdup == 5 && i == S.rt_n - 2) { static int reports5; if (reports5++ < 8) VKLOG("RT_DUP mode 5: colour slot %d UNUSED", i); continue; }
        VkImageView use_v = v; vkimg_t *use_im = im; uint32_t use_fmt = vk_view_fmt;
        if ((g_x_rtalias || g_x_rtmaxcol) && g_x_rtdup != 8) {
            int owner = -1; for (int j = 0; j < i; j++) if (P_att[j].im == im && ca[j].imageView) { owner = j; break; }
            int force = g_x_rtmaxcol && ord >= g_x_rtmaxcol;
            if ((owner >= 0 || force) && P_nalias < 8) {
                uint32_t nly = vk_view_layers ? vk_view_layers : 1; vkimg_t *sim; VkImage si;
                VkFormat sfmt = g_x_rtaliasfmt ? (VkFormat)g_x_rtaliasfmt : (VkFormat)vk_view_fmt;
                VkImageView sv = alias_scratch(i, cb, sfmt, iw, ih, nly, &sim, &si);
                if (sv) {
                    uint32_t ly0 = S.rt_has_cview[i] && S.rt_cview[i].set_layers ? S.rt_cview[i].min_layer : 0;
                    P_alias[P_nalias].dst = im; P_alias[P_nalias].src = si; P_alias[P_nalias].ly = ly0; P_alias[P_nalias].nly = nly; P_alias[P_nalias].w = iw; P_alias[P_nalias].h = ih; P_alias[P_nalias].fmt = (uint32_t)sfmt; P_nalias++;
                    use_v = sv; use_im = sim; use_fmt = (uint32_t)sfmt;
                    static int reportsA; if (force) VKLOG("RT_MAXCOL: slot %d (ordinal %d) via scratch fmt %u + copy-back", i, ord, (unsigned)sfmt);
                    else if (owner != 0 || reportsA++ < 64) VKLOG("RT_ALIAS: slot %d shares slot %d's image (layer %u); scratch fmt %u%s", i, owner, ly0, (unsigned)sfmt, sfmt == (VkFormat)vk_view_fmt ? " + copy-back" : " + blit-back");
                }
            }
        }
        ca[i].imageView = use_v; S.cfmt[i] = use_fmt; P_att[i].im = use_im; P_att[i].oim = im;   // (the view's format: a render pass's attachment and its pipelines take it)
        ord++;
        // Legacy mode 1 changes only dynamic-rendering store operations.
        // rp_get hardcodes STORE, so mode 1 is not a traditional-render-pass
        // duplicate-attachment test. Mode 2 above tests actual UNUSED slots.
        if (g_x_rtdup == 1) for (int j = 0; j < i; j++) if (P_att[j].im == im) {
            ca[i].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            static int said; if (!said++) VKLOG("colour slot %d repeats slot %d: its store is dropped", i, j);
            break; }
        P_att[i].fmt = vk_view_fmt; P_att[i].layers = vk_view_layers ? vk_view_layers : 1; P_att[i].w = iw; P_att[i].h = ih;
        if (P_att[i].layers < layers) layers = P_att[i].layers;
    }
    S.dfmt = VK_FORMAT_UNDEFINED; S.daspect = 0;
    if (S.rt_has_dep) {
        vkimg_t *im; VkImageView v = vk_tex_view(&S.rt_dep, S.rt_has_dview ? &S.rt_dview : NULL, 0xff, 0, 1, &im);
        if (v) {
            vk_tex_prepare(cb, im);
            uint32_t lv = S.rt_has_dview && S.rt_dview.set_levels ? S.rt_dview.base_level : 0;
            uint32_t iw = im->w >> lv ? im->w >> lv : 1, ih = im->h >> lv ? im->h >> lv : 1;
            if (iw < w) w = iw; if (ih < h) h = ih; samples = im->samples; have = 1;
            da = (VkRenderingAttachmentInfo){VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, NULL, v, VK_IMAGE_LAYOUT_GENERAL, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED, VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE};
            S.dfmt = im->fmt; S.daspect = im->aspect; P_att[8].im = im; P_att[8].fmt = vk_view_fmt; P_att[8].layers = vk_view_layers ? vk_view_layers : 1; P_att[8].w = iw; P_att[8].h = ih;
            if (P_att[8].layers < layers) layers = P_att[8].layers;
            if (im->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) sa = da;
        }
    }
#if defined(DM_OHOS)
    // Attachment-less render pass (e.g. FFT's uirender.tec UI composite draws that write the window texture via storage images):
    // the render area is the viewport (clip space maps onto it, so no fragment lands outside it). The game's scissor may be far
    // larger (FFT's UI composite passes: viewport 0 0 1280 720, scissor 0 0 2048 2048): taking the larger made each of the
    // battle's ~100 UI layers a 2048x2048 render pass instead of 1280x720. Scissor only when there is no usable viewport.
    if (!have) {
        uint32_t vw = 0, vh = 0;
        if (S.vp[0][2] > 0.0f && S.vp[0][3] > 0.0f) {
            float x1 = S.vp[0][0] + S.vp[0][2], y1 = S.vp[0][1] + S.vp[0][3];
            if (x1 > 0.0f && y1 > 0.0f) { vw = (uint32_t)(x1 + 0.5f); vh = (uint32_t)(y1 + 0.5f); }
        }
        if ((!vw || !vh) && S.sc_set && S.sc.w > 0 && S.sc.h > 0) {
            vw = (uint32_t)((S.sc.x > 0 ? S.sc.x : 0) + S.sc.w);
            vh = (uint32_t)((S.sc.y > 0 ? S.sc.y : 0) + S.sc.h);
        }
        if (vw > V.props.limits.maxFramebufferWidth) vw = V.props.limits.maxFramebufferWidth;
        if (vh > V.props.limits.maxFramebufferHeight) vh = V.props.limits.maxFramebufferHeight;
        if (vw && vh) {
            w = vw; h = vh; layers = 1; samples = 1; ncol = 0; have = 1;
            static int n_noatt;
            if (n_noatt++ < 4) VKLOG("attachment-less pass %ux%u (storage-image / side-effect draws)", w, h);
        }
    }
#endif
    if (!have) { VKRED_ONCE(30, "draw with no usable render target: skipped"); return 0; }
    // The cut (DM_VK_CB_DRAWS): only before a pass whose depth attachment no earlier pass of this submission drew with. Adreno keeps a low-resolution copy of a depth
    // attachment (LRZ) that it trusts within a command buffer; a pass that goes on with a depth buffer begun in an earlier command buffer had whole 8x8 blocks of its
    // nearest objects rejected in some frames (NEO: bushes, trees and the phone booth near the camera flickered light blue). DM_VK_X_CUTANY=1 cuts before any pass.
    // The rule looks only at the pass at the cut: a later pass may still go on with a depth buffer drawn before it. Hades II cuts before its depth-less passes and then
    // goes on with the 1280x720 D24S8 of the passes before the cut: its lights went out for single frames while Melinoe walked near them (one-frame dark spikes in
    // 6-23 of 600 recorded frames; 0 with DM_VK_CB_DRAWS=0, also 2-15 with the parts submitted together, 135 without the LRZ touches). Such a pass first gets a texel of its
    // depth written back (lrz_touch), the transfer write that made Adreno drop a stale LRZ for Xenoblade Chronicles 3 (DM_VK_LRZ_TOUCH=0 leaves it out)
    static uint64_t g_cuts; int cut_touch = 0;
    vkimg_t *dim = NULL; if (da.imageView) vk_tex_view(&S.rt_dep, S.rt_has_dview ? &S.rt_dview : NULL, 0xff, 0, 1, &dim);
    if (psplit || (g_x_cbdraws > 0 && g_cb_draws >= g_x_cbdraws && (!dim || dim->depth_sub != g_set_epoch || g_x_cutany))) {   // (a pass split: prepare_draw checked the depth rule and the part budget)
        void vk_cmd_split(void); if (g_x_landcut) vk_ubd_land(vk_cmd());
        if (psplit) vk_cmd_split(); else if (g_ord_parts < 15) { vk_cmd_split(); g_ord_parts++; }   // ordinary cuts as before MAIN_CBS 32 (refused past 15; g_cuts still counts, as it did)
        g_cb_draws = 0; cb = vk_cmd(); g_cuts++;   // no pass is open here; deferred uniform updates stay deferred (draws read their shadows)
    }
    if (dim) { cut_touch = g_lrz_touch && dim->depth_sub == g_set_epoch && dim->depth_cut != g_cuts; dim->depth_sub = g_set_epoch; dim->depth_cut = g_cuts; }
    { static int n; uint32_t cs[9] = {0}; int any = 0, mis = 0; uint32_t s0 = 0;   // multisampled passes: every attachment's sample count (they must agree)
      for (int i = 0; i < ncol; i++) if (ca[i].imageView) { vkimg_t *im2; vk_tex_view(&S.rt_col[i], S.rt_has_cview[i] ? &S.rt_cview[i] : NULL, 0xff, 0, 1, &im2); cs[i] = im2 ? im2->samples : 0; if (cs[i] > 1) any = 1; if (!s0) s0 = cs[i]; else if (cs[i] != s0) mis = 1; }
      if (da.imageView) { vkimg_t *im2; vk_tex_view(&S.rt_dep, S.rt_has_dview ? &S.rt_dview : NULL, 0xff, 0, 1, &im2); cs[8] = im2 ? im2->samples : 0; if (cs[8] > 1) any = 1; if (s0 && cs[8] != s0) mis = 1; }
      if ((any || mis) && n < 10) { n++; VKLOG("pass %ux%u samples: colour %u %u %u %u, depth %u%s", w, h, cs[0], cs[1], cs[2], cs[3], cs[8], mis ? " MISMATCH" : ""); } }
    if (!g_x_nobar && (!vk_bar_clean || g_x_nobarclean)) vk_img_barrier_all(cb);   // r8fix14: 紧跟 OP_BARRIER/copy/clear 的收尾全屏障时跳过重复屏障（DM_VK_X_NOBARCLEAN=1 关掉此优化）
    vk_bar_clean = 0;
    if (cut_touch) lrz_touch(dim, 1);   // (after the barrier: the earlier command buffer's depth writes come first)
    if (g_x_depth) { da.loadOp = sa.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; da.storeOp = sa.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE; }
    if (g_x_color) for (int i = 0; i < ncol; i++) ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    P_da = da; P_sa = sa; P_cleared = 0;
    P_ri = (VkRenderingInfo){VK_STRUCTURE_TYPE_RENDERING_INFO, NULL, 0, {{0, 0}, {w, h}}, layers, 0, (uint32_t)ncol, ncol ? P_ca : NULL,
                             (S.daspect & VK_IMAGE_ASPECT_DEPTH_BIT) ? &P_da : NULL, (S.daspect & VK_IMAGE_ASPECT_STENCIL_BIT) ? &P_sa : NULL};
    if (g_x_layer3d && layers > 1 && ncol == 1 && !S.rt_has_dep && P_att[0].im && P_att[0].im->d > 1 && P_att[0].im->layers == 1 && S.rt_has_cview[0]) {
        g_lyr_cap = 1; g_lyr_n = 0; g_lyr_need = (int)layers;
        static int nl; if (nl++ < 6) VKLOG("3D target pass %ux%u: colour target %ux%ux%u, layerCount %u: will replay per slice", w, h, P_att[0].im->w, P_att[0].im->h, P_att[0].im->d, layers);
    }
    S.pass_open = 2; S.pass_w = w; S.pass_h = h; S.samples = samples; S.ncol = ncol; S.bound_pipe = VK_NULL_HANDLE;
    return 1;
}
static VkRect2D scissor_rect(void) {
    int32_t x = 0, y = 0; int64_t x1 = S.pass_w, y1 = S.pass_h;
    if (S.sc_set) {
        int64_t sx = S.sc.x, sy = S.sc.y, sx1 = (int64_t)S.sc.x + S.sc.w, sy1 = (int64_t)S.sc.y + S.sc.h;
        if (g_lower_left && !g_flipy) { int64_t t = (int64_t)S.pass_h - sy1; sy1 = (int64_t)S.pass_h - sy; sy = t; }
        if (sx > x) x = (int32_t)sx; if (sy > y) y = (int32_t)sy; if (sx1 < x1) x1 = sx1; if (sy1 < y1) y1 = sy1;
    }
    if (x1 < x) x1 = x; if (y1 < y) y1 = y;
    return (VkRect2D){{x, y}, {(uint32_t)(x1 - x), (uint32_t)(y1 - y)}};
}
// A clear of some channels / MRT slot (NVN's ClearColor mask): vkCmdClearAttachments writes every channel, so it is a draw of dm/gfx/vk/shaders/maskclear.* with the mask as
// the colour write mask, cut to the clear's rectangle by the scissor. Supports MRT slots 0..7 and float / uint / int attachments (matching clear.metal).
#include "maskclear_vert.spv.h"
#include "maskclear_frag.spv.h"
#include "maskclear_u_frag.spv.h"
#include "maskclear_i_frag.spv.h"
typedef struct { uint32_t ncol, cfmt[8], dfmt, samples, mask, idx, kind; } mckey;
static struct { VkPipelineLayout pl; VkShaderModule vs, fs[3]; int bad; mckey k[64]; VkPipeline p[64]; int n; } g_mc;
static VkPipeline mc_pipeline(uint32_t idx, uint32_t kind, uint32_t mask) {
    if (idx >= 8 || kind >= 3) return VK_NULL_HANDLE;
    mckey k; memset(&k, 0, sizeof k); k.ncol = (uint32_t)S.ncol; for (int i = 0; i < S.ncol && i < 8; i++) k.cfmt[i] = (uint32_t)S.cfmt[i];
    k.dfmt = (uint32_t)S.dfmt; k.samples = S.samples ? S.samples : 1; k.mask = mask; k.idx = idx; k.kind = kind;
    for (int i = 0; i < g_mc.n; i++) if (!memcmp(&g_mc.k[i], &k, sizeof k)) return g_mc.p[i];
    if (g_mc.bad || g_mc.n == 64) return VK_NULL_HANDLE;
    if (!g_mc.pl) {
        VkPushConstantRange pr = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 20};
        VkPipelineLayoutCreateInfo li = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 0, NULL, 1, &pr};
        VkShaderModuleCreateInfo vi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof maskclear_vert_spv, maskclear_vert_spv};
        VkShaderModuleCreateInfo fi0 = vi; fi0.codeSize = sizeof maskclear_frag_spv; fi0.pCode = maskclear_frag_spv;
        VkShaderModuleCreateInfo fi1 = vi; fi1.codeSize = sizeof maskclear_u_frag_spv; fi1.pCode = maskclear_u_frag_spv;
        VkShaderModuleCreateInfo fi2 = vi; fi2.codeSize = sizeof maskclear_i_frag_spv; fi2.pCode = maskclear_i_frag_spv;
        if (vkCreatePipelineLayout(V.dev, &li, NULL, &g_mc.pl) || vkCreateShaderModule(V.dev, &vi, NULL, &g_mc.vs) ||
            vkCreateShaderModule(V.dev, &fi0, NULL, &g_mc.fs[0]) || vkCreateShaderModule(V.dev, &fi1, NULL, &g_mc.fs[1]) ||
            vkCreateShaderModule(V.dev, &fi2, NULL, &g_mc.fs[2])) { g_mc.bad = 1; return VK_NULL_HANDLE; }
    }
    VkPipelineShaderStageCreateInfo ss[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, g_mc.vs, "main", NULL},
                                             {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, g_mc.fs[kind], "main", NULL}};
    VkPipelineVertexInputStateCreateInfo vin = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, 0};
    VkPipelineViewportStateCreateInfo vs = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, NULL, 1, NULL};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, NULL, 0, 0, 0, VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE, VK_FRONT_FACE_COUNTER_CLOCKWISE, 0, 0, 0, 0, 1.0f};
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0, (VkSampleCountFlagBits)k.samples, 0, 0, NULL, 0, 0};
    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba[8]; memset(cba, 0, sizeof cba);
    if (idx < k.ncol) cba[idx].colorWriteMask = vk_col_write_mask(k.cfmt[idx], mask);   // NVN's mask bits R G B A are Vulkan's; RGB9E5Float requires whole or none
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, 0, 0, k.ncol, cba, {0, 0, 0, 0}};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, 2, dyn};
    VkFormat cf[8]; for (uint32_t i = 0; i < k.ncol; i++) cf[i] = (VkFormat)k.cfmt[i];
    VkFormat df = (VkFormat)k.dfmt; int has_stencil = df == VK_FORMAT_D24_UNORM_S8_UINT || df == VK_FORMAT_D32_SFLOAT_S8_UINT || df == VK_FORMAT_S8_UINT;
    VkPipelineRenderingCreateInfo rci = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, NULL, 0, k.ncol, cf, df == VK_FORMAT_S8_UINT ? VK_FORMAT_UNDEFINED : df, has_stencil ? df : VK_FORMAT_UNDEFINED};
    VkRenderPass prp = rp_on() ? rp_compat(k.ncol, k.cfmt, k.dfmt, k.samples) : VK_NULL_HANDLE;
    VkGraphicsPipelineCreateInfo ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, prp ? NULL : &rci, 0, 2, ss, &vin, &ia, NULL, &vs, &rs, &ms, &ds, &cb, &dy, g_mc.pl, prp, 0, VK_NULL_HANDLE, -1};
    VkPipeline p = VK_NULL_HANDLE;
    if ((!prp && !V.has_dynrender) || vkCreateGraphicsPipelines(V.dev, V.pcache, 1, &ci, NULL, &p)) { VKRED_ONCE(32, "masked clear pipeline failed: cleared in full"); p = VK_NULL_HANDLE; }
    g_mc.k[g_mc.n] = k; g_mc.p[g_mc.n++] = p; return p;
}
static int g_bc_stale;
static int clear_masked(const p_clear_color *c, VkRect2D r) {   // 1 = done
    if (c->index < 0 || c->index >= 8 || c->index >= S.ncol) return 0;
    const vkfmt_t *f = vk_fmt(S.rt_col[c->index].d.format);
    uint32_t kind = (f && f->is_sint) ? 2u : (f && f->is_int) ? 1u : 0u;
    VkPipeline p = mc_pipeline((uint32_t)c->index, kind, c->mask); if (!p) return 0;
    if (!pass_commit()) return 1;
    if (g_gd_n) gbuf_defer_flush(vk_cmd());
    static int mc_log;
    if (mc_log++ < 8) VKLOG("clear_masked: idx=%d kind=%u mask=%#x ncol=%d rect=%d,%d %ux%u", c->index, kind, c->mask, S.ncol, r.offset.x, r.offset.y, r.extent.width, r.extent.height);
    VkCommandBuffer cb = vk_cmd();
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p); S.bound_pipe = VK_NULL_HANDLE;
    VkViewport vp = {0, 0, (float)S.pass_w, (float)S.pass_h, 0, 1}; vkCmdSetViewport(cb, 0, 1, &vp); vkCmdSetScissor(cb, 0, 1, &r);
    uint8_t pc[20]; memcpy(pc, c->rgba, 16); memset(pc + 16, 0, 4);
    vkCmdPushConstants(cb, g_mc.pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 20, pc);
    vkCmdDraw(cb, 3, 1, 0, 0);
    img_col_dirty(P_att[c->index].im);
    img_col_dirty(P_att[c->index].oim);
    g_bc_stale = 1;   // the next draw sets its viewport, scissor and bindings again (bc_fresh)
    return 1;
}
static void clear_color(const p_clear_color *c) {
    if (getenv("DM_VK_LOG_CLEAR")) VKLOG("clear: pass %d open %d target %d rgba %.4f %.4f %.4f %.4f mask %#x", g_sub_pass, S.pass_open, c->index, c->rgba[0], c->rgba[1], c->rgba[2], c->rgba[3], c->mask);
    if (!begin_pass()) return;
    p_clear_color redirected;
    if (c->index >= 0 && c->index < 8) {
        if (P_dup_owner[c->index] >= 0) {
            redirected = *c; redirected.index = P_dup_owner[c->index]; c = &redirected;
        } else if (g_x_rtdup == 8 && (S.dup_omit >> c->index & 1)) {
            // Omitted duplicate with a different effective format: flush pending clears and reopen with this slot as owner.
            if (S.pass_open == 2 && P_cleared) (void)pass_commit();
            vk_end_pass();
            uint8_t new_omit = rt_cur_dup_next_omit(rt_cur_dup_omit(S.dup_prefer), (uint8_t)(1u << c->index));
            S.dup_prefer = (uint8_t)~new_omit;
            if (!begin_pass()) return;
        }
    }
    if (c->index < 0 || c->index >= S.ncol || S.cfmt[c->index] == VK_FORMAT_UNDEFINED) return;
#if defined(DM_OHOS)
    if (S.rt_col_hidden & (1u << c->index)) return;
#endif
    if (!c->mask) return;
    if ((c->mask & 0xf) != 0xf) { VkRect2D r = scissor_rect(); if (!r.extent.width || !r.extent.height) return;
        if (clear_masked(c, r)) return; VKRED_ONCE(31, "partial channel clear mask %#x cleared in full", c->mask); }
    VkClearAttachment a = {VK_IMAGE_ASPECT_COLOR_BIT, (uint32_t)c->index, {{{c->rgba[0], c->rgba[1], c->rgba[2], c->rgba[3]}}}};
    const vkfmt_t *f = vk_fmt(S.rt_col[c->index].d.format);
    if (f && f->is_int) for (int i = 0; i < 4; i++) { if (f->is_sint) a.clearValue.color.int32[i] = (int32_t)c->rgba[i]; else a.clearValue.color.uint32[i] = c->rgba[i] > 0 ? (uint32_t)c->rgba[i] : 0; }
    VkClearRect r = {scissor_rect(), 0, 1};
    vkimg_t *cim = P_att[c->index].im;
    if ((c->mask & 0xf) == 0xf && cim && cim == P_att[c->index].oim && cim->levels == 1 && cim->layers == 1 && pass_whole(r.rect)) {
        if (S.pass_open == 2 && P_ca[c->index].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR && col_clear_bits_eq(&a.clearValue.color, P_ca[c->index].clearValue.color.uint32)) return;
        if (cim->col_clean_valid && col_clear_bits_eq(&a.clearValue.color, cim->col_clean_val) && P_ca[c->index].loadOp != VK_ATTACHMENT_LOAD_OP_CLEAR) return;
    }
    if (S.pass_open == 2 && (c->mask & 0xf) == 0xf && pass_whole(r.rect)) {   // the whole attachment before any draw: its load op
#if defined(DM_OHOS)
        // Maleoon 910 (0x19e5) ignores clearValue.a (zeros alpha) when ClearColor(rgba) is folded into
        // VkRenderPass loadOp=CLEAR on RGBA16F (and/or non-zero alpha clears), both on 0-draw passes and
        // passes with draws — wiping Super Mario Odyssey's half-res fog transmittance (alpha=1.0 -> 0.0)
        // and causing the subsequent composite (dst * srcAlpha) to black out Cap Kingdom.
        // Use vkCmdClearColorImage directly before pass_commit() so loadOp stays LOAD with exact RGBA.
        if (V.props.vendorID == 0x19e5u && P_att[c->index].im &&
            P_att[c->index].im->aspect == VK_IMAGE_ASPECT_COLOR_BIT &&
            P_att[c->index].im->samples <= 1 &&
            (P_att[c->index].im->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) &&
            S.cfmt[c->index] == VK_FORMAT_R16G16B16A16_SFLOAT && c->rgba[3] != 0.0f) {
            vkimg_t *im = P_att[c->index].im;
            VkCommandBuffer cb = vk_cmd();
            const view_t *cv = S.rt_has_cview[c->index] ? &S.rt_cview[c->index] : NULL;
            uint32_t lv = cv && cv->set_levels ? cv->base_level : 0;
            uint32_t ly = cv && cv->set_layers ? cv->min_layer : 0;
            uint32_t nly = P_att[c->index].layers ? P_att[c->index].layers : 1;
            if (lv >= im->levels) lv = 0;
            if (ly >= im->layers) ly = 0;
            if (ly + nly > im->layers) nly = im->layers - ly;
            VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, lv, 1, ly, nly};
            vk_img_barrier_all(cb);
            vkCmdClearColorImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, &a.clearValue.color, 1, &rg);
            vk_img_barrier_all(cb);
            if (im == P_att[c->index].oim && im->levels == 1 && im->layers == 1) {
                im->col_clean_valid = 1;
                memcpy(im->col_clean_val, a.clearValue.color.uint32, 16);
            } else {
                img_col_dirty(im);
            }
            return;
        }
#endif
        P_ca[c->index].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; P_ca[c->index].clearValue.color = a.clearValue.color; P_cleared = 1; g_vkst.folded++; return;
    }
    if (!pass_commit()) return;
    if (r.rect.extent.width && r.rect.extent.height) {
        if (g_gd_n) gbuf_defer_flush(vk_cmd());
        vkCmdClearAttachments(vk_cmd(), 1, &a, 1, &r);
        if (cim && cim == P_att[c->index].oim && cim->levels == 1 && cim->layers == 1 && (c->mask & 0xf) == 0xf && pass_whole(r.rect)) {
            cim->col_clean_valid = 1;
            memcpy(cim->col_clean_val, a.clearValue.color.uint32, 16);
        } else {
            img_col_dirty(cim);
            img_col_dirty(P_att[c->index].oim);
        }
    }
}
static void clear_ds(const p_clear_ds *c) {
#if defined(DM_OHOS)
    if (S.rt_depth_hidden) return;
#endif
    if (!begin_pass() || !S.daspect) return;
    VkImageAspectFlags as = (c->depth_mask ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (c->stencil_mask && (S.daspect & VK_IMAGE_ASPECT_STENCIL_BIT) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
    as &= S.daspect; if (!as) return;
    vkimg_t *dim = P_att[8].im;
    if (dim && dim->levels == 1 && dim->layers == 1) {
        if ((as & VK_IMAGE_ASPECT_DEPTH_BIT) &&
            ((S.pass_open == 2 && P_da.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR && P_da.clearValue.depthStencil.depth == c->depth) ||
             ((dim->ds_clean_mask & 1u) && dim->ds_clean_d == c->depth && P_da.loadOp != VK_ATTACHMENT_LOAD_OP_CLEAR)))
            as &= ~VK_IMAGE_ASPECT_DEPTH_BIT;
        if ((as & VK_IMAGE_ASPECT_STENCIL_BIT) && (c->stencil_mask & 0xff) == 0xff &&
            ((S.pass_open == 2 && P_sa.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR && P_sa.clearValue.depthStencil.stencil == (uint32_t)c->stencil) ||
             ((dim->ds_clean_mask & 2u) && dim->ds_clean_s == (uint32_t)c->stencil && P_sa.loadOp != VK_ATTACHMENT_LOAD_OP_CLEAR)))
            as &= ~VK_IMAGE_ASPECT_STENCIL_BIT;
        if (!as) return;
    }
    VkClearAttachment a = {as, 0, {.depthStencil = {c->depth, (uint32_t)c->stencil}}};
    VkClearRect r = {scissor_rect(), 0, 1};
    if (S.pass_open == 2 && pass_whole(r.rect) && (!(as & VK_IMAGE_ASPECT_STENCIL_BIT) || (c->stencil_mask & 0xff) == 0xff)) {   // into the load ops
        if (as & VK_IMAGE_ASPECT_DEPTH_BIT) { P_da.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; P_da.clearValue.depthStencil = a.clearValue.depthStencil; }
        if (as & VK_IMAGE_ASPECT_STENCIL_BIT) { P_sa.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; P_sa.clearValue.depthStencil = a.clearValue.depthStencil; }
        P_cleared = 1; g_vkst.folded++; return;
    }
    if (!pass_commit()) return;
    if (r.rect.extent.width && r.rect.extent.height) {
        if (g_gd_n) gbuf_defer_flush(vk_cmd());
        vkCmdClearAttachments(vk_cmd(), 1, &a, 1, &r);
        if (dim && dim->levels == 1 && dim->layers == 1) {
            if (pass_whole(r.rect)) {
                if (as & VK_IMAGE_ASPECT_DEPTH_BIT) { dim->ds_clean_mask |= 1u; dim->ds_clean_d = c->depth; }
                if ((as & VK_IMAGE_ASPECT_STENCIL_BIT) && (c->stencil_mask & 0xff) == 0xff) { dim->ds_clean_mask |= 2u; dim->ds_clean_s = (uint32_t)c->stencil; }
            } else {
                if (as & VK_IMAGE_ASPECT_DEPTH_BIT) dim->ds_clean_mask &= ~1u;
                if (as & VK_IMAGE_ASPECT_STENCIL_BIT) dim->ds_clean_mask &= ~2u;
            }
        }
    }
}

// ---------------- formats and enums ----------------
static VkFormat vertex_format(int f, int want_int, int want_sint) {
    static const uint16_t rgb[] = {VK_FORMAT_R8G8B8_UNORM, VK_FORMAT_R8G8B8_SNORM, VK_FORMAT_R8G8B8_UINT, VK_FORMAT_R8G8B8_SINT, VK_FORMAT_R16G16B16_SFLOAT, VK_FORMAT_R16G16B16_UNORM,
        VK_FORMAT_R16G16B16_SNORM, VK_FORMAT_R16G16B16_UINT, VK_FORMAT_R16G16B16_SINT, VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32_UINT, VK_FORMAT_R32G32B32_SINT};
    static const uint16_t rgb_scaled[] = {VK_FORMAT_R8G8B8_USCALED, VK_FORMAT_R8G8B8_SSCALED, VK_FORMAT_R16G16B16_USCALED, VK_FORMAT_R16G16B16_SSCALED, VK_FORMAT_R32G32B32_UINT, VK_FORMAT_R32G32B32_SINT};
    VkFormat v;
    if (f >= 0x19 && f <= 0x24) v = (VkFormat)rgb[f - 0x19];
    else if (f >= 0x5D && f <= 0x62) v = (VkFormat)rgb_scaled[f - 0x5D];
    else { const vkfmt_t *e = vk_fmt(f); v = e ? e->vk : VK_FORMAT_UNDEFINED; }
    static uint8_t checked[0x100];   // a format the device cannot read as a vertex attribute gives undefined values: named once
    if (v != VK_FORMAT_UNDEFINED && f > 0 && f < 0x100 && !checked[f]) { checked[f] = 1; VkFormatProperties fp; vkGetPhysicalDeviceFormatProperties(V.pd, v, &fp);
        if (!(fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT)) VKLOG("[RED] vertex attribute format %#x (vk %d): the device cannot read it as a vertex attribute", f, v); }
    if (want_int) {   // the shader declared an integer input: the attribute must be an integer format of the same layout
        switch (v) {
        case VK_FORMAT_R32_SFLOAT: return want_sint ? VK_FORMAT_R32_SINT : VK_FORMAT_R32_UINT;
        case VK_FORMAT_R32G32_SFLOAT: return want_sint ? VK_FORMAT_R32G32_SINT : VK_FORMAT_R32G32_UINT;
        case VK_FORMAT_R32G32B32_SFLOAT: return want_sint ? VK_FORMAT_R32G32B32_SINT : VK_FORMAT_R32G32B32_UINT;
        case VK_FORMAT_R32G32B32A32_SFLOAT: return want_sint ? VK_FORMAT_R32G32B32A32_SINT : VK_FORMAT_R32G32B32A32_UINT;
        case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_USCALED: return want_sint ? VK_FORMAT_R8G8B8A8_SINT : VK_FORMAT_R8G8B8A8_UINT;
        case VK_FORMAT_R16G16_UNORM: case VK_FORMAT_R16G16_USCALED: return want_sint ? VK_FORMAT_R16G16_SINT : VK_FORMAT_R16G16_UINT;
        case VK_FORMAT_R16G16B16A16_UNORM: case VK_FORMAT_R16G16B16A16_USCALED: return want_sint ? VK_FORMAT_R16G16B16A16_SINT : VK_FORMAT_R16G16B16A16_UINT;
        default: return v;
        }
    }
    return v;
}
static const VkBlendFactor BF[0x65] = {
    [1] = VK_BLEND_FACTOR_ZERO, [2] = VK_BLEND_FACTOR_ONE, [3] = VK_BLEND_FACTOR_SRC_COLOR, [4] = VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR, [5] = VK_BLEND_FACTOR_SRC_ALPHA,
    [6] = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, [7] = VK_BLEND_FACTOR_DST_ALPHA, [8] = VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, [9] = VK_BLEND_FACTOR_DST_COLOR,
    [10] = VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR, [11] = VK_BLEND_FACTOR_SRC_ALPHA_SATURATE, [0x10] = VK_BLEND_FACTOR_SRC1_COLOR, [0x11] = VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR,
    [0x12] = VK_BLEND_FACTOR_SRC1_ALPHA, [0x13] = VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA, [0x61] = VK_BLEND_FACTOR_CONSTANT_COLOR, [0x62] = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR,
    [0x63] = VK_BLEND_FACTOR_CONSTANT_ALPHA, [0x64] = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA};
static VkBlendFactor bfac(unsigned f) { return f < 0x65 && (f == 1 || BF[f]) ? BF[f] : VK_BLEND_FACTOR_ONE; }
static VkBlendOp bop(unsigned e) { return e >= 1 && e <= 5 ? (VkBlendOp)(e - 1) : VK_BLEND_OP_ADD; }
static VkCompareOp cmpop(unsigned f) { return f >= 1 && f <= 8 ? (VkCompareOp)(f - 1) : VK_COMPARE_OP_ALWAYS; }
static VkStencilOp sop(unsigned o) { return o >= 1 && o <= 8 ? (VkStencilOp)(o - 1) : VK_STENCIL_OP_KEEP; }
static VkPrimitiveTopology topo(int p) {
    switch (p) { case 0: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST; case 1: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST; case 2: case 3: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
                 case 5: case 8: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; case 6: case 9: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
                 case 0xA: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY; case 0xB: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY;
                 case 0xC: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY; case 0xD: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY; case 0xE: return VK_PRIMITIVE_TOPOLOGY_PATCH_LIST;
                 default: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; }
}

// ---------------- programs and pipelines ----------------
static uint64_t key64(const uint8_t k[8]) { uint64_t v = 0; for (int i = 0; i < 8; i++) v = v << 8 | k[i]; return v; }
// DM_NVN_SHDUMP (debugging; hle_nvn.c then keeps each program's control sections): a shader missing from the bundle is written to <files>/shader_<key>.bin as its 0x880-byte
// control section followed by its code area (control +0x704 bytes), so it can be looked for in the game files (Xenoblade Chronicles 3's title had one such program)
static void shader_dump(const prog_t *p, unsigned i, uint64_t kk) {
    static int on = -1; if (on < 0) on = getenv("DM_NVN_SHDUMP") != NULL;
    if (!on || i >= p->nstage || !p->sd[i].control || !p->sd[i].data) return;
    uint32_t ncode; memcpy(&ncode, (const uint8_t *)p->sd[i].control + 0x704, 4);
    const char *dir = getenv("DM_ROOT"); char path[1024]; snprintf(path, sizeof path, "%s/shader_%016llx.bin", dir ? dir : ".", (unsigned long long)kk);
    FILE *f = fopen(path, "wb"); if (!f) return;
    fwrite(p->sd[i].control, 1, 0x880, f); if (ncode < (1u << 24)) fwrite((const void *)(uintptr_t)p->sd[i].data, 1, ncode, f); fclose(f);
    VKLOG("shader %016llx written to %s", (unsigned long long)kk, path);
}
static void bind_program(const p_bind_program *bp) {
    // NVN binds by stage mask (vertex 1, fragment 2, geometry 4, tessellation 8 / 0x10, compute 0x20): only the masked stages change, so a game that keeps
    // its vertex and fragment shaders in programs of their own (NEO, AI: THE SOMNIUM FILES) binds them one after the other and draws with both.
    // prog_key's index is the position in the program's shader array (as the game passed them to SetShaders), not the stage: the stage is the bundle's.
    int vk_shader_stage(uint64_t key);
    uint32_t mask = bp->stages ? (uint32_t)bp->stages & 0x3f : 0x3f;
    for (int st = 0; st < 6; st++) if (mask >> st & 1) S.sh[st] = NULL;
    S.prog = bp->prog;
    { static int dbg_n; if (dbg_n < 12) { dbg_n++; const prog_t *pp = bp->prog;   // TEMP DIAG: black-screen triage
        if (!pp) VKLOG("[dbg] bind_program prog=NULL stages=%#x", bp->stages);
        else { uint8_t k0[8]; int ok0 = prog_key(pp, 0, k0); uint64_t kk0 = ok0 ? key64(k0) : 0;
            VKLOG("[dbg] bind_program prog=%p stages=%#x magic=%#x nstage=%u serial=%llu ctl0=%p data0=%#llx ok0=%d key0=%016llx stage0=%d",
                (void *)pp, bp->stages, pp->magic, pp->nstage, (unsigned long long)pp->serial,
                pp->sd[0].control, (unsigned long long)pp->sd[0].data, ok0, (unsigned long long)kk0, kk0 ? vk_shader_stage(kk0) : -2);
        } } }
    if (S.prog) for (unsigned i = 0; i < 6; i++) {
        uint8_t k[8]; if (!prog_key(S.prog, i, k)) break;
        uint64_t kk = key64(k); int st = kk ? vk_shader_stage(kk) : -1;
        if (kk && st < 0) {   // the draw or dispatch is skipped. Logged once per shader (the first 16 binds were 4 shaders of Xenoblade Chronicles 3 over and over, which hid others)
            static uint64_t seen[256]; static int nseen; int known = 0; for (int j = 0; j < nseen; j++) if (seen[j] == kk) { known = 1; break; }
            if (!known && nseen < 256) { seen[nseen++] = kk; void vk_shader_missing(uint64_t key); vk_shader_missing(kk); shader_dump(S.prog, i, kk); } }
        if (st < 0 || st > 5 || !(mask >> st & 1)) continue;
        S.sh[st] = vk_shader(kk, st);
    }
    S.prog_ok = S.sh[0] || S.sh[5];   // a vertex-only program draws depth only (prepare_draw)
}
typedef struct {
    uint64_t key[3]; uint32_t topo, restart, raster_discard, cull, front, mode, depth_clamp, bias_en;
    uint32_t dt, dw, df, st, sf[2], sfail[2], szfail[2], szpass[2], dbnd;
    uint32_t nattr; struct { uint32_t loc, binding, fmt, off; } attr[16];
    uint32_t nbind; struct { uint32_t binding, stride, rate, divisor; } bind[17];
    uint32_t ncol, cfmt[8], dfmt, samples, a2c, blend_en, logic_en, logic_op, wmask[8];
    struct { uint32_t src, dst, srca, dsta, eq, eqa; } bl[8];
    uint32_t clip_neg1, clip_map, alt, fdz, dual;   // clip_map: no-extension near=-w rewrite; fdz: fragment depth variant; dual: dual-source variant
    uint64_t um[3], im[3];   // each stage's sampled bindings given integer views (vk_shader_module)
} pkey;
static nvn_hmap g_pipes = {.klen = sizeof(pkey)}; static pthread_mutex_t g_pipe_mu = PTHREAD_MUTEX_INITIALIZER;   // the replay thread and the prewarm threads
static VkPipeline build_pipeline(const pkey *k, VkPipelineLayout layout, vkshader_t *const stg[3]);
static void pipe_record(const pkey *k);
// The last key and its pipeline (the replay thread's only; pipelines are never dropped): runs of draws with one pipeline skip the 992-byte hash and the lock
static pkey g_last_k; static VkPipeline g_last_p;
// Pipelines built in the background. A pipeline met for the first time costs the driver's compile on the replay thread, 20-35 ms each on Adreno 830 (no pipeline
// libraries there): in Super Mario Odyssey the first cap throw at a breakable object, the first swim, made 2-7 new pipelines a frame (175 ms frames, seen as 40, 30
// fps or lower for a moment), then never again in that run; the prewarm (below) covers what an earlier run met. A draw whose pipeline does not exist yet is queued for
// a background thread and left out until it is built, a few frames, when every target of its pass was drawn in each of the two presents before: a target drawn every
// frame shows it a few frames late. Not two presents at any time: an image kept from the title screen and drawn once at a scene's load lost SMO's fog for the run. A target drawn for the first time (an environment map made once) builds at once, as a draw left out there would stay missing, and so
// do rasterizer-discard and transform-feedback draws (they write memory later draws read). Age goes by the image: counted by size and format instead, SMO's first scene
// after Resume lost its coin counter and tutorial movie for good and showed the Cap Kingdom fog unparted (targets drawn once, in classes the title screen had aged).
// So a capture's new full-screen targets still build at once (SMO's first frog capture: 33 pipelines, two 300 ms frames, once). So do passes into a linear render target:
// the CPU reads it (lin_back), and SMO's fog wave solver feeds what it reads into the next step, so one step left out lost the Cap Kingdom fog for the run.
// DM_VK_ASYNC_PIPE=0 (live): every pipeline is built at once
#define PIPE_PENDING ((VkPipeline)(uintptr_t)2)
enum { APQ = 256 };
static pkey g_apq[APQ]; static int g_apq_h, g_apq_t, g_apq_on;   // queued keys (a draw left out counts as skipped for no pipeline)
static pthread_mutex_t g_apq_mu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_apq_cv = PTHREAD_COND_INITIALIZER;
static void *async_pipe_thread(void *arg) {
    (void)arg; pthread_setname_np(pthread_self(), "vk async pipe");
    for (;;) {
        pthread_mutex_lock(&g_apq_mu); while (g_apq_h == g_apq_t) pthread_cond_wait(&g_apq_cv, &g_apq_mu);
        pkey k = g_apq[g_apq_t % APQ]; g_apq_t++; pthread_mutex_unlock(&g_apq_mu);
        vkshader_t *stg[3] = {0}; VkPipeline p = (VkPipeline)1;
        for (int s = 0; s < 3; s++) if (k.key[s] && !(s == 1 && k.raster_discard)) stg[s] = vk_shader(k.key[s], s);
        if (stg[0]) { VkDescriptorSetLayout dsl[5] = {0}; int nsets = 0;
            for (int s = 0; s < 3; s++) if (stg[s]) {
                dsl[stg[s]->set] = stg[s]->dsl; if (stg[s]->set + 1 > nsets) nsets = stg[s]->set + 1;
#if defined(DM_OHOS)
                if (stg[s]->pool_set >= 0) { dsl[stg[s]->pool_set] = stg[s]->pool_dsl; if (stg[s]->pool_set + 1 > nsets) nsets = stg[s]->pool_set + 1; }
#endif
            }
            uint64_t t0 = tick(); p = build_pipeline(&k, vk_pipeline_layout(dsl, nsets), stg);
            { static int n; if (n++ < 6) VKLOG("pipeline built in the background in %.1f ms (shaders %016llx %016llx)", (tick() - t0) / 1e6, (unsigned long long)k.key[0], (unsigned long long)k.key[1]); } }
        pthread_mutex_lock(&g_pipe_mu); nvn_hm_put(&g_pipes, &k, p); if (p != (void *)1) pipe_record(&k); pthread_mutex_unlock(&g_pipe_mu);
    }
    return NULL;
}
static int async_pipe(const pkey *k) {   // 1: queued (the draw is left out); under nothing (takes g_pipe_mu)
    if (!g_async_pipe || k->raster_discard || (S.sh[0] && S.sh[0]->xfb)) return 0;
    for (int i = 0; i < S.ncol && i < 8; i++) if (S.rt_has_col[i] && (S.rt_col[i].d.flags & NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) return 0;   // (the CPU reads it: lin_back)
    int natt = 0; for (int i = 0; i < 9; i++) { const vkimg_t *a = P_att[i].im; if (!a) continue; natt++; if (a->rt_frames < 3) {
            if (g_prof_on) { static int n; if (n++ < 300) VKLOG("pipeline built here: attachment %d %ux%u nvn format %#x drawn in %llu presents in a row (shaders %016llx %016llx)", i, a->w, a->h, a->nvn_format, (unsigned long long)a->rt_frames, (unsigned long long)k->key[0], (unsigned long long)k->key[1]); }
            return 0; } }   // (counted in this present too)
    if (!natt) return 0;
    pthread_mutex_lock(&g_apq_mu);
#if defined(DM_OHOS)
    if (!g_apq_on) { g_apq_on = 1; pthread_t t; pthread_attr_t a; pthread_attr_init(&a); pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED); pthread_create(&t, &a, async_pipe_thread, NULL); pthread_attr_destroy(&a); }
#else
    if (!g_apq_on) { g_apq_on = 1; for (int i = 0; i < 2; i++) { pthread_t t; pthread_attr_t a; pthread_attr_init(&a); pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED); pthread_create(&t, &a, async_pipe_thread, NULL); pthread_attr_destroy(&a); } }
#endif
    int ok = g_apq_h - g_apq_t < APQ; if (ok) { g_apq[g_apq_h % APQ] = *k; g_apq_h++; pthread_cond_signal(&g_apq_cv); }
    pthread_mutex_unlock(&g_apq_mu);
    if (ok) { pthread_mutex_lock(&g_pipe_mu); if (!nvn_hm_get(&g_pipes, k)) nvn_hm_put(&g_pipes, k, PIPE_PENDING); pthread_mutex_unlock(&g_pipe_mu); }
    return ok;
}
static VkPipeline graphics_pipeline(const pkey *k, VkPipelineLayout layout) {
    if (g_last_p && !memcmp(k, &g_last_k, sizeof *k)) return g_last_p == (void *)1 ? VK_NULL_HANDLE : g_last_p;
    pthread_mutex_lock(&g_pipe_mu); VkPipeline p = nvn_hm_get(&g_pipes, k); pthread_mutex_unlock(&g_pipe_mu);
    if (p == PIPE_PENDING) return VK_NULL_HANDLE;
    if (p) { g_last_k = *k; g_last_p = p; return p == (void *)1 ? VK_NULL_HANDLE : p; }
    if (async_pipe(k)) return VK_NULL_HANDLE;
    vkshader_t *stg[3] = {S.sh[0], S.sh[1], S.sh[2]};
    uint64_t tb = g_prof_on ? tick() : 0; p = build_pipeline(k, layout, stg); if (g_prof_on) g_prof_ns[0] += tick() - tb;   // pipes_built is counted once, atomically, in build_pipeline
    pthread_mutex_lock(&g_pipe_mu);
    VkPipeline had = nvn_hm_get(&g_pipes, k);
    if (had) { if (p != (void *)1) vkDestroyPipeline(V.dev, p, NULL); p = had; }   // a prewarm thread made it meanwhile
    else { nvn_hm_put(&g_pipes, k, p); if (p != (void *)1) pipe_record(k); }
    pthread_mutex_unlock(&g_pipe_mu);
    return p == (void *)1 ? VK_NULL_HANDLE : p;
}
// ---- pipeline prewarm: every pipeline the game needed is recorded (DM_ROOT/vk_pipelines.bin) and made again at the next boot on background
// threads, before the game reaches it, so a scene seen once never stalls a frame on a pipeline compile again (the driver's compile, not the
// pipeline cache's lookup, is the cost: tens of milliseconds per pipeline on Adreno). DM_VK_NOPREWARM=1 turns it off.
#define PIPE_MAGIC 0x32455050u   // "PPE2"; the header also holds sizeof(pkey), so a changed key layout starts a new file.
                                 // sizeof(pkey) did NOT change here (clip_map filled the padding before um[]), so
                                 // the magic is the only thing that invalidates PPE1 records: their zero vertex
                                 // stream still sits at binding 16, out of range, and must not be prewarmed
static FILE *g_prec;
// The records are written by a thread of their own: a flush to the app's files folder (FUSE) took tens of milliseconds, and made under g_pipe_mu it held up the replay's
// pipeline lookups (a 66 ms frame with no pipeline built in it)
enum { PREC_Q = 64 };
static pkey g_precq[PREC_Q]; static int g_precq_n, g_precw_on, g_pcache_dirty; static pthread_mutex_t g_precq_mu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_precq_cv = PTHREAD_COND_INITIALIZER;
static void *pipe_record_thread(void *arg) {
    (void)arg; pthread_setname_np(pthread_self(), "vk pipe record"); static pkey b[PREC_Q];
    for (;;) {
        pthread_mutex_lock(&g_precq_mu); while (!g_precq_n && !g_pcache_dirty) pthread_cond_wait(&g_precq_cv, &g_precq_mu);
        int n = g_precq_n; if (n) memcpy(b, g_precq, sizeof *b * (size_t)n); g_precq_n = 0;
        int save_pc = g_pcache_dirty; g_pcache_dirty = 0;
        pthread_mutex_unlock(&g_precq_mu);
        if (n && g_prec) { fwrite(b, sizeof *b, (size_t)n, g_prec); fflush(g_prec); }
#if defined(DM_OHOS)
        if (save_pc) { extern void vk_pipeline_cache_save(void); vk_pipeline_cache_save(); }
#else
        (void)save_pc;
#endif
    }
    return NULL;
}
static void pipe_pcache_kick(void) {
#if defined(DM_OHOS)
    pthread_mutex_lock(&g_precq_mu);
    if (!g_precw_on) { g_precw_on = 1; pthread_t t; pthread_attr_t a; pthread_attr_init(&a); pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED); pthread_create(&t, &a, pipe_record_thread, NULL); pthread_attr_destroy(&a); }
    g_pcache_dirty = 1;
    pthread_cond_signal(&g_precq_cv); pthread_mutex_unlock(&g_precq_mu);
#endif
}
static void pipe_record(const pkey *k) {   // (under g_pipe_mu: only queued here)
    if (!g_prec || k->alt) return;   // DM_VK_SPV_ALT's pipelines are a debugging run's own
    pthread_mutex_lock(&g_precq_mu);
    if (!g_precw_on) { g_precw_on = 1; pthread_t t; pthread_attr_t a; pthread_attr_init(&a); pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED); pthread_create(&t, &a, pipe_record_thread, NULL); pthread_attr_destroy(&a); }
    if (g_precq_n < PREC_Q) g_precq[g_precq_n++] = *k;   // (a full queue drops the record: that pipeline is only not prewarmed next time)
    pthread_cond_signal(&g_precq_cv); pthread_mutex_unlock(&g_precq_mu);
}
static pkey *g_pw; static size_t g_pw_n; static volatile size_t g_pw_next, g_pw_done;
static void *prewarm_thread(void *arg) {
    (void)arg; pthread_setname_np(pthread_self(), "vk prewarm");
    setpriority(PRIO_PROCESS, 0, 10);   // below the game's threads: prewarm uses idle cores
#if defined(DM_OHOS)
    int cold_n = 0; double cold_ms = 0;
#endif
    for (;;) {
        size_t i = __atomic_fetch_add(&g_pw_next, 1, __ATOMIC_RELAXED); if (i >= g_pw_n) break;
        const pkey *k = &g_pw[i];
        pthread_mutex_lock(&g_pipe_mu); int have = nvn_hm_get(&g_pipes, k) != NULL; pthread_mutex_unlock(&g_pipe_mu);
        if (have) continue;
        vkshader_t *stg[3] = {0}; int ok = 1;
        for (int s = 0; s < 3; s++) if (k->key[s] && !(s == 1 && k->raster_discard)) { stg[s] = vk_shader(k->key[s], s); if (!stg[s]) ok = 0; }
        if (!ok || !stg[0]) continue;
        VkDescriptorSetLayout dsl[5] = {0}; int nsets = 0;
        for (int s = 0; s < 3; s++) if (stg[s]) {
            dsl[stg[s]->set] = stg[s]->dsl; if (stg[s]->set + 1 > nsets) nsets = stg[s]->set + 1;
#if defined(DM_OHOS)
            if (stg[s]->pool_set >= 0) { dsl[stg[s]->pool_set] = stg[s]->pool_dsl; if (stg[s]->pool_set + 1 > nsets) nsets = stg[s]->pool_set + 1; }
#endif
        }
#if defined(DM_OHOS)
        uint64_t t0 = tick();
#endif
        VkPipeline p = build_pipeline(k, vk_pipeline_layout(dsl, nsets), stg);
#if defined(DM_OHOS)
        double dt = (tick() - t0) / 1e6;
        if (dt > 30.0) { cold_n++; cold_ms += dt; }
#endif
        pthread_mutex_lock(&g_pipe_mu);
        if (!nvn_hm_get(&g_pipes, k)) nvn_hm_put(&g_pipes, k, p); else if (p != (void *)1) vkDestroyPipeline(V.dev, p, NULL);
        pthread_mutex_unlock(&g_pipe_mu);
        size_t d = __atomic_add_fetch(&g_pw_done, 1, __ATOMIC_RELAXED);
        if (d == g_pw_n || d % 500 == 0) VKLOG("prewarm: %zu of %zu pipelines", d, g_pw_n);
#if defined(DM_OHOS)
        // Cold-cache prewarm on Maleoon's libbishenggpucompiler retains ~1-2 GB transient heap and can trigger RSS_THRESHOLD_KILLER.
        // Warm cache hits take <5 ms each and still prewarm all recorded pipelines.
        if (cold_n >= 12 || cold_ms >= 3000.0) {
            VKLOG("prewarm: paused after %zu of %zu pipelines (%d cold compiles, %.0f ms)", d, g_pw_n, cold_n, cold_ms);
            break;
        }
#endif
    }
    return NULL;
}
static void prewarm_start(void) {
    const char *root = getenv("DM_ROOT"); if (!root) return;
    char path[1024]; snprintf(path, sizeof path, "%s/vk_pipelines.bin", root);
    uint32_t hdr[2] = {PIPE_MAGIC, (uint32_t)sizeof(pkey)}, fh[2] = {0};
    FILE *f = fopen(path, "rb");
    if (f && fread(fh, sizeof fh, 1, f) == 1 && fh[0] == hdr[0] && fh[1] == hdr[1]) {
        fseek(f, 0, SEEK_END); long n = (ftell(f) - (long)sizeof fh) / (long)sizeof(pkey); fseek(f, sizeof fh, SEEK_SET);
        if (n > 0) { g_pw = malloc((size_t)n * sizeof(pkey)); g_pw_n = fread(g_pw, sizeof(pkey), (size_t)n, f); }
    }
    if (f) fclose(f);
    // rewrite the file with the records read (dropping a torn last record), then append to it
    g_prec = fopen(path, "wb"); if (g_prec) { fwrite(hdr, sizeof hdr, 1, g_prec); if (g_pw_n) fwrite(g_pw, sizeof(pkey), g_pw_n, g_prec); fflush(g_prec); }
    if (!g_pw_n || getenv("DM_VK_NOPREWARM")) { VKLOG("prewarm: %zu pipelines recorded%s", g_pw_n, g_pw_n ? ", off (DM_VK_NOPREWARM)" : ""); return; }
    long nc = sysconf(_SC_NPROCESSORS_ONLN);
#if defined(DM_OHOS)
    int nt = 1;   // Maleoon libbishenggpucompiler uses large transient RAM per complex bindless shader; 3 parallel prewarm threads can trigger OOM kill
#else
    int nt = nc >= 8 ? 3 : nc >= 4 ? 2 : 1;
#endif
    VKLOG("prewarm: %zu recorded pipelines on %d threads", g_pw_n, nt);
    for (int i = 0; i < nt; i++) { pthread_t t; pthread_attr_t a; pthread_attr_init(&a); pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED); pthread_create(&t, &a, prewarm_thread, NULL); pthread_attr_destroy(&a); }
}
// ---- what each thread is building, for the crash dump. Issue #64: Super Mario Bros. Wonder crashed in the Adreno 750's shader compiler (libllvm-qgl.so, driver 512.762)
// at its title scene, with no log line to say which pipeline or which thread; and a pipeline that crashes is never recorded for the prewarm, so every run met it again.
// A slot per thread in a build: the crash dump prints each (the crashing thread's marked), with the shaders and the state that pick the driver's compile
enum { NBUILD = 16 };
static struct { _Atomic int tid; volatile int phase; char what[640]; } g_build[NBUILD];   // phase 0: claimed, 1: making shader modules, 2: in the driver's pipeline compile
static int build_begin(void) {   // the slot, or -1 when all are taken (nothing noted)
    int me = gettid(); for (int i = 0; i < NBUILD; i++) { int z = 0; if (atomic_compare_exchange_strong(&g_build[i].tid, &z, me)) { g_build[i].phase = 0; return i; } }
    return -1;
}
static void build_end(int i) { if (i >= 0) { g_build[i].phase = 0; atomic_store(&g_build[i].tid, 0); } }
static void build_dump(void) {   // (the crash handler: no locks, no allocation)
    int me = gettid(), n = 0;
    for (int i = 0; i < NBUILD; i++) { int t = atomic_load(&g_build[i].tid); if (!t || !g_build[i].phase) continue; n++;
        char nm[64]; crash_thread_name((unsigned)t, nm, sizeof nm);
        fprintf(stderr, "[dm] [vk] %s thread %#x '%s' was %s: %s\n", t == me ? "this (the crashing)" : "another", (unsigned)t, nm,
                g_build[i].phase == 1 ? "making its shader modules" : "in the driver's pipeline compile", g_build[i].what); }
    if (!n) fprintf(stderr, "[dm] [vk] no pipeline was being built\n");
}
static VkPipeline build_pipeline(const pkey *k, VkPipelineLayout layout, vkshader_t *const stg[3]) {
    VkPipeline p = VK_NULL_HANDLE;
    int bs = build_begin();
    char what[640] = "";   // a local copy of the crash-dump slot: build_end() releases it before a failure is logged
    if (bs >= 0) { snprintf(g_build[bs].what, sizeof g_build[bs].what, "graphics pipeline, shaders %016llx %016llx %016llx; topology %u, polygon mode %u, samples %u, "
            "%u colour targets (formats %u %u %u %u), depth format %u; raster discard %u, fragment depth variant %u, dual source %u, transform feedback %d, logic op %u, "
            "vertex attributes %u in %u bindings, integer-texel views %#llx/%#llx %#llx/%#llx, alternative code %u",
            (unsigned long long)k->key[0], (unsigned long long)k->key[1], (unsigned long long)k->key[2], k->topo, k->mode, k->samples, k->ncol, k->cfmt[0], k->cfmt[1], k->cfmt[2], k->cfmt[3],
            k->dfmt, k->raster_discard, k->fdz, k->dual, stg[0] ? stg[0]->xfb : 0, k->logic_en ? k->logic_op : 0, k->nattr, k->nbind,
            (unsigned long long)k->um[0], (unsigned long long)k->im[0], (unsigned long long)k->um[1], (unsigned long long)k->im[1], k->alt); g_build[bs].phase = 1; }
    VkPipelineShaderStageCreateInfo ss[3]; uint32_t ns = 0;
    VkShaderStageFlagBits fl[3] = {VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT, VK_SHADER_STAGE_GEOMETRY_BIT};
    // the outputs each stage must declare for the next (vk_shader_module): vertex → geometry or fragment, geometry → fragment
    const vkshader_t *fs = stg[1] && !k->raster_discard ? stg[1] : NULL; uint32_t xo[3] = {0};
    if (stg[0]) xo[0] = (stg[2] ? stg[2]->in_locs : fs ? fs->in_locs : 0) & ~stg[0]->out_locs;
    if (stg[2]) xo[2] = (fs ? fs->in_locs : 0) & ~stg[2]->out_locs;
    int badmod = 0;
    for (int i = 0; i < 3; i++) if (stg[i] && !(i == 1 && k->raster_discard)) {
        int clip = k->clip_map && (stg[2] ? i == 2 : i == 0);   // only the final position stage
        VkShaderModule sm = vk_shader_module(stg[i], k->um[i], k->im[i], k->alt && !k->um[i] && !k->im[i] && !xo[i] ? 1u << 31 : xo[i], i == 1 ? (k->fdz ? 1 : 0) | (k->fdz == 2 ? 8 : 0) | (k->dual ? 2 : 0) : clip ? 4 : 0);
        if (!sm) badmod = 1;
        ss[ns++] = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, fl[i], sm, "main", NULL};
    }
    if (badmod) { build_end(bs); return (VkPipeline)1; }
    VkVertexInputAttributeDescription ad[16]; VkVertexInputBindingDescription bd[17]; VkVertexInputBindingDivisorDescriptionEXT dd[17]; uint32_t ndd = 0;
    for (uint32_t i = 0; i < k->nattr; i++) ad[i] = (VkVertexInputAttributeDescription){k->attr[i].loc, k->attr[i].binding, (VkFormat)k->attr[i].fmt, k->attr[i].off};
    for (uint32_t i = 0; i < k->nbind; i++) { bd[i] = (VkVertexInputBindingDescription){k->bind[i].binding, k->bind[i].stride, (VkVertexInputRate)k->bind[i].rate};
        if (k->bind[i].rate && k->bind[i].divisor > 1) dd[ndd++] = (VkVertexInputBindingDivisorDescriptionEXT){k->bind[i].binding, k->bind[i].divisor}; }
    VkPipelineVertexInputDivisorStateCreateInfoEXT dvs = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT, NULL, ndd, dd};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, ndd ? &dvs : NULL, 0, k->nbind, bd, k->nattr, ad};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0, (VkPrimitiveTopology)k->topo, k->restart};
    VkPipelineViewportDepthClipControlCreateInfoEXT dcc = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT, NULL, k->clip_neg1};
    VkPipelineViewportStateCreateInfo vs = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, k->clip_neg1 && V.has_depth_clip_ctl ? &dcc : NULL, 0, 1, NULL, 1, NULL};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, NULL, 0, k->depth_clamp, k->raster_discard,
        k->mode == 0 ? VK_POLYGON_MODE_POINT : k->mode == 1 ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL, k->cull, k->front ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE,
        k->bias_en, 0, 0, 0, 1.0f};
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0, (VkSampleCountFlagBits)k->samples, 0, 0, NULL, k->a2c, 0};
    VkStencilOpState sf = {sop(k->sfail[0]), sop(k->szpass[0]), sop(k->szfail[0]), cmpop(k->sf[0]), 0xff, 0xff, 0}, sb = {sop(k->sfail[1]), sop(k->szpass[1]), sop(k->szfail[1]), cmpop(k->sf[1]), 0xff, 0xff, 0};
    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, NULL, 0, k->dt, k->dt && k->dw, cmpop(k->df), k->dbnd && dbnd_hw_on(), k->st, sf, sb, 0, 1};
    VkPipelineColorBlendAttachmentState cba[8];
    for (uint32_t i = 0; i < k->ncol; i++) cba[i] = (VkPipelineColorBlendAttachmentState){(k->blend_en >> i) & 1, bfac(k->bl[i].src), bfac(k->bl[i].dst), bop(k->bl[i].eq),
        bfac(k->bl[i].srca), bfac(k->bl[i].dsta), bop(k->bl[i].eqa), vk_col_write_mask(k->cfmt[i], k->wmask[i])};
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, k->logic_en, (VkLogicOp)k->logic_op, k->ncol, cba, {0, 0, 0, 0}};
    VkDynamicState dyn[9] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
                             VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_LINE_WIDTH};
    uint32_t ndyn = 8;
    if (k->dbnd && dbnd_hw_on()) dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_BOUNDS;
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, ndyn, dyn};
    VkFormat cf[8]; for (uint32_t i = 0; i < k->ncol; i++) cf[i] = (VkFormat)k->cfmt[i];
    VkFormat df = (VkFormat)k->dfmt;
    int has_stencil = df == VK_FORMAT_D24_UNORM_S8_UINT || df == VK_FORMAT_D32_SFLOAT_S8_UINT || df == VK_FORMAT_S8_UINT;
    VkPipelineRenderingCreateInfo rci = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, NULL, 0, k->ncol, cf, df == VK_FORMAT_S8_UINT ? VK_FORMAT_UNDEFINED : df, has_stencil ? df : VK_FORMAT_UNDEFINED};
    VkRenderPass prp = rp_on() ? rp_compat(k->ncol, k->cfmt, k->dfmt, k->samples) : VK_NULL_HANDLE;   // with render passes, pipelines are made against a compatible one
    if (!prp && !V.has_dynrender) { build_end(bs); return (VkPipeline)1; }   // no compatible render pass and no dynamic rendering: no valid pipeline (pass_commit skips such passes)
    VkGraphicsPipelineCreateInfo ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, prp ? NULL : &rci, 0, ns, ss, &vi, &ia, NULL, &vs, &rs, &ms, &ds, &cb, &dy, layout, prp, 0, VK_NULL_HANDLE, -1};
    if (bs >= 0) g_build[bs].phase = 2;
    if (bs >= 0) memcpy(what, g_build[bs].what, sizeof what);   // snapshot while this thread still owns the slot
#if defined(DM_OHOS)
    uint64_t tb_pipe = tick();
#endif
    VkResult r = vkCreateGraphicsPipelines(V.dev, V.pcache, 1, &ci, NULL, &p);
    build_end(bs);
    static uint64_t n; uint64_t c = __atomic_add_fetch(&n, 1, __ATOMIC_RELAXED);
#if defined(DM_OHOS)
    if (!r) {
        double dt_pipe = (tick() - tb_pipe) / 1e6;
        if (dt_pipe > 50.0) {
            mallopt(M_FLUSH_THREAD_CACHE, 0);
            mallopt(-101, 0);   // M_PURGE: return transient libbishenggpucompiler arenas to OS
            static uint64_t ncold;
            if ((__atomic_add_fetch(&ncold, 1, __ATOMIC_RELAXED) % 4) == 0) pipe_pcache_kick();
        } else if (c % 24 == 0) {
            pipe_pcache_kick();
        }
    }
#endif
    if (r) {
        static uint64_t nfail; uint64_t nf = __atomic_add_fetch(&nfail, 1, __ATOMIC_RELAXED);
        if (nf <= 64 || nf % 100 == 0) {   // a failure is cached: log the first ones in full, then sample
            struct rusage ru = {0}; getrusage(RUSAGE_SELF, &ru);
            uint64_t h = 1469598103934665603ull; const uint8_t *kb = (const uint8_t *)k;
            for (size_t i = 0; i < sizeof *k; i++) { h ^= kb[i]; h *= 1099511628211ull; }
            LOG("[RED] [vk] graphics pipeline failed (%d) #%llu: shaders %016llx %016llx %016llx", (int)r,
                (unsigned long long)nf, (unsigned long long)k->key[0], (unsigned long long)k->key[1], (unsigned long long)k->key[2]);
            LOG("[RED] [vk] failed pipeline context: present %llu pass %d thread %d slot %d, this is graphics pipeline %llu (%llu built in all), %s, pcache %p, pkey %016llx, maxrss %ld kB",
                (unsigned long long)g_tex_frame, g_sub_pass - 1, (int)gettid(), bs, (unsigned long long)c,
                (unsigned long long)__atomic_load_n(&g_vkst.pipes_built, __ATOMIC_RELAXED),
                prp ? "render pass" : "dynamic rendering", (void *)V.pcache,
                (unsigned long long)h, (long)ru.ru_maxrss);
            LOG("[RED] [vk] failed pipeline state: clip_neg1=%u clip_map=%u raster_discard=%u depth_clamp=%u depth_test=%u depth_write=%u samples=%u",
                k->clip_neg1, k->clip_map, k->raster_discard, k->depth_clamp, k->dt, k->dw, k->samples);
            LOG("[RED] [vk] failed pipeline description: %s", bs >= 0 ? what : "(no free build slot: all 16 busy, no state recorded)");
            char ab[320] = "", bb[240] = ""; size_t an = 0, bn = 0;
            for (uint32_t i = 0; i < k->nattr && i < 16 && an + 48 < sizeof ab; i++) {
                int w = snprintf(ab + an, sizeof ab - an, "%u:%u/%u/%u ", k->attr[i].loc, k->attr[i].binding, k->attr[i].fmt, k->attr[i].off);
                if (w <= 0) break; an += (size_t)w; }
            for (uint32_t i = 0; i < k->nbind && i < 17 && bn + 48 < sizeof bb; i++) {
                int w = snprintf(bb + bn, sizeof bb - bn, "%u:%u/%u/%u ", k->bind[i].binding, k->bind[i].stride, k->bind[i].rate, k->bind[i].divisor);
                if (w <= 0) break; bn += (size_t)w; }
            LOG("[RED] [vk] failed pipeline vertex input: attrs [loc:bind/fmt/off] %s; bindings [bind/stride/rate/divisor] %s; cfmt %u %u %u %u %u %u %u %u; limits col %u attr %u bind %u",
                ab, bb, k->cfmt[0], k->cfmt[1], k->cfmt[2], k->cfmt[3], k->cfmt[4], k->cfmt[5], k->cfmt[6], k->cfmt[7],
                V.props.limits.maxColorAttachments, V.props.limits.maxVertexInputAttributes, V.props.limits.maxVertexInputBindings);
        }
        p = (VkPipeline)1; }
    else if (c % 200 == 0) VKLOG("%llu graphics pipelines", (unsigned long long)c);
    __atomic_add_fetch(&g_vkst.pipes_built, 1, __ATOMIC_RELAXED);
    return p;   // (VkPipeline)1 = failed
}

// ---------------- descriptors ----------------
static inline uint64_t bound_handle(uint64_t h) {
    uint32_t w = (uint32_t)h;
    if (!w) return 0;
    unsigned t = w & 0xfffffu, s = w >> 20;
    uint64_t tb = t ? t + (uint64_t)S.tex_base : 0;
    if (tb > 0xfffffu) tb = 0xfffffu;
    return tb | (s ? s + (uint64_t)S.samp_base : 0) << 20;
}
static uint64_t c2_handle(int st, int off) {   // the driver's handle table c2 (dmsh_abi.h)
    if (off >= DMSH_C2_TEX && off < DMSH_C2_TEX + 32 * DMSH_C2_ROW) return bound_handle(S.tex[st][(off - DMSH_C2_TEX) / DMSH_C2_ROW]);
    if (off >= DMSH_C2_IMG && off < DMSH_C2_IMG + DMSH_C2_IMG_SLOTS * DMSH_C2_ROW) return bound_handle(S.img[st][(off - DMSH_C2_IMG) / DMSH_C2_ROW]);
    if (off >= DMSH_C2_SEPTEX && off < DMSH_C2_SEPTEX + DMSH_C2_SEP_SLOTS * DMSH_C2_ROW) return bound_handle(S.tex[st][DMSH_SEPTEX_SLOT0 + (off - DMSH_C2_SEPTEX) / DMSH_C2_ROW]);
    if (off >= DMSH_C2_SAMP && off < DMSH_C2_SAMP + DMSH_C2_SEP_SLOTS * DMSH_C2_ROW) return bound_handle(S.samp[st][(off - DMSH_C2_SAMP) / DMSH_C2_ROW]);
    return 0;
}
static uint32_t ubo_word(int st, int reg, int off) {
    const p_bind_buf *u = reg >= 0 && reg < 16 ? &S.ubo[st][reg] : NULL;
    if (!u || !u->addr || off < 0 || (uint64_t)off + 4 > (u->size ? u->size : 4)) return 0;
    uint64_t a = u->addr + (uint64_t)off;
#if defined(DM_OHOS)
    extern uint64_t g_ubd_gen;
    enum { UWC = 128 };
    static struct { uint64_t a, ugen, epoch; uint32_t v; } uwc[UWC];
    unsigned k = (unsigned)((a >> 2) * 2654435761u) & (UWC - 1);
    if (uwc[k].a == a && uwc[k].ugen == g_ubd_gen && uwc[k].epoch == g_set_epoch) return uwc[k].v;
#endif
    uint32_t v = 0;
    if (vk_pool_of(a, 4)) vk_ubd_read(a, 4, (uint8_t *)&v);   // with the deferred updates
#if defined(DM_OHOS)
    uwc[k].a = a; uwc[k].ugen = g_ubd_gen; uwc[k].epoch = g_set_epoch; uwc[k].v = v;
#endif
    return v;
}
extern int dm_sdk_ounce(void);
static uint32_t g_dispatch[3], g_draw_binst;
static int g_dispatch_ind;
static VkBuffer g_c0_dim_buf; static VkDeviceSize g_c0_dim_off;
#define SB_ALIGN 256   // storage buffers are bound from this boundary below their address (dm/android/tools/shader_vk.py SB_ALIGN, which the shaders were translated for)
static void drv_segment(int st, const vkshader_t *s, int bank, uint8_t *d) {
    memset(d, 0, 0x1000);
    if (bank == 0) {
        int base = st == 0 ? DMSH_C0_SSBO_VS : st == 1 ? DMSH_C0_SSBO_PS : st == 2 ? DMSH_C0_SSBO_GS : st == 4 ? DMSH_C0_SSBO_DS : st == 5 ? DMSH_C0_SSBO_CS : -1;
        if (base >= 0) for (int r = 0; r < DMSH_C0_SSBO_SLOTS; r++) { uint64_t a = S.ssbo[st][r].addr; uint32_t n = (uint32_t)S.ssbo[st][r].size; memcpy(d + base + DMSH_C0_ROW * r, &a, 8); memcpy(d + base + DMSH_C0_ROW * r + 8, &n, 4); }
        if (st != 5) { const float mp = 2047.0f; memcpy(d + DMSH_C0_POINT_SIZE, &mp, 4); memcpy(d + DMSH_C0_BASE_INSTANCE, &g_draw_binst, 4); }
        else {
            memcpy(d + DMSH_C0_DISPATCH, g_dispatch, 12);
            if (dm_sdk_ounce()) memcpy(d + DMSH_C0_DISPATCH_NVN2, g_dispatch, 12);   // Switch 2 compute reads NumWorkgroups at c0[4..15]
            for (int r = 0; r < DMSH_C0_CS_UBO_SLOTS; r++) { uint64_t a = S.ubo[5][r].addr; uint32_t n = (uint32_t)S.ubo[5][r].size; memcpy(d + DMSH_C0_CS_UBO + DMSH_C0_ROW * r, &a, 8); memcpy(d + DMSH_C0_CS_UBO + DMSH_C0_ROW * r + 8, &n, 4); }
        }
    } else if (bank == DMSH_PUSH_BANK) {
        memcpy(d, S.push[st == 5 ? 1 : 0], sizeof S.push[0]);
    } else if (bank == DMSH_CBSIZE_BANK) {
        for (int r = 0; r < DMSH_CBSIZE_SLOTS; r++) {
            const p_bind_buf *u = &S.ubo[st][r];
            uint32_t sz = u->addr ? (u->size < 65536 ? (uint32_t)((u->size + 255) & ~255ull) : 65536u) : 0u;
            memcpy(d + 4 * r, &sz, 4);
        }
    } else if (bank == DMSH_SBLEN_BANK) {
        // bounded storage buffer lengths indexed by the shader's translator storage slot (s0, s1, ...),
        // NOT by NVN SSBO register. Each RK_SBUF / RK_UBO_PTR / RK_SBUF_UBO binding in s->b[] is slot 0, 1, 2... in order.
        int slot = 0;
        for (int i = 0; s && i < s->nbind && slot < DMSH_SBLEN_SLOTS; i++) {
            const dmsv_bind *b = &s->b[i];
            if (b->kind != RK_SBUF && b->kind != RK_UBO_PTR && b->kind != RK_SBUF_UBO) continue;
            uint64_t a = 0, n = 0;
            if (b->kind == RK_SBUF && b->reg >= 0 && b->reg < 16) { a = S.ssbo[st][b->reg].addr; n = S.ssbo[st][b->reg].size; }
            else if (b->kind == RK_UBO_PTR && b->reg >= 0 && b->reg < 16) { a = S.ubo[st][b->reg].addr; n = S.ubo[st][b->reg].size; }
            else if (b->kind == RK_SBUF_UBO) { a = (uint64_t)ubo_word(st, b->reg, b->off) | (uint64_t)ubo_word(st, b->reg, b->off + 4) << 32; }
            vkpool_t *p = a ? vk_pool_of(a, 1) : NULL;
            if (p) {
                uint64_t off = a - p->lo;
                if (!n || off + n > p->hi - p->lo) n = p->hi - p->lo - off;
                uint64_t before = (off % SB_ALIGN) >> 2;
                uint64_t total = before + (n >> 2);
                if (total > UINT32_MAX) { total = UINT32_MAX; if (before > total) before = total; }
                uint32_t pair[2] = {(uint32_t)before, (uint32_t)total};
                memcpy(d + 8 * slot, pair, 8);
            }
            slot++;
        }
    } else for (int off = DMSH_C2_TEX; off < DMSH_C2_SAMP + DMSH_C2_SEP_SLOTS * DMSH_C2_ROW; off += DMSH_C2_ROW) { uint64_t h = c2_handle(st, off); memcpy(d + off, &h, 8); }
}
// vk_samp_by_id without the registry lock while no sampler ID was registered with other parameters (g_samp_gen): a 32-slot texture array took the lock
// per slot, a lock the game thread takes for every texture it registers (DM_NVN_ASYNC). VkSamplers are never destroyed, so a kept handle stays valid
extern uint64_t g_samp_gen;
static VkSampler samp_cached(int sid) {
    enum { SC = 1024 }; static struct { uint64_t gen; int sid; VkSampler s; } c[SC]; unsigned k = (unsigned)sid % SC;
    uint64_t g = __atomic_load_n(&g_samp_gen, __ATOMIC_ACQUIRE);   // read before the lookup: a registration racing it leaves the entry outdated, never wrong and current
    if (c[k].gen == g && c[k].sid == sid) return c[k].s;
    VkSampler s = vk_samp_by_id(sid); c[k].gen = g; c[k].sid = sid; c[k].s = s; return s;
}
static uint64_t g_tex_sseq;   // stage_set: the bind count of the texture slot being collected (0 for handles read from memory)
static VkSampler samp_for(int st, const dmsv_bind *b, uint64_t texh, int nearest) {   // nearest: its unfiltered twin (integer views)
    int sid = 0; uint64_t seq = 0;
    switch (b->samp) {
    case RS_TEX: sid = (int)(texh >> 20); seq = g_tex_sseq; break;
    case RS_SLOT: sid = b->samp_arg >= 0 && b->samp_arg < 128 ? (int)(S.samp[st][b->samp_arg] >> 20) : 0; seq = sid ? S.samp_sseq[st][b->samp_arg] : 0; break;
    case RS_ID: sid = b->samp_arg; break;
    case RS_UBO: sid = (int)(ubo_word(st, b->samp_arg & 0xff, b->samp_arg >> 8) >> 20); break;
    default: break;
    }
    VkSampler vk_samp_by_id_nearest(int sid), vk_samp_at(int sid, uint64_t seq, int nearest); uint64_t mtl_samp_seq(void);
    if (!g_samp_snap || seq >= mtl_samp_seq()) seq = 0;   // no registration since the bind: the newest (the cached lookups)
    VkSampler s = !sid ? VK_NULL_HANDLE : seq ? vk_samp_at(sid, seq, nearest) : nearest ? vk_samp_by_id_nearest(sid) : samp_cached(sid);
    if (g_tracing || (g_x_logfs && S.sh[1] && S.sh[1]->key == g_x_logfs)) { char d[256]; void vk_samp_describe_at(int sid, uint64_t seq, char *out, size_t n); vk_samp_describe_at(sid, seq, d, sizeof d); VKLOG("  %sbinding %d: %s (texture handle %#llx, present %llu, pass %d, thread %d)", g_tracing ? "" : "logfs ", b->binding, d, (unsigned long long)texh, (unsigned long long)g_tex_frame, g_sub_pass - 1, (int)gettid()); }
    return s ? s : vk_dummy_sampler();
}
// texture views by ID within a submission: a draw's texture arrays (32 slots) looked every slot up again, each through the registry's and the view table's
// locks (NEO: about 2 ms a frame). An entry holds while no texture ID is registered again and no view is dropped (g_tex_gen)
enum { TVC = 4096 };
static struct { uint64_t epoch, gen; int tid, dim, arr, num; uint8_t sfmt; VkImageView v; vkimg_t *im; } g_tvc[TVC];
#if defined(DM_OHOS)
// SPIR-V ImageFormat operand (dmsv_bind::fmt) -> VkFormat for storage image view format aliasing.
static VkFormat spv_img_vkfmt(uint8_t f) {
    switch (f) {
    case 1: return VK_FORMAT_R32G32B32A32_SFLOAT;   // Rgba32f
    case 2: return VK_FORMAT_R16G16B16A16_SFLOAT;   // Rgba16f
    case 3: return VK_FORMAT_R32_SFLOAT;            // R32f
    case 4: return VK_FORMAT_R8G8B8A8_UNORM;        // Rgba8
    case 5: return VK_FORMAT_R8G8B8A8_SNORM;        // Rgba8Snorm
    case 6: return VK_FORMAT_R32G32_SFLOAT;         // Rg32f
    case 7: return VK_FORMAT_R16G16_SFLOAT;         // Rg16f
    case 8: return VK_FORMAT_B10G11R11_UFLOAT_PACK32; // R11fG11fB10f
    case 9: return VK_FORMAT_R16_SFLOAT;            // R16f
    case 10: return VK_FORMAT_R16G16B16A16_UNORM;   // Rgba16
    case 11: return VK_FORMAT_A2B10G10R10_UNORM_PACK32; // Rgb10A2
    case 12: return VK_FORMAT_R16G16_UNORM;         // Rg16
    case 13: return VK_FORMAT_R8G8_UNORM;           // Rg8
    case 14: return VK_FORMAT_R16_UNORM;            // R16
    case 15: return VK_FORMAT_R8_UNORM;             // R8
    case 16: return VK_FORMAT_R16G16B16A16_SNORM;   // Rgba16Snorm
    case 17: return VK_FORMAT_R16G16_SNORM;         // Rg16Snorm
    case 18: return VK_FORMAT_R8G8_SNORM;           // Rg8Snorm
    case 19: return VK_FORMAT_R16_SNORM;            // R16Snorm
    case 20: return VK_FORMAT_R8_SNORM;             // R8Snorm
    case 21: return VK_FORMAT_R32G32B32A32_SINT;    // Rgba32i
    case 22: return VK_FORMAT_R16G16B16A16_SINT;    // Rgba16i
    case 23: return VK_FORMAT_R8G8B8A8_SINT;        // Rgba8i
    case 24: return VK_FORMAT_R32_SINT;             // R32i
    case 25: return VK_FORMAT_R32G32_SINT;          // Rg32i
    case 26: return VK_FORMAT_R16G16_SINT;          // Rg16i
    case 27: return VK_FORMAT_R8G8_SINT;            // Rg8i
    case 28: return VK_FORMAT_R16_SINT;             // R16i
    case 29: return VK_FORMAT_R8_SINT;              // R8i
    case 30: return VK_FORMAT_R32G32B32A32_UINT;    // Rgba32ui
    case 31: return VK_FORMAT_R16G16B16A16_UINT;    // Rgba16ui
    case 32: return VK_FORMAT_R8G8B8A8_UINT;        // Rgba8ui
    case 33: return VK_FORMAT_R32_UINT;             // R32ui
    case 34: return VK_FORMAT_A2B10G10R10_UINT_PACK32; // Rgb10a2ui
    case 35: return VK_FORMAT_R32G32_UINT;          // Rg32ui
    case 36: return VK_FORMAT_R16G16_UINT;          // Rg16ui
    case 37: return VK_FORMAT_R8G8_UINT;            // Rg8ui
    case 38: return VK_FORMAT_R16_UINT;             // R16ui
    case 39: return VK_FORMAT_R8_UINT;              // R8ui
    default: return VK_FORMAT_UNDEFINED;
    }
}
#endif
// what a view's texels are, as gfx_vk_shader.c's integer-texel variants need it: 0 float, 1 uint (unsigned integer formats, a stencil), 2 int
static int view_num(const tex_t *t, const view_t *v) {
    const vkfmt_t *f = vk_fmt(v && v->set_format ? v->format : t->d.format); if (!f) return 0;
    if (f->depth || f->stencil) return f->stencil && (!f->depth || t->stencil || (v && v->set_dsmode && v->dsmode == 1));   // vk_tex_view's aspect
    return f->is_int ? (f->is_sint ? 2 : 1) : 0;
}
static uint64_t g_num_um, g_num_im;   // stage_set: the sampled bindings of the stage being built that got uint / int views (bit = binding index)
extern uint64_t g_tex_gen;
static int tex_desc_for(int st, const dmsv_bind *b, uint64_t h, VkDescriptorImageInfo *ii, int storage) {   // the view's view_num
    int tid = (int)(h & 0xfffff); const view_t *v = NULL; const tex_t *t = NULL;
    ii->imageLayout = VK_IMAGE_LAYOUT_GENERAL; ii->sampler = storage ? VK_NULL_HANDLE : samp_for(st, b, h, 0); ii->imageView = VK_NULL_HANDLE;
    uint8_t sfmt = storage ? b->fmt : 0;
    unsigned ck = ((unsigned)tid * 2654435761u ^ (unsigned)b->dim * 97u ^ (unsigned)(b->flags & 1) ^ (unsigned)sfmt * 131u) % TVC;
    if (tid && g_var_now != 3 && !g_tracing && g_tvc[ck].epoch == g_set_epoch && g_tvc[ck].gen == g_tex_gen && g_tvc[ck].tid == tid && g_tvc[ck].dim == b->dim && g_tvc[ck].arr == (b->flags & 1) && g_tvc[ck].sfmt == sfmt) {
        ii->imageView = g_tvc[ck].v; if (g_tvc[ck].im) { g_tvc[ck].im->last_use = mtl_last_fence() + 1; if (storage) img_col_dirty(g_tvc[ck].im); } vk_texdump_note(g_tvc[ck].im);
#if defined(DM_OHOS)
        if (st == 1 && !storage && P_nfb && g_tvc[ck].im)
            for (int fbi = 0; fbi < P_nfb; fbi++) if (P_fb[fbi].im == g_tvc[ck].im) { ii->imageView = P_fb[fbi].view; break; }
#endif
        if (g_tvc[ck].num && !storage) ii->sampler = samp_for(st, b, h, 1);
        return g_tvc[ck].num;
    }
    int num = 0;
    if (tid && g_var_now != 3 && vk_tex_by_id(tid, &v, &t) && t) {
        vkimg_t *im = NULL;
#if defined(DM_OHOS)
        ii->imageView = sfmt ? vk_tex_view_fmt(t, v, b->dim, b->flags & 1, 0, spv_img_vkfmt(sfmt), &im)
                             : vk_tex_view(t, v, b->dim, b->flags & 1, 0, &im);
#else
        ii->imageView = vk_tex_view(t, v, b->dim, b->flags & 1, 0, &im);
#endif
        if (storage && im) { im->gpu_w = 1; img_col_dirty(im); }
        if (g_tracing || (g_x_logfs && S.sh[1] && S.sh[1]->key == g_x_logfs)) VKLOG("  texture handle %#llx id %d: %ux%u nvn format %#x target %d serial %llu pool %p+%#llx size %#llx → image %p (%ux%u fmt %d layers %u levels %u) view %p", (unsigned long long)h, tid, t->d.width, t->d.height, t->d.format, t->d.target,
                             (unsigned long long)t->serial, (const void *)t->pool, (unsigned long long)t->off, (unsigned long long)t->L.size, (void *)im, im ? im->w : 0, im ? im->h : 0, im ? im->fmt : 0, im ? im->layers : 0, im ? im->levels : 0, (void *)ii->imageView);
        if (im) { im->last_use = mtl_last_fence() + 1; vk_texdump_note(im); vk_watch(im, "sampled"); }
        if (ii->imageView) num = view_num(t, v);
        if (ii->imageView) { g_tvc[ck].epoch = g_set_epoch; g_tvc[ck].gen = g_tex_gen; g_tvc[ck].tid = tid; g_tvc[ck].dim = b->dim; g_tvc[ck].arr = b->flags & 1; g_tvc[ck].sfmt = sfmt; g_tvc[ck].v = ii->imageView; g_tvc[ck].im = im; g_tvc[ck].num = num; }
#if defined(DM_OHOS)
        if (st == 1 && !storage && P_nfb && im)
            for (int fbi = 0; fbi < P_nfb; fbi++) if (P_fb[fbi].im == im) { ii->imageView = P_fb[fbi].view; break; }
#endif
    }
    if (num && !storage) ii->sampler = samp_for(st, b, h, 1);
    if (!ii->imageView) {
        const vkfmt_t *f = t ? vk_fmt(t->d.format) : NULL;
        ii->imageView = vk_dummy_view(b->dim == 0xff ? 1 : b->dim, b->flags & 1, (b->flags & 2) != 0, storage, f && f->is_int); num = f && f->is_int ? (f->is_sint ? 2 : 1) : 0;
    }
    return num;
}
// Reuse within a submission (the cache is emptied when it begins, vk_exec_reset): descriptor sets by their whole content (layout, and every buffer range,
// view, sampler and texel buffer view written), and driver segments by their bytes. Unity draws many times with the same bindings, and every new set
// is an allocation and a vkUpdateDescriptorSets; the driver segment's copy is shared so that a set using it can match.
enum { SETC = 8192, DRVC = 1024 };
static struct { uint64_t h, epoch; VkDescriptorSetLayout l; VkDescriptorSet set; } g_setc[SETC];
static struct { uint64_t h, epoch; VkBuffer b; VkDeviceSize o; } g_drvc[DRVC];
#if defined(DM_OHOS)
enum { PSETC = 16384, PDRVC = 1024 };
static struct { uint64_t h, pgen; VkDescriptorSetLayout l; VkDescriptorSet set; } g_psetc[PSETC];
static VkBuffer g_pdrv_buf;
static VkDeviceMemory g_pdrv_mem;
static uint8_t *g_pdrv_ptr;
static uint32_t g_pdrv_used;
static struct { uint64_t h; int bank; uint32_t off, hlen; } g_pdrvc[PDRVC];
static int g_pdrv_inited;
static int g_persist_set_on = -1;
static int persist_set_enabled(void) {
    if (g_persist_set_on < 0) { const char *e = getenv("DM_VK_PERSIST_SET"); g_persist_set_on = !(e && !atoi(e)); }
    return g_persist_set_on;
}
static int pdrv_init(void) {
    if (g_pdrv_inited) return g_pdrv_buf != VK_NULL_HANDLE;
    g_pdrv_inited = 1;
    VkDeviceSize sz = (VkDeviceSize)PDRVC * 0x1000ull;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, sz, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VK_SHARING_MODE_EXCLUSIVE};
    if (vkCreateBuffer(V.dev, &bi, NULL, &g_pdrv_buf) != VK_SUCCESS) { g_pdrv_buf = VK_NULL_HANDLE; return 0; }
    VkMemoryRequirements req; vkGetBufferMemoryRequirements(V.dev, g_pdrv_buf, &req);
    uint32_t mt = vk_mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size, mt};
    if (mt == UINT32_MAX || vkAllocateMemory(V.dev, &ai, NULL, &g_pdrv_mem) != VK_SUCCESS ||
        vkBindBufferMemory(V.dev, g_pdrv_buf, g_pdrv_mem, 0) != VK_SUCCESS ||
        vkMapMemory(V.dev, g_pdrv_mem, 0, sz, 0, (void **)&g_pdrv_ptr) != VK_SUCCESS) {
        if (g_pdrv_mem) vkFreeMemory(V.dev, g_pdrv_mem, NULL);
        vkDestroyBuffer(V.dev, g_pdrv_buf, NULL);
        g_pdrv_buf = VK_NULL_HANDLE; g_pdrv_mem = VK_NULL_HANDLE; g_pdrv_ptr = NULL;
        return 0;
    }
    return 1;
}
#endif
uint64_t g_set_hits, g_set_new, g_ns_set_build, g_ns_set_hash, g_ns_set_new;   // descriptor sets: reused, new; time collecting their descriptors, hashing them, allocating and writing new ones
// content hash of descriptor sets and driver segments: 8 bytes a step (a set with 32-slot texture arrays is several KB, which byte-wise FNV took milliseconds a frame over)
static inline uint64_t fnv(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p; size_t i = 0;
    for (; i + 8 <= n; i += 8) { uint64_t w; memcpy(&w, b + i, 8); h = (h ^ w) * 0x9E3779B97F4A7C15ull; h ^= h >> 29; }
    for (; i < n; i++) { h ^= b[i]; h *= 0x100000001b3ull; }
    return h;
}
static int drv_shared(int st, const vkshader_t *s, int bank, VkBuffer *buf, VkDeviceSize *off) {   // returns 1 if backed by persistent buffer, 0 if transient vk_scratch
    uint8_t d[0x1000]; drv_segment(st, s, bank, d);
    if (st == 5 && bank == 0 && g_dispatch_ind) {
        uint8_t *p = vk_scratch(0x1000, V.props.limits.minUniformBufferOffsetAlignment, buf, off); memcpy(p, d, sizeof d);
        g_c0_dim_buf = *buf; g_c0_dim_off = *off;
        return 0;
    }
    // only the bytes drv_segment can write are hashed (bank 0 ends at 0x648, bank 25 at 64 bytes, the c2 table at 0x968; the rest is always zero): 4 KB was 512 hash steps a segment
    uint32_t hlen = bank == 24 ? 0x800u : bank == 25 ? 64u : bank == 27 ? 256u : bank ? 0x968u : 0x648u;
    uint64_t h = fnv(0xcbf29ce484222325ull ^ (uint64_t)bank, d, hlen);
#if defined(DM_OHOS)
    if (st < 3 && !g_x_nodrvc && persist_set_enabled() && pdrv_init()) {
        unsigned pk = (unsigned)(h & (PDRVC - 1));
        for (unsigned probe = 0; probe < 8; probe++) {
            unsigned idx = (pk + probe) & (PDRVC - 1);
            // The 64-bit content hash alone takes the hit, as the transient cache below always did (g_drvc: h compare, no memcmp):
            // the byte compare of 0x648-0x968 bytes on every lookup was 6.6% of the replay thread in a battle.
            if (g_pdrvc[idx].hlen && g_pdrvc[idx].h == h && g_pdrvc[idx].bank == bank &&
                g_pdrvc[idx].hlen == hlen) {
                *buf = g_pdrv_buf; *off = g_pdrvc[idx].off;
                return 1;
            }
            if (!g_pdrvc[idx].hlen && g_pdrv_used < PDRVC) {
                uint32_t slot_off = g_pdrv_used++ * 0x1000u;
                memcpy(g_pdrv_ptr + slot_off, d, sizeof d);
                g_pdrvc[idx].h = h; g_pdrvc[idx].bank = bank; g_pdrvc[idx].off = slot_off; g_pdrvc[idx].hlen = hlen;
                *buf = g_pdrv_buf; *off = slot_off;
                return 1;
            }
        }
    }
#endif
    unsigned k = (unsigned)(h % DRVC);
    if (g_drvc[k].epoch == g_set_epoch && g_drvc[k].h == h && !g_x_nodrvc) { *buf = g_drvc[k].b; *off = g_drvc[k].o; return 0; }
    uint8_t *p = vk_scratch(0x1000, V.props.limits.minUniformBufferOffsetAlignment, buf, off); memcpy(p, d, sizeof d);
    g_drvc[k].h = h; g_drvc[k].epoch = g_set_epoch; g_drvc[k].b = *buf; g_drvc[k].o = *off;
    return 0;
}
// a constant buffer binding's descriptor (stage_set, set_memo_get): its pool's buffer from the alignment boundary below it, or the shadow of the deferred updates over it
static VkDeviceSize ubo_range(uint64_t n) { return n > V.props.limits.maxUniformBufferRange ? V.props.limits.maxUniformBufferRange : n; }
static int cbuf_desc(int st, const vkshader_t *s, const dmsv_bind *b, VkDescriptorBufferInfo *bi) {   // returns 1 if backed by transient ubd shadow scratch
    const p_bind_buf *u = b->reg >= 0 && b->reg < 16 ? &S.ubo[st][b->reg] : NULL;
    uint64_t n = u && u->size ? (u->size > 65536 ? 65536 : u->size) : 65536; VkBuffer buf; VkDeviceSize off;
    vkpool_t *p = g_var_now != 9 && u && u->addr ? vk_pool_of(u->addr, 1) : NULL;
    if (!p) { *bi = (VkDescriptorBufferInfo){vk_zero_buffer(), 0, ubo_range(65536)}; return 0; }
    vk_pool_ensure(p);
    buf = p->buf; off = u->addr - p->lo; if (off + n > p->hi - p->lo) n = p->hi - p->lo - off;
    ubo_log(s, st, b->reg, u->addr, n);
    if (g_ubolog_key && s->key == g_ubolog_key && p->shadow && off + 64 <= p->hi - p->lo) {
        float m[16]; memcpy(m, (const uint8_t *)p->shadow + off, sizeof m);
        VKLOG("ubo gpu shadow: buf %p off %#llx first16 %.2f %.2f %.2f %.2f | %.2f %.2f %.2f %.2f | %.2f %.2f %.2f %.2f | %.2f %.2f %.2f %.2f", (void *)buf, (unsigned long long)off,
              m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15]);
    }
    int shad = vk_ubd_shadow(u->addr, n, &buf, &off);
    if (shad) { *bi = (VkDescriptorBufferInfo){buf, off, ubo_range(n)}; return shad; }   // deferred updates in it: its shadow
    VkDeviceSize al = V.props.limits.minUniformBufferOffsetAlignment; if (off % al) VKRED_ONCE(40, "uniform buffer at an offset not aligned to %llu", (unsigned long long)al);
    *bi = (VkDescriptorBufferInfo){buf, off - off % al, ubo_range(n + off % al)};
    return 0;
}
// The set a stage's last draw got, and what it was built from. Between two draws most stages change no texture, sampler, image or storage buffer, only
// the offsets of their constant buffers, which go to the bind (dynamic uniform buffers). Then nothing is collected or hashed: the constant buffers alone are
// looked at again, and their buffer and range must be the same (the offset too for one that is not dynamic). It holds within one submission (the sets and
// the driver segments' copies are its own) while the stage's shader, its relevant texture/image/storage-buffer handles and constant-buffer generations, the texture IDs (g_tex_gen),
// sampler IDs (g_samp_gen), memory pools (vk_pool_gen) and the base instance (the driver segment's c0 + 0x644) are unchanged. Images keep the last_use the
// first build gave them: the fence it names is the same for the whole submission. Not for compute (its driver segment holds the dispatch size and its storage
// buffers are marked written), nor for a shader that reads handles or addresses from uniform buffer memory (that memory changes under the same bindings).
// DM_VK_X_NOSETMEMO=1 (live): always collected. DM_VK_X_SETVERIFY=1 (live): one hit in 64 is collected anyway and compared, [RED] on a difference
enum { MEMO_CB = 16 };
typedef struct { vkshader_t *s; uint64_t epoch, bind, ubo, ubd, tex, samp, h, um, im;
#if defined(DM_OHOS)
    uint64_t pgen, last_touch;
#endif
    uint32_t pool, binst, dofs[96]; int ncb; uint8_t ci[MEMO_CB], cpos[MEMO_CB], par; VkDescriptorBufferInfo cd[MEMO_CB]; VkDescriptorSet set; } set_memo_t;   // par: copied-pool slot the set's pool buffers name (double buffering: the other slot's set differs)
#if defined(DM_OHOS)
// 128-bucket x 2-way set-associative memo per stage (256 slots, O(1) lookup) with cross-frame persistent set hits.
// 512 buckets x 4 ways: BRAVELY DEFAULT II (UE 4.24) draws ~43 new descriptor-set combinations a frame at a ~31% memo miss
// (r8fix19-malign build, 2026-12-30): its working set overflowed the 256 slots a stage had, evicting entries that were still recurring. 2048 slots a stage
// (~5 MB) hold it; the lookup keys and the staleness checks are unchanged, so a bigger table only keeps more still-valid entries.
enum { MEMO_BUCKETS = 512, MEMO_ASSOC = 4, MEMO_WAYS = MEMO_BUCKETS * MEMO_ASSOC };
static set_memo_t g_smemo[3][MEMO_WAYS]; static uint8_t g_smemo_tick[3][MEMO_BUCKETS];
#else
// One memo slot per stage held only the last draw's set: a frame that alternates between two shaders on one stage
// (Breath of the Wild alternates several) missed every time, and on this device 134 of 146 stage_set calls a frame
// went to the full collect. Eight slots a stage, LRU by a tick counter, keep the single-slot rule (the epoch, the
// stage's bindings, the texture/sampler/pool generations and the base instance must all match) while catching the
// alternation. Measured before the change (2026-11-16, BOTW): memo 12 hits a frame of 146 calls; collect 1.6 ms
// of a 38 ms frame.
enum { MEMO_WAYS = 8 };
static set_memo_t g_smemo[3][MEMO_WAYS]; static uint8_t g_smemo_tick[3];   // tick: LRU clock, a way is picked by (tick + i) % WAYS
#endif
static struct { uint64_t lookups, hits, misses, probes, refills, bind_same, bind_diff, cbmiss; } g_memo_count[3];
static void memo_prof_report(void) {
    for (int st = 0; st < 3; st++) {
        const __typeof__(g_memo_count[0]) *c = &g_memo_count[st];
        VKLOG("memo stage %d: lookups %llu, hits %llu, probes %llu, misses %llu, cbmiss %llu; refills %llu, bind same %llu, bind diff %llu",
              st, (unsigned long long)c->lookups, (unsigned long long)c->hits,
              (unsigned long long)c->probes, (unsigned long long)c->misses,
              (unsigned long long)c->cbmiss, (unsigned long long)c->refills,
              (unsigned long long)c->bind_same, (unsigned long long)c->bind_diff);
        memset(&g_memo_count[st], 0, sizeof g_memo_count[st]);
    }
}
static uint64_t g_bind_gen[6], g_ubo_gen[6];   // a stage's handles or storage buffers changed (bind_handles_rec, OP_BIND_SSBO), its uniform buffers (OP_BIND_UBO)
uint64_t g_set_memo, g_set_memo_bad;   // memo hits, and differences the verify mode found
extern uint64_t g_ubd_gen; uint32_t vk_pool_gen(void);
static int set_memo_ok(vkshader_t *s) {
    if (!s->setmemo) { int ok = 1, ncb = 0;
        for (int i = 0; i < s->nbind; i++) { const dmsv_bind *b = &s->b[i]; ncb += b->kind == RK_CBUF;
            ok &= b->kind != RK_SBUF_UBO && b->kind != RK_UBO_PTR && b->kind != RK_TEX_UBO && b->kind != RK_IMG_UBO && b->kind != RK_TBUF_UBO && b->samp != RS_UBO && !(b->kind == RK_DRV && (b->reg == 24 || b->reg == 25 || b->reg == 27)) && i < 256; }
        s->setmemo = ok && ncb <= MEMO_CB ? 1 : 2; s->memo_bind_gen = ~0ull; }
    return s->setmemo == 1;
}
static uint64_t memo_bind_hash(int st, vkshader_t *s) {
    uint64_t gen = g_bind_gen[st];
    if (s->memo_bind_gen != gen) {
        uint64_t h = 0xcbf29ce484222325ull;
        for (int i = 0; i < s->nbind; i++) {
            const dmsv_bind *b = &s->b[i];
            h = (h ^ b->kind) * 1099511628211ull;
            h = (h ^ (uint16_t)b->reg) * 1099511628211ull;
            switch (b->samp) {
            case RS_TEX:
                h = (h ^ (b->reg >= 0 && b->reg < 256 ? S.tex_sseq[st][b->reg] : 0)) * 1099511628211ull;
                break;
            case RS_SLOT:
                h = (h ^ (b->samp_arg >= 0 && b->samp_arg < 128 ? S.samp[st][b->samp_arg] : 0)) * 1099511628211ull;
                h = (h ^ (b->samp_arg >= 0 && b->samp_arg < 128 ? S.samp_sseq[st][b->samp_arg] : 0)) * 1099511628211ull;
                break;
            default: break;
            }
            switch (b->kind) {
            case RK_TEX: case RK_TBUF:
                h = (h ^ (b->reg >= 0 && b->reg < 256 ? bound_handle(S.tex[st][b->reg]) : 0)) * 1099511628211ull;
                h = (h ^ (b->reg >= 0 && b->reg < 256 ? S.tex_sseq[st][b->reg] : 0)) * 1099511628211ull;
                break;
            case RK_IMG: case RK_IMG_TBUF:
                h = (h ^ (b->reg >= 0 && b->reg < 32 ? bound_handle(S.img[st][b->reg]) : 0)) * 1099511628211ull;
                break;
            case RK_SBUF: {
                const p_bind_buf *u = b->reg >= 0 && b->reg < 16 ? &S.ssbo[st][b->reg] : NULL;
                h = (h ^ (u ? u->addr : 0)) * 1099511628211ull;
                h = (h ^ (u ? u->size : 0)) * 1099511628211ull;
                break; }
            default: break;
            }
        }
        s->memo_bind_gen = gen; s->memo_bind_hash = h;
    }
    return s->memo_bind_hash;
}
static set_memo_t *set_memo_get(int st, vkshader_t *s, uint32_t *dofs) {
    if (g_memo_prof) g_memo_count[st].lookups++;
    uint64_t bind = memo_bind_hash(st, s);
    set_memo_t *best = NULL;
#if defined(DM_OHOS)
    uint64_t cur_pgen = vk_pframe_set_gen();
    uint32_t bkt = (uint32_t)((((uintptr_t)s >> 4) ^ bind) & (MEMO_BUCKETS - 1));
    int i0 = (int)(bkt * MEMO_ASSOC), i1 = i0 + MEMO_ASSOC;
    for (int i = i0; i < i1; i++) { set_memo_t *m = &g_smemo[st][i];
        if (g_memo_prof) g_memo_count[st].probes++;
        int epoch_ok = (m->epoch == g_set_epoch) ||
                       (m->pgen && m->pgen == cur_pgen && (g_set_epoch - m->last_touch) < 32);
        if (m->s != s || !epoch_ok) continue;
        if (m->bind == bind) { if (g_memo_prof) g_memo_count[st].bind_same++; }
        else { if (g_memo_prof) g_memo_count[st].bind_diff++; continue; }
        if (m->tex != g_tex_gen || m->samp != __atomic_load_n(&g_samp_gen, __ATOMIC_ACQUIRE) || m->pool != vk_pool_gen() || m->binst != g_draw_binst) continue;
        best = m;
        if (m->epoch == g_set_epoch && m->ubo == g_ubo_gen[st] && m->ubd == g_ubd_gen) break;
    }
#else
    for (int i = 0; i < MEMO_WAYS; i++) { set_memo_t *m = &g_smemo[st][i];
        if (g_memo_prof) g_memo_count[st].probes++;
        if (m->s != s || m->epoch != g_set_epoch) continue;
        if (m->bind == bind) { if (g_memo_prof) g_memo_count[st].bind_same++; }
        else { if (g_memo_prof) g_memo_count[st].bind_diff++; continue; }
        if (m->tex != g_tex_gen || m->samp != __atomic_load_n(&g_samp_gen, __ATOMIC_ACQUIRE) || m->pool != vk_pool_gen() || m->binst != g_draw_binst) continue;
        best = m;   // keep the last matching way (the freshest of them is not tracked; a match is a match)
        if (m->ubo == g_ubo_gen[st] && m->ubd == g_ubd_gen) break;   // the constant buffers are the same too: nothing to recheck
    }
#endif
    if (!best) { if (g_memo_prof) g_memo_count[st].misses++; return NULL; }
    set_memo_t *m = best;
    if (m->epoch != g_set_epoch || m->ubo != g_ubo_gen[st] || m->ubd != g_ubd_gen) {   // the constant buffers again: most draws move only their offsets
        for (int c = 0; c < m->ncb; c++) { VkDescriptorBufferInfo d; cbuf_desc(st, s, &s->b[m->ci[c]], &d);
            if (d.buffer != m->cd[c].buffer || d.range != m->cd[c].range || (m->cpos[c] == 0xff && d.offset != m->cd[c].offset)) { if (g_memo_prof) g_memo_count[st].cbmiss++; return NULL; }
            if (m->cpos[c] != 0xff) m->dofs[m->cpos[c]] = (uint32_t)d.offset; }
        m->epoch = g_set_epoch; m->ubo = g_ubo_gen[st]; m->ubd = g_ubd_gen; }
    memcpy(dofs, m->dofs, sizeof *dofs * (size_t)s->ndyn); g_num_um = m->um; g_num_im = m->im;
    if (g_memo_prof) g_memo_count[st].hits++;
    return m;
}
    // dofs (at least s->ndyn entries): the dynamic offsets of the set's dynamic uniform buffers, in binding order as vkCmdBindDescriptorSets takes them
static void vk_gmem_discover(int st, const vkshader_t *s) {
    if (!V.has_bda || !s) return;
    for (int i = 0; i < s->nbind; i++) {
        const dmsv_bind *b = &s->b[i];
        if (b->kind != RK_SBUF && b->kind != RK_UBO_PTR && !(b->kind == RK_SBUF_UBO && b->reg != 252)) continue;
        uint64_t a = 0, n = 0;
        if (b->kind == RK_SBUF && b->reg >= 0 && b->reg < 16) { a = S.ssbo[st][b->reg].addr; n = S.ssbo[st][b->reg].size; }
        else if (b->kind == RK_UBO_PTR && b->reg >= 0 && b->reg < 16) { a = S.ubo[st][b->reg].addr; n = S.ubo[st][b->reg].size; }
        else if (b->kind == RK_SBUF_UBO) { a = (uint64_t)ubo_word(st, b->reg, b->off) | (uint64_t)ubo_word(st, b->reg, b->off + 4) << 32; }
        if (!a) continue;
        vkpool_t *p = vk_pool_of(a, 8);
        if (!p) continue;
        vk_pool_ensure(p);
        uint64_t off = a - p->lo;
        uint64_t avail = p->hi - p->lo - off;
        if (!n || n > avail) n = avail;
        if (n > 4096) n = 4096;
        const uint8_t *sh = p->shadow;
        const uint8_t *src = sh ? (sh + off) : (p->zero_copy ? (const uint8_t *)(uintptr_t)a : NULL);
        if (src) {
            for (uint64_t k = 0; k + 8 <= n; k += 8) {
                uint64_t ptr = 0; memcpy(&ptr, src + k, 8);
                if (ptr >= 0x100000000ull && ptr <= 0x0000ffffffffffffull) vk_gmem_admit_ptr(ptr, s->key);
            }
        }
        if (!(p->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL) && !p->zero_copy) {
            const uint8_t *gsrc = (const uint8_t *)(uintptr_t)a;
            for (uint64_t k = 0; k + 8 <= n; k += 8) {
                uint64_t ptr = 0; memcpy(&ptr, gsrc + k, 8);
                if (ptr >= 0x100000000ull && ptr <= 0x0000ffffffffffffull) vk_gmem_admit_ptr(ptr, s->key);
            }
        }
    }
}
#if defined(DM_OHOS)
// Shared bindless pool array fillers (cached by g_tex_gen / g_samp_gen) + persistent split bindless set cache.
static VkDescriptorImageInfo *ohos_tex_pool_ii(int st, const vkshader_t *s, const dmsv_bind *b, uint32_t cnt, uint64_t *hash_out, VkDescriptorImageInfo **dyn_out) {
    static struct { uint64_t gen, hash, frame; int kind; uint8_t dim, flags, has_seen; uint32_t cnt, filled; VkDescriptorImageInfo *ii; } pcache[16];
    int storage = b->kind == RK_IMG_POOL;
    int ci = -1;
    for (int q = 0; q < 16; q++) {
        if (pcache[q].ii && pcache[q].kind == b->kind && pcache[q].dim == b->dim && pcache[q].flags == b->flags && pcache[q].has_seen == s->has_seen && pcache[q].cnt == cnt) { ci = q; break; }
    }
    if (ci >= 0 && g_var_now != 3 && pcache[ci].gen && pcache[ci].gen == g_tex_gen) {
        if (hash_out) *hash_out = pcache[ci].hash;
        return pcache[ci].ii;
    }
    if (ci < 0) {
        for (int q = 0; q < 16; q++) if (!pcache[q].ii) { ci = q; break; }
        if (ci >= 0) pcache[ci].ii = calloc(cnt, sizeof(VkDescriptorImageInfo));
    }
    VkDescriptorImageInfo *p = (ci >= 0 && pcache[ci].ii) ? pcache[ci].ii : calloc(cnt, sizeof *p);
    if (!p) die("[vk] OOM allocating pool descriptor info (%u)", cnt);
    if (!(ci >= 0 && p == pcache[ci].ii) && dyn_out) *dyn_out = p;
    uint64_t g0 = g_tex_gen, t0_p = tick();
    uint32_t filled = 0;
    VkImageView dummy = vk_dummy_view(b->dim == 0xff ? 1 : b->dim, b->flags & 1, (b->flags & 2) != 0, storage, 0);
    int arr = b->flags & 1;
    int use_seen = V.has_frag_atomics && !(getenv("DM_VK_SEEN_ALL") && atoi(getenv("DM_VK_SEEN_ALL")));
    for (uint32_t k = 0; k < cnt; k++) {
        const view_t *v = NULL; const tex_t *t = NULL; vkimg_t *im = NULL; VkImageView iv = VK_NULL_HANDLE;
        if (k && g_var_now != 3) {
            vk_pool_life_rlock();
            if (vk_tex_by_id((int)k, &v, &t) && t &&
                (!t->pool || t->pool->magic == MAGIC('P', 'O', 'O', 'L'))) {
                int tg = t->d.target;
                int ok_tg = (b->dim == 0xff) ? (tg != NVN_TEXTURE_TARGET_BUFFER) :
                            (b->dim == 0) ? (arr ? tg == NVN_TEXTURE_TARGET_1D_ARRAY : tg == NVN_TEXTURE_TARGET_1D) :
                            (b->dim == 1) ? (arr ? tg == NVN_TEXTURE_TARGET_2D_ARRAY : (tg == NVN_TEXTURE_TARGET_2D || tg == NVN_TEXTURE_TARGET_RECTANGLE)) :
                            (b->dim == 2) ? (tg == NVN_TEXTURE_TARGET_3D) :
                            (b->dim == 3) ? (arr ? tg == NVN_TEXTURE_TARGET_CUBEMAP_ARRAY : (tg == NVN_TEXTURE_TARGET_CUBEMAP || (tg == NVN_TEXTURE_TARGET_2D_ARRAY && t->d.depth >= 6 && t->d.depth % 6 == 0 && t->d.width == t->d.height))) : 0;
                int allow_mat = !use_seen || vk_seen_is_set(k) || vk_tex_is_live(t);
                if (!allow_mat && !s->has_seen && t->L.size <= (4u << 20)) {
                    const vkfmt_t *tf = vk_fmt(t->d.format);
                    if (tf && !tf->dec) allow_mat = 1;
                }
                if (ok_tg && (!storage || t->d.samples <= 1) && allow_mat) {
                    iv = (storage && b->fmt) ? vk_tex_view_fmt(t, v, b->dim, arr, 0, spv_img_vkfmt(b->fmt), &im)
                                             : vk_tex_view(t, v, b->dim, arr, 0, &im);
                    if (storage && im && !(im->usage & VK_IMAGE_USAGE_STORAGE_BIT)) { iv = VK_NULL_HANDLE; im = NULL; }
                    if (iv) filled++;
                    if (storage && im && !im->packaged) { im->gpu_w = 1; img_col_dirty(im); }
                    if (im) im->last_use = mtl_last_fence() + 1;
                }
            }
            vk_pool_life_runlock();
        }
        p[k] = (VkDescriptorImageInfo){VK_NULL_HANDLE, iv ? iv : dummy, VK_IMAGE_LAYOUT_GENERAL};
    }
    uint64_t ph = fnv(0xcbf29ce484222325ull, p, sizeof *p * cnt);
    if (ci >= 0 && p == pcache[ci].ii) {
        pcache[ci].kind = b->kind; pcache[ci].dim = b->dim; pcache[ci].flags = b->flags; pcache[ci].has_seen = s->has_seen; pcache[ci].cnt = cnt;
        pcache[ci].filled = filled; pcache[ci].hash = ph; pcache[ci].frame = g_tex_frame;
        pcache[ci].gen = (g_var_now != 3 && g_tex_gen == g0) ? g0 : 0;
        static int pflog;
        if (pflog++ < 24) VKLOG("[pool-fill] st=%d sh=%016llx seen=%d kind=%d dim=%u arr=%d cnt=%u filled=%u in %.1f ms (gen %llu->%llu)",
                                st, (unsigned long long)s->key, s->has_seen, b->kind, b->dim, arr, cnt, filled, (tick() - t0_p) / 1e6, (unsigned long long)g0, (unsigned long long)g_tex_gen);
    }
    if (hash_out) *hash_out = ph;
    return p;
}
static VkDescriptorImageInfo *ohos_samp_pool_ii(uint32_t cnt, uint64_t *hash_out) {
    static struct { uint64_t gen, hash; uint32_t cnt; VkDescriptorImageInfo *ii; } scache;
    uint64_t sg = __atomic_load_n(&g_samp_gen, __ATOMIC_ACQUIRE);
    if (scache.ii && scache.cnt == cnt && scache.gen == sg) {
        if (hash_out) *hash_out = scache.hash;
        return scache.ii;
    }
    if (!scache.ii || scache.cnt != cnt) { free(scache.ii); scache.ii = calloc(cnt, sizeof(VkDescriptorImageInfo)); scache.cnt = cnt; }
    VkDescriptorImageInfo *p = scache.ii;
    if (!p) die("[vk] OOM allocating sampler pool info (%u)", cnt);
    VkSampler dummy = vk_dummy_sampler();
    for (uint32_t k = 0; k < cnt; k++) {
        VkSampler sm = k ? samp_cached((int)k) : VK_NULL_HANDLE;
        p[k] = (VkDescriptorImageInfo){sm ? sm : dummy, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_GENERAL};
    }
    scache.hash = fnv(0xcbf29ce484222325ull, p, sizeof *p * cnt);
    scache.gen = sg;
    if (hash_out) *hash_out = scache.hash;
    return p;
}
static VkDescriptorSet empty_set_for(VkDescriptorSetLayout dsl) {
    static VkDescriptorSetLayout g_edsl; static VkDescriptorSet g_eset;
    if (g_eset && g_edsl == dsl) return g_eset;
    VkDescriptorSet s = vk_alloc_persist_set(dsl, NULL);
    g_edsl = dsl; g_eset = s;
    return s;
}
static VkDescriptorSet stage_pool_set(int st, vkshader_t *s) {
    enum { BSET_CAP = 64, BRET_CAP = 512 };
    static struct { uint64_t sig, tgen, sgen, last_fence; int dummy; VkDescriptorSetLayout dsl; VkDescriptorSet set; VkDescriptorPool dp; } g_bset[BSET_CAP];
    static struct { VkDescriptorPool dp; VkDescriptorSet set; VkDescriptorSetLayout dsl; uint64_t last_fence; } g_bret[BRET_CAP];
    static int g_nbret, g_bset_rr;
    uint64_t tgen = g_tex_gen, sgen = __atomic_load_n(&g_samp_gen, __ATOMIC_ACQUIRE);
    int dummy = (g_var_now == 3);
    int match = -1, empty = -1;
    for (int i = 0; i < BSET_CAP; i++) {
        if (g_bset[i].sig == s->pool_sig) {
            if (g_bset[i].tgen == tgen && g_bset[i].sgen == sgen && g_bset[i].dummy == dummy && g_bset[i].set) {
                g_bset[i].last_fence = mtl_last_fence() + 1;
                g_set_hits++;
                return g_bset[i].set;
            }
            match = i; break;
        }
        if (empty < 0 && !g_bset[i].sig) empty = i;
    }
    // Sweep completed retired sets back into their persistent descriptor pools.
    uint64_t done = vk_fence_done();
    int wret = 0;
    for (int i = 0; i < g_nbret; i++) {
        if (g_bret[i].last_fence <= done) vk_free_persist_set(g_bret[i].dp, g_bret[i].set, g_bret[i].dsl);
        else g_bret[wret++] = g_bret[i];
    }
    g_nbret = wret;
    int slot = match >= 0 ? match : (empty >= 0 ? empty : (g_bset_rr++ % BSET_CAP));
    if (g_bset[slot].set) {
        if (g_nbret < BRET_CAP) g_bret[g_nbret++] = (__typeof__(g_bret[0])){g_bset[slot].dp, g_bset[slot].set, g_bset[slot].dsl, g_bset[slot].last_fence};
        g_bset[slot].set = VK_NULL_HANDLE;
    }
    uint64_t tb0 = tick();
    VkDescriptorPool dp = VK_NULL_HANDLE;
    VkDescriptorSet set = vk_alloc_persist_set(s->pool_dsl, &dp);
    VkWriteDescriptorSet w[64]; VkDescriptorBufferInfo bi[1]; uint32_t nw = 0;
    VkDescriptorImageInfo *dyn_ii[16]; int ndyn_ii = 0;
    for (int i = 0; i < s->nbind && nw < 64; i++) {
        const dmsv_bind *b = &s->b[i];
        if (b->kind != RK_TEX_POOL && b->kind != RK_IMG_POOL && b->kind != RK_SAMP_POOL) continue;
        VkWriteDescriptorSet *wr = &w[nw]; memset(wr, 0, sizeof *wr);
        wr->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; wr->dstSet = set; wr->dstBinding = b->binding;
        uint32_t cnt = vk_pool_cap(b->kind, b->count);
        if (b->kind == RK_SAMP_POOL) {
            wr->pImageInfo = ohos_samp_pool_ii(cnt, NULL);
            wr->descriptorCount = cnt;
            wr->descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        } else {
            VkDescriptorImageInfo *d = NULL;
            wr->pImageInfo = ohos_tex_pool_ii(st, s, b, cnt, NULL, &d);
            if (d && ndyn_ii < 16) dyn_ii[ndyn_ii++] = d;
            wr->descriptorCount = cnt;
            wr->descriptorType = (b->kind == RK_IMG_POOL) ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        }
        nw++;
    }
    if (s->has_seen && nw < 64) {
        VkWriteDescriptorSet *wr = &w[nw]; memset(wr, 0, sizeof *wr);
        wr->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; wr->dstSet = set; wr->dstBinding = s->seen_binding;
        wr->descriptorCount = 1; wr->descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        bi[0] = (VkDescriptorBufferInfo){vk_seen_buffer(), 0, (VkDeviceSize)VK_SEEN_CAP * 4};
        wr->pBufferInfo = &bi[0];
        nw++;
    }
    if (nw) {
        if (g_x_batchw) vkUpdateDescriptorSets(V.dev, nw, w, 0, NULL);
        else for (uint32_t i = 0; i < nw; i++) vkUpdateDescriptorSets(V.dev, 1, &w[i], 0, NULL);
    }
    for (int j = 0; j < ndyn_ii; j++) free(dyn_ii[j]);
    g_set_new++;
    g_ns_set_new += tick() - tb0;
    uint64_t tgen_now = g_tex_gen;
    g_bset[slot] = (__typeof__(g_bset[0])){s->pool_sig, (tgen_now == tgen ? tgen : 0), sgen, mtl_last_fence() + 1, dummy, s->pool_dsl, set, dp};
    return set;
}
#endif
static VkDescriptorSet stage_set(int st, vkshader_t *s, uint32_t *dofs) {
    int memo = st < 3 && !g_x_nosetmemo && !g_tracing && !g_var_now && !g_x_nosetc && !g_x_nodrvc && !g_ubolog_key && g_td_off < 0
#if defined(DM_OHOS)
               && !P_nfb
#endif
               && set_memo_ok(s), verify = 0;
    uint32_t vd[96]; uint64_t vum = 0, vim = 0;   // verify: what the memo gave
    set_memo_t *hit = memo ? set_memo_get(st, s, dofs) : NULL;
    if (hit) { static unsigned nv; if (!g_x_setverify || ++nv % 64) { g_set_memo++; return hit->set; }
        verify = 1; memcpy(vd, dofs, sizeof *dofs * (size_t)s->ndyn); vum = g_num_um; vim = g_num_im; }
    uint64_t gtex = g_tex_gen, gsamp = __atomic_load_n(&g_samp_gen, __ATOMIC_ACQUIRE); uint32_t gpool = vk_pool_gen();   // before collecting: a change racing it (game thread) leaves the memo outdated
    VkDescriptorSet set = VK_NULL_HANDLE; struct { uint32_t b, o; int i; } dp[96]; int nd = 0; uint64_t tb0 = tick();
    VkWriteDescriptorSet w[96]; VkDescriptorBufferInfo bi[96]; VkDescriptorImageInfo ii[96 * 4]; VkBufferView bv[96]; uint32_t nw = 0, nii = 0;
    VkDescriptorImageInfo *dyn_ii[16]; int ndyn_ii = 0;
    uint64_t pre_h[96]; uint8_t has_pre_h[96]; memset(has_pre_h, 0, sizeof has_pre_h);
    int ncb = 0; uint8_t mci[MEMO_CB]; VkDescriptorBufferInfo mcd[MEMO_CB];   // the constant buffers, for the memo
#if defined(DM_OHOS)
    int persist = st < 3 && !g_tracing && !g_x_nosetc && !g_var_now && !P_nfb && !s->has_seen && persist_set_enabled();
    uint64_t set_pgen = 0;
#endif
    g_num_um = g_num_im = 0;
    for (int i = 0; i < s->nbind && nw < 96; i++) {
        const dmsv_bind *b = &s->b[i];
#if defined(DM_OHOS)
        if (s->pool_set >= 0 && (b->kind == RK_TEX_POOL || b->kind == RK_IMG_POOL || b->kind == RK_SAMP_POOL)) continue;
#endif
        VkWriteDescriptorSet *wr = &w[nw]; memset(wr, 0, sizeof *wr);
        wr->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; wr->dstSet = set; wr->dstBinding = b->binding; wr->descriptorCount = 1;
        VkBuffer buf; VkDeviceSize off, len;
        switch (b->kind) {
        case RK_SUPPORT: bi[nw] = (VkDescriptorBufferInfo){vk_support_buffer(), 0, ubo_range(65536)}; break;
        case RK_C1: {
            vk_shader_c1(s, &buf, &off, &len); bi[nw] = (VkDescriptorBufferInfo){buf, off, len};
            if (g_ubolog_key && s->key == g_ubolog_key && g_ubolog_n > 0) {
                g_ubolog_n--;
                uint32_t cn = s->c1_len / 4;
                for (uint32_t i0 = 0; i0 < cn; i0 += 48) {
                    char t2[900]; int k2 = 0;
                    for (uint32_t i = i0; i < cn && i < i0 + 48; i++) { float v; memcpy(&v, s->c1 + 4 * i, 4); k2 += snprintf(t2 + k2, sizeof t2 - k2, "%s%g", i == i0 ? "" : " ", v); }
                    VKLOG("c1full: present %llu stage %d f%u: %s", (unsigned long long)g_tex_frame, st, i0, t2);
                }
            }
            break; }
        case RK_CBUF: {
            int shad = cbuf_desc(st, s, b, &bi[nw]);
#if defined(DM_OHOS)
            if (shad == 1 || (shad == 2 && !s->dyn[i])) persist = 0;
#else
            (void)shad;
#endif
            if (ncb < MEMO_CB) { mci[ncb] = (uint8_t)i; mcd[ncb++] = bi[nw]; } break; }
        case RK_DRV: {
            VkBuffer sb; VkDeviceSize so;
            int pdrv = drv_shared(st, s, b->reg, &sb, &so);
#if defined(DM_OHOS)
            if (!pdrv) persist = 0;
#else
            (void)pdrv;
#endif
            if (g_ubolog_key && s->key == g_ubolog_key && g_ubolog_n > 0) {
                static uint8_t db[0x1000]; drv_segment(st, s, b->reg, db); g_ubolog_n--;
                char t[3000]; int k = 0;
                for (int q = 0; q < (int)sizeof db / 4 && k < (int)sizeof t - 24; q++) {
                    float v; memcpy(&v, db + 4 * q, 4);
                    if (v == 0.0f && q > 31) continue;
                    k += snprintf(t + k, sizeof t - k, " %d:%g", q, v);
                }
                VKLOG("ubodrv: present %llu pass %d stage %d bank %d: %s", (unsigned long long)g_tex_frame, g_sub_pass - 1, st, b->reg, t);
            }
            bi[nw] = (VkDescriptorBufferInfo){sb, so, 0x1000}; break; }
        case RK_SBUF: case RK_UBO_PTR: case RK_SBUF_UBO: {
            if (b->kind == RK_SBUF_UBO && b->reg == 252) {
                if (b->off == 0) vk_gmem_discover(st, s);
                VkDeviceSize gsz = 0;
                VkBuffer gb = (b->off == 4) ? vk_gmem_log(&gsz) : vk_gmem_map(&gsz);
                if (gb) { bi[nw] = (VkDescriptorBufferInfo){gb, 0, gsz}; break; }
            }
            uint64_t a = 0, n = 0;
            if (b->kind == RK_SBUF && b->reg >= 0 && b->reg < 16) { a = S.ssbo[st][b->reg].addr; n = S.ssbo[st][b->reg].size; }
            else if (b->kind == RK_UBO_PTR && b->reg >= 0 && b->reg < 16) { a = S.ubo[st][b->reg].addr; n = S.ubo[st][b->reg].size; }
            else if (b->kind == RK_SBUF_UBO) { a = (uint64_t)ubo_word(st, b->reg, b->off) | (uint64_t)ubo_word(st, b->reg, b->off + 4) << 32; }
            vkpool_t *p = a ? vk_pool_of(a, 1) : NULL;
            if (p) { vk_pool_ensure(p); buf = p->buf; off = a - p->lo; if (!n || off + n > p->hi - p->lo) n = p->hi - p->lo - off;
                // bound from the 256-byte boundary below it (SB_ALIGN; matches Maleoon's minStorageBufferOffsetAlignment=256).
                // On OHOS, spv_sbuf_lead_offset() adds bank 27's `before = (off % 256) >> 2` word lead to every bounded SSBO index.
                const VkDeviceSize al = SB_ALIGN; if (V.props.limits.minStorageBufferOffsetAlignment > al) VKRED_ONCE(41, "storage buffer alignment %llu above %llu", (unsigned long long)V.props.limits.minStorageBufferOffsetAlignment, (unsigned long long)al);
                bi[nw] = (VkDescriptorBufferInfo){buf, off - off % al, n + off % al};
#if defined(DM_OHOS)
                if (st == 5 && b->kind != RK_UBO_PTR && (i >= 64 || ((s->sb_rw_mask >> i) & 1))) {
                    // Large multi-MB compute SSBOs (skinning/culling/meshlet outputs) are GPU-to-GPU; copying 50+ MB/frame
                    // back from uncached HOST_VISIBLE shadow memory stalls every frame ~300 ms and triggers hot-block re-sync.
                    static int cs_cb_max = -1;
                    if (cs_cb_max < 0) {
                        const char *ea = getenv("DM_VK_CB_ALL"), *em = getenv("DM_VK_CB_CS_MAX_KB");
                        cs_cb_max = (ea && atoi(ea)) ? 0 : (em && *em ? atoi(em) : 256);
                    }
                    if (!cs_cb_max || n <= (uint64_t)cs_cb_max * 1024ull) {
                        void vk_gpu_wrote(uint64_t a, uint64_t n);
                        vk_gpu_wrote(a, n);
                    }
                }   // only SPIR-V-written compute SSBOs
#else
                if (st == 5 && b->kind != RK_UBO_PTR) { void vk_gpu_wrote(uint64_t a, uint64_t n); vk_gpu_wrote(a, n); }   // a dispatch's storage buffers: taken as written
#endif
            } else bi[nw] = (VkDescriptorBufferInfo){vk_zero_buffer(), 0, ubo_range(65536)};
            break; }
        case RK_TEX: case RK_TEX_UBO: case RK_TEX_C2A: {
            int cnt = b->count ? b->count : 32; if (nii + (uint32_t)cnt > sizeof ii / sizeof *ii) cnt = 1;
            for (int k = 0; k < cnt; k++) {
                uint64_t h = b->kind == RK_TEX ? (b->reg >= 0 && b->reg < 256 ? bound_handle(S.tex[st][b->reg]) : 0) :
                             b->kind == RK_TEX_UBO ? bound_handle(ubo_word(st, b->reg, b->off + 8 * k)) : (b->off >= 0 ? c2_handle(st, b->off + 8 * k) : 0);
                g_tex_sseq = b->kind == RK_TEX && b->reg >= 0 && b->reg < 256 ? S.tex_sseq[st][b->reg] : 0;
                int num = tex_desc_for(st, b, h, &ii[nii + k], 0);
                if (num && i < 64) { if (num == 1) g_num_um |= 1ull << i; else g_num_im |= 1ull << i; }
            }
            wr->pImageInfo = &ii[nii]; nii += (uint32_t)cnt; wr->descriptorCount = (uint32_t)cnt; wr->descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; nw++;
            continue; }
        case RK_TEX_POOL: case RK_IMG_POOL: {
            uint32_t cnt = vk_pool_cap(b->kind, b->count);
            int storage = b->kind == RK_IMG_POOL;
#if defined(DM_OHOS)
            persist = 0;
            uint64_t ph = 0; VkDescriptorImageInfo *d = NULL;
            wr->pImageInfo = ohos_tex_pool_ii(st, s, b, cnt, &ph, &d);
            if (d && ndyn_ii < 16) dyn_ii[ndyn_ii++] = d;
            wr->descriptorCount = cnt;
            wr->descriptorType = storage ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            pre_h[nw] = ph; has_pre_h[nw] = 1;
            nw++;
            continue;
#else
            VkDescriptorImageInfo *p = calloc(cnt, sizeof *p);
            if (!p) die("[vk] OOM allocating pool descriptor info (%u)", cnt);
            if (ndyn_ii < 16) dyn_ii[ndyn_ii++] = p;
            VkImageView dummy = vk_dummy_view(b->dim == 0xff ? 1 : b->dim, b->flags & 1, (b->flags & 2) != 0, storage, 0);
            for (uint32_t k = 0; k < cnt; k++) {
                const view_t *v = NULL; const tex_t *t = NULL; vkimg_t *im = NULL; VkImageView iv = VK_NULL_HANDLE;
                if (k && g_var_now != 3 && vk_tex_by_id((int)k, &v, &t) && t) {
                    iv = vk_tex_view(t, v, b->dim, b->flags & 1, 0, &im);
                    if (storage && im) { im->gpu_w = 1; img_col_dirty(im); }
        if (storage && g_x_logfs && S.sh[1] && S.sh[1]->key == g_x_logfs)   // storage image bind: which image, its format, the shader's declared format and the view actually bound
            VKLOG("  logfs image: binding %d tid %d image %p fmt %d sfmt %d (vk %d) usage %#x storage %d -> view %p (%s)",
                  b->binding, tid, (void *)im, im ? im->fmt : -1, sfmt, sfmt ? (int)spv_img_vkfmt(sfmt) : -1, im ? im->usage : 0u,
                  im ? (im->usage & VK_IMAGE_USAGE_STORAGE_BIT ? 1 : 0) : -1, (void *)ii->imageView, ii->imageView ? "bound" : "DUMMY");
                    if (im) im->last_use = mtl_last_fence() + 1;
                }
                p[k] = (VkDescriptorImageInfo){VK_NULL_HANDLE, iv ? iv : dummy, VK_IMAGE_LAYOUT_GENERAL};
            }
            wr->pImageInfo = p; wr->descriptorCount = cnt;
            wr->descriptorType = storage ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            nw++;
            continue;
#endif
            }
        case RK_SAMP_POOL: {
            uint32_t cnt = vk_pool_cap(RK_SAMP_POOL, b->count);
#if defined(DM_OHOS)
            persist = 0;
            uint64_t sh = 0;
            wr->pImageInfo = ohos_samp_pool_ii(cnt, &sh);
            wr->descriptorCount = cnt;
            wr->descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
            pre_h[nw] = sh; has_pre_h[nw] = 1;
            nw++;
            continue;
#else
            VkDescriptorImageInfo *p = calloc(cnt, sizeof *p);
            if (!p) die("[vk] OOM allocating sampler pool info (%u)", cnt);
            if (ndyn_ii < 16) dyn_ii[ndyn_ii++] = p;
            VkSampler dummy = vk_dummy_sampler();
            for (uint32_t k = 0; k < cnt; k++) {
                VkSampler sm = k ? samp_cached((int)k) : VK_NULL_HANDLE;
                p[k] = (VkDescriptorImageInfo){sm ? sm : dummy, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_GENERAL};
            }
            wr->pImageInfo = p; wr->descriptorCount = cnt;
            wr->descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
            nw++;
            continue;
#endif
            }
        case RK_IMG: case RK_IMG_UBO: {
#if defined(DM_OHOS)
            persist = 0;
#endif
            uint64_t h = b->kind == RK_IMG ? (b->reg >= 0 && b->reg < 32 ? bound_handle(S.img[st][b->reg]) : 0) : bound_handle(ubo_word(st, b->reg, b->off));
            tex_desc_for(st, b, h, &ii[nii], 1); wr->pImageInfo = &ii[nii++]; wr->descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; nw++;
            continue; }
        case RK_TBUF: case RK_TBUF_UBO: case RK_IMG_TBUF: {
            uint64_t h = b->kind == RK_TBUF ? (b->reg >= 0 && b->reg < 256 ? bound_handle(S.tex[st][b->reg]) : 0) : b->kind == RK_IMG_TBUF ? (b->reg >= 0 && b->reg < 32 ? bound_handle(S.img[st][b->reg]) : 0) : bound_handle(ubo_word(st, b->reg, b->off));
            const view_t *v; const tex_t *t = NULL; int tid = (int)(h & 0xfffff);
            bv[nw] = tid && vk_tex_by_id(tid, &v, &t) && t && t->d.target == NVN_TEXTURE_TARGET_BUFFER ? vk_tbuf_view(t) : VK_NULL_HANDLE;
            if (!bv[nw]) bv[nw] = vk_dummy_tbuf(b->kind == RK_IMG_TBUF);
            else if (b->kind != RK_IMG_TBUF && i < 64) { int num = view_num(t, NULL); if (num == 1) g_num_um |= 1ull << i; else if (num == 2) g_num_im |= 1ull << i; }   // texel buffers read their words alike
            wr->pTexelBufferView = &bv[nw]; wr->descriptorType = b->kind == RK_IMG_TBUF ? VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER; nw++;
            continue; }
        default: {   // unknown: the descriptor type it was declared with, filled with what reads zero
            if (b->desc == RD_UBO || b->desc == RD_SSBO) bi[nw] = (VkDescriptorBufferInfo){vk_zero_buffer(), 0, ubo_range(65536)};
            else if (b->desc == RD_SAMPLED || b->desc == RD_STORAGE) {
                ii[nii] = (VkDescriptorImageInfo){b->desc == RD_SAMPLED ? vk_dummy_sampler() : VK_NULL_HANDLE, vk_dummy_view(b->dim == 0xff ? 1 : b->dim, b->flags & 1, (b->flags & 2) != 0, b->desc == RD_STORAGE, 0), VK_IMAGE_LAYOUT_GENERAL};
                int cnt = b->count ? b->count : 32; for (int k = 1; k < cnt && nii + k < sizeof ii / sizeof *ii; k++) ii[nii + k] = ii[nii];
                wr->pImageInfo = &ii[nii]; nii += (uint32_t)cnt; wr->descriptorCount = (uint32_t)cnt;
                wr->descriptorType = b->desc == RD_SAMPLED ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; nw++; continue;
            } else if (b->desc == RD_TBUF || b->desc == RD_STORAGE_TBUF) { bv[nw] = vk_dummy_tbuf(b->desc == RD_STORAGE_TBUF); wr->pTexelBufferView = &bv[nw];
                wr->descriptorType = b->desc == RD_TBUF ? VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER; nw++; continue; }
            else continue;
        }
        }
        wr->pBufferInfo = &bi[nw]; wr->descriptorType = b->desc == RD_SSBO ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        if (s->dyn[i]) {   // the offset goes to the bind, so the set's content (and its reuse) does not depend on it
            if (bi[nw].offset > UINT32_MAX) VKRED_ONCE(42, "dynamic uniform buffer offset past 4 GB");
            int j = nd++; while (j > 0 && dp[j - 1].b > b->binding) { dp[j] = dp[j - 1]; j--; }
            dp[j].b = b->binding; dp[j].o = (uint32_t)bi[nw].offset; dp[j].i = i; bi[nw].offset = 0;
            wr->descriptorType = s->dyn[i] == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        }
        nw++;
    }
#if defined(DM_OHOS)
    if (s->has_seen && s->pool_set < 0 && nw < 96) {
        VkWriteDescriptorSet *wr = &w[nw]; memset(wr, 0, sizeof *wr);
        wr->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; wr->dstSet = set; wr->dstBinding = s->seen_binding;
        wr->descriptorCount = 1; wr->descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        bi[nw] = (VkDescriptorBufferInfo){vk_seen_buffer(), 0, (VkDeviceSize)VK_SEEN_CAP * 4};
        wr->pBufferInfo = &bi[nw];
        nw++;
    }
#endif
    for (int j = 0; j < nd; j++) dofs[j] = dp[j].o;
    if (g_tracing) for (int j = 0; j < nd; j++) VKLOG("  stage %d binding %u: dynamic offset %u", st, dp[j].b, dp[j].o);
    if (g_tracing) for (uint32_t i = 0; i < nw; i++) {   // the refused draw (bisection): every descriptor it is given
        const VkWriteDescriptorSet *x = &w[i];
        if (x->pBufferInfo) VKLOG("  stage %d binding %u type %d: buffer %p +%llu size %llu", st, x->dstBinding, x->descriptorType, (void *)x->pBufferInfo->buffer, (unsigned long long)x->pBufferInfo->offset, (unsigned long long)x->pBufferInfo->range);
        else if (x->pImageInfo) for (uint32_t k = 0; k < x->descriptorCount && k < 4; k++) VKLOG("  stage %d binding %u[%u] type %d: view %p sampler %p", st, x->dstBinding, k, x->descriptorType, (void *)x->pImageInfo[k].imageView, (void *)x->pImageInfo[k].sampler);
        else if (x->pTexelBufferView) VKLOG("  stage %d binding %u type %d: texel buffer view %p", st, x->dstBinding, x->descriptorType, (void *)x->pTexelBufferView[0]);
    }
    // the set's content, then an earlier identical set of this submission or a new one
    uint64_t tb1 = tick(); g_ns_set_build += tb1 - tb0;
    uint64_t h = fnv(0xcbf29ce484222325ull, &s->dsl, sizeof s->dsl);
    for (uint32_t i = 0; i < nw; i++) {
        const VkWriteDescriptorSet *x = &w[i]; h = fnv(h, &x->dstBinding, 4); h = fnv(h, &x->descriptorType, 4); h = fnv(h, &x->descriptorCount, 4);
        if (x->pBufferInfo) h = fnv(h, x->pBufferInfo, sizeof *x->pBufferInfo);
        else if (has_pre_h[i]) h = fnv(h, &pre_h[i], sizeof pre_h[i]);
        else if (x->pImageInfo) h = fnv(h, x->pImageInfo, sizeof *x->pImageInfo * x->descriptorCount);
        else if (x->pTexelBufferView) h = fnv(h, x->pTexelBufferView, sizeof *x->pTexelBufferView);
    }
    unsigned k = (unsigned)(h % SETC); uint64_t tb2 = tick(); g_ns_set_hash += tb2 - tb1;
#if defined(DM_OHOS)
    if (persist) {
        uint64_t pg = vk_pframe_set_gen();
        unsigned pk = (unsigned)(h & (PSETC - 1));
        if (g_psetc[pk].pgen == pg && g_psetc[pk].h == h && g_psetc[pk].l == s->dsl) {
            g_set_hits++; set = g_psetc[pk].set; set_pgen = pg;
        } else {
            set = vk_pframe_set_alloc(s->dsl, &set_pgen);
            if (set) {
                g_set_new++;
                for (uint32_t i = 0; i < nw; i++) w[i].dstSet = set;
                if (g_x_batchw) vkUpdateDescriptorSets(V.dev, nw, w, 0, NULL);
                else for (uint32_t i = 0; i < nw; i++) vkUpdateDescriptorSets(V.dev, 1, &w[i], 0, NULL);
                g_psetc[pk].h = h; g_psetc[pk].pgen = set_pgen; g_psetc[pk].l = s->dsl; g_psetc[pk].set = set;
                g_ns_set_new += tick() - tb2;
            }
        }
    }
    if (!set) {
#endif
    if (g_setc[k].epoch == g_set_epoch && g_setc[k].h == h && g_setc[k].l == s->dsl && !g_tracing && !g_x_nosetc) { g_set_hits++; set = g_setc[k].set; }
    else { set = vk_alloc_set(s->dsl); g_set_new++;
        for (uint32_t i = 0; i < nw; i++) w[i].dstSet = set;
        if (g_x_batchw) vkUpdateDescriptorSets(V.dev, nw, w, 0, NULL);   // one call for the whole set (the per-write loop cost ~16 ms/frame in driver calls)
        else for (uint32_t i = 0; i < nw; i++) vkUpdateDescriptorSets(V.dev, 1, &w[i], 0, NULL);   // Maleoon drops later writes in a multi-descriptor update (A/B fallback)
        g_setc[k].h = h; g_setc[k].epoch = g_set_epoch; g_setc[k].l = s->dsl; g_setc[k].set = set; g_ns_set_new += tick() - tb2; }
#if defined(DM_OHOS)
    }
#endif
    // verify: the same content (hash), integer-texel bindings and dynamic offsets as the memo gave. A lone difference in dofs alone can be a driver segment
    // copied again after its g_drvc entry was taken by another (the memo's copy is as good); anything repeated is a dependency the memo misses
    if (verify && (h != hit->h || g_num_um != vum || g_num_im != vim || memcmp(vd, dofs, sizeof *dofs * (size_t)s->ndyn))) { g_set_memo_bad++; static int n;
        if (n++ < 20) VKLOG("[RED] descriptor set memo: stage %d shader %016llx: a fresh set differs from the memo's (hash %016llx / %016llx, um %#llx / %#llx, im %#llx / %#llx, dynamic offsets %s)", st, (unsigned long long)s->key,
                            (unsigned long long)h, (unsigned long long)hit->h, (unsigned long long)g_num_um, (unsigned long long)vum, (unsigned long long)g_num_im, (unsigned long long)vim, memcmp(vd, dofs, sizeof *dofs * (size_t)s->ndyn) ? "differ" : "same"); }
    if (memo) {
        if (g_memo_prof) g_memo_count[st].refills++;
#if defined(DM_OHOS)
        uint32_t bkt = (uint32_t)((((uintptr_t)s >> 4) ^ s->memo_bind_hash) & (MEMO_BUCKETS - 1));
        int i0 = (int)(bkt * MEMO_ASSOC), i1 = i0 + MEMO_ASSOC;
        set_memo_t *m = NULL;
        for (int i = i0; i < i1; i++) {
            set_memo_t *v = &g_smemo[st][i];
            if (v->s == s && v->bind == s->memo_bind_hash) { m = v; break; }
        }
        if (!m) { m = &g_smemo[st][i0 + (g_smemo_tick[st][bkt]++ & (MEMO_ASSOC - 1))]; }
        m->s = s; m->epoch = g_set_epoch; m->pgen = set_pgen; m->last_touch = g_set_epoch;
#else
        // The way to fill: the one this shader last used (its bindings may differ only in the constant buffers' offsets,
        // which the memo's dofs path handles), else the round-robin slot. A hit's way is reused so a shader keeps its own
        // slot while other shaders take the others; a miss walks the tick, so eight shaders alternating on one stage each
        // keep their sets instead of evicting one another.
        set_memo_t *m = NULL;
        for (int i = 0; i < MEMO_WAYS; i++) {
            set_memo_t *v = &g_smemo[st][i];
            if (v->s != s || v->epoch != g_set_epoch) continue;
            if (!m || v->bind != s->memo_bind_hash) m = v;
        }
        if (!m) { m = &g_smemo[st][g_smemo_tick[st]++ % MEMO_WAYS]; }
        m->s = s; m->epoch = g_set_epoch;
#endif
        m->bind = s->memo_bind_hash; m->ubo = g_ubo_gen[st]; m->ubd = g_ubd_gen; m->tex = gtex; m->samp = gsamp; m->pool = gpool; m->binst = g_draw_binst;
        m->h = h; m->um = g_num_um; m->im = g_num_im; m->set = set; memcpy(m->dofs, dofs, sizeof *dofs * (size_t)s->ndyn); m->ncb = ncb; memcpy(m->ci, mci, (size_t)ncb); memcpy(m->cd, mcd, sizeof *mcd * (size_t)ncb);
        for (int c = 0; c < ncb; c++) { m->cpos[c] = 0xff; for (int j = 0; j < nd; j++) if (dp[j].i == mci[c]) m->cpos[c] = (uint8_t)j; } }
    for (int j = 0; j < ndyn_ii; j++) free(dyn_ii[j]);
    return set;
}

// ---------------- draws ----------------
// What the draws of the command buffer being recorded set last: a draw that would set the same again records nothing. Vulkan keeps dynamic state and
// bindings for the whole command buffer, across render passes and across pipelines that declare the same dynamic state (every one of ours, build_pipeline);
// a new command buffer (g_cmd_gen, gfx_vk_core.c) starts empty. Xenoblade Chronicles 3 docked: ~1,900 draws a frame, each with 10 dynamic-state calls and
// its binds, most the same as the draw before; the driver's time grows with what is recorded (vkEndCommandBuffer too). DM_VK_X_NOBC=1: everything every draw
extern uint64_t g_cmd_gen;
static struct { uint64_t gen; VkViewport vp; VkRect2D sc; float bc[4]; int sm[2], sw[2], sr[2]; float line, db[2]; p_poly_offset po; VkPipelineLayout lay; uint32_t nsets, ndofs;
                VkDescriptorSet sets[5]; uint32_t dofs[3 * 96]; VkBuffer vb[17]; VkDeviceSize vo[17]; VkBuffer ib; VkDeviceSize io; VkIndexType it; } g_bc;

static int bc_fresh(void) { if (g_bc.gen != g_cmd_gen || g_x_nobc || g_bc_stale) { g_bc_stale = 0; memset(&g_bc, 0, sizeof g_bc); g_bc.gen = g_cmd_gen; g_bc.it = (VkIndexType)-1; return 1; } return 0; }
#define BC_SAME(field, val) (!fresh && !memcmp(&g_bc.field, &(val), sizeof g_bc.field))
static void bc_index(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkIndexType t) {
    int fresh = bc_fresh(); if (!fresh && g_bc.ib == b && g_bc.io == o && g_bc.it == t) return;
    vkCmdBindIndexBuffer(cb, b, o, t); g_bc.ib = b; g_bc.io = o; g_bc.it = t;
}
static void set_dynamic(VkCommandBuffer cb) {
    int fresh = bc_fresh();
    float x = S.vp[0][0], y = S.vp[0][1], w = S.vp[0][2], h = S.vp[0][3];
    if (w == 0 && h == 0) { w = (float)S.pass_w; h = (float)S.pass_h; }
    VkViewport vp = {x, y, w, h, S.dnear, S.dfar};
    if (g_lower_left && !g_flipy) { vp.y = (float)S.pass_h - y; vp.height = -h; }   // lower-left viewports count y from the bottom
    else if (!g_lower_left && g_flipy) { vp.y = y + h; vp.height = -h; }        // clip space y up over the same top-left rectangle
    if (!g_depth_zero && !V.has_depth_clip_ctl) { /* GL depth convention without clip control: left as is (rare) */ }
    // Viewport swizzle (Absolum's FNA3D sets NEGATIVE_Y every frame; Advance Wars 1+2's Unity sets it too): NEGATIVE_Y negates clip y, the same as the viewport flipped about
    // its centre; facing is decided after the viewport transform in Vulkan as on NVN, so the winding stays. Other swizzles are drawn unswizzled (nvn_mtl.m does the same)
    { uint32_t sw; memcpy(&sw, S.vp_sw[0], 4);
      if (sw == 0x100) { vp.y += vp.height; vp.height = -vp.height; }
      else if (sw) VKRED_ONCE(81, "viewport swizzle %d,%d,%d,%d not implemented (drawn unswizzled)", S.vp_sw[0][0], S.vp_sw[0][1] ^ 2, S.vp_sw[0][2] ^ 4, S.vp_sw[0][3] ^ 6); }
    if (vp.minDepth < 0) vp.minDepth = 0; if (vp.maxDepth > 1) vp.maxDepth = 1;
    if (!BC_SAME(vp, vp)) { vkCmdSetViewport(cb, 0, 1, &vp); g_bc.vp = vp; }
    VkRect2D sc = scissor_rect(); if (!BC_SAME(sc, sc)) { vkCmdSetScissor(cb, 0, 1, &sc); g_bc.sc = sc; }
    { int32_t vx0 = (int32_t)fmaxf(vp.x, 0), vy0 = (int32_t)fmaxf(fminf(vp.y, vp.y + vp.height), 0), vx1 = (int32_t)(vp.x + vp.width), vy1 = (int32_t)fmaxf(vp.y, vp.y + vp.height);   // what this draw can touch
      int32_t x0 = sc.offset.x > vx0 ? sc.offset.x : vx0, y0 = sc.offset.y > vy0 ? sc.offset.y : vy0, x1 = sc.offset.x + (int32_t)sc.extent.width < vx1 ? sc.offset.x + (int32_t)sc.extent.width : vx1, y1 = sc.offset.y + (int32_t)sc.extent.height < vy1 ? sc.offset.y + (int32_t)sc.extent.height : vy1;
      if (x0 < g_pass_bb[0]) g_pass_bb[0] = x0; if (y0 < g_pass_bb[1]) g_pass_bb[1] = y0; if (x1 > g_pass_bb[2]) g_pass_bb[2] = x1; if (y1 > g_pass_bb[3]) g_pass_bb[3] = y1; }
    if (!BC_SAME(bc, S.blendc)) { vkCmdSetBlendConstants(cb, S.blendc); memcpy(g_bc.bc, S.blendc, sizeof g_bc.bc); }
    if (!BC_SAME(sm, S.smask)) { vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_BIT, (uint32_t)S.smask[0]); vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_BACK_BIT, (uint32_t)S.smask[1]); memcpy(g_bc.sm, S.smask, sizeof g_bc.sm); }
    if (!BC_SAME(sw, S.swmask)) { vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_BIT, (uint32_t)S.swmask[0]); vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_BACK_BIT, (uint32_t)S.swmask[1]); memcpy(g_bc.sw, S.swmask, sizeof g_bc.sw); }
    if (!BC_SAME(sr, S.sref)) { vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_BIT, (uint32_t)S.sref[0]); vkCmdSetStencilReference(cb, VK_STENCIL_FACE_BACK_BIT, (uint32_t)S.sref[1]); memcpy(g_bc.sr, S.sref, sizeof g_bc.sr); }
    if (!BC_SAME(po, S.pofs)) { vkCmdSetDepthBias(cb, S.pofs.units, S.pofs.clamp, S.pofs.factor); g_bc.po = S.pofs; }
    float lw = 1.0f;
    if (wline_hw_on() && S.line_width > 0.0f && isfinite(S.line_width)) {
        float lo = V.props.limits.lineWidthRange[0], hi = V.props.limits.lineWidthRange[1];
        if (hi < lo) { lo = hi = 1.0f; }
        lw = S.line_width < lo ? lo : S.line_width > hi ? hi : S.line_width;
    }
    if (fresh || g_bc.line != lw) { vkCmdSetLineWidth(cb, lw); g_bc.line = lw; }
    if (dbnd_hw_on()) {
        float db[2];
        if (dbnd_resolve(S.dbnd.on, S.dbnd.lo, S.dbnd.hi, db) == DBND_TEST) {
            if (fresh || g_bc.db[0] != db[0] || g_bc.db[1] != db[1]) {
                vkCmdSetDepthBounds(cb, db[0], db[1]); g_bc.db[0] = db[0]; g_bc.db[1] = db[1];
            }
        }
    }
}
static int g_no_cull = -1;
// When the driver refuses a submission (vkEndCommandBuffer), the next ones find the draw it refuses: only draws below a limit are recorded, the limit
// bisected between a submission that passed and one that failed; the draw found is logged with its whole state (vk_bisect_result, gfx_vk_core.c)
int g_bis_on, g_bis_lo, g_bis_hi, g_bis_trace = -1, g_bis_var; static int g_draw_i;   // g_bis_var: the change tried on the found draw (1 depth bias values 0, 2 no depth bias, 3 dummy textures, 4 vertex offset 0, 5 zero vertex buffer, 6 a new pass)
static int draw_allowed(void) { int i = g_draw_i++; if (i == g_bis_trace) return g_bis_var == 7 ? 0 : 2;
    return !g_bis_on || i < (g_bis_lo + g_bis_hi) / 2; }
void vk_bisect_reset_count(void) { g_draw_i = 0; }
static int dbg_draw(void) { static int v = -1; if (v < 0) { const char *e = getenv("DM_VK_DBG_DRAW"); v = e ? atoi(e) : 0; } return v; }   // debugging: 1 no draw calls, 2 no vertex buffers, 4 no descriptor sets
// a transfer read of 4 bytes of each buffer the addresses are in (outside a render pass, between barriers): see prepare_draw's runs of rasterizer discard
static void rd_read(const uint64_t *a, int n) {
    VkCommandBuffer cb = vk_cmd(); VkBuffer seen[16]; int ns = 0;
    for (int i = 0; i < n; i++) { VkBuffer b, db; VkDeviceSize o, dof; if (!vk_buf_at(a[i], 4, &b, &o)) continue;
        int dup = 0; for (int j = 0; j < ns; j++) dup |= seen[j] == b; if (dup) continue; seen[ns++] = b;
        vk_scratch(4, 4, &db, &dof); VkBufferCopy r = {o, dof, 4}; vk_img_barrier_all(cb); vkCmdCopyBuffer(cb, b, db, 1, &r); vk_img_barrier_all(cb); }
}
#if defined(DM_OHOS)
static VkImageView fb_snap_copy(VkCommandBuffer cb, vkimg_t *im, VkImage *out_img) {
    if (!im || im->samples > 1 || im->aspect != VK_IMAGE_ASPECT_COLOR_BIT ||
        (im->vtype != VK_IMAGE_VIEW_TYPE_2D && im->vtype != VK_IMAGE_VIEW_TYPE_2D_ARRAY)) return VK_NULL_HANDLE;
    int idx = -1;
    for (int i = 0; i < P_nfb_cache; i++) {
        if (P_fb_cache[i].fmt == im->fmt && P_fb_cache[i].w == im->w && P_fb_cache[i].h == im->h &&
            P_fb_cache[i].layers == im->layers && P_fb_cache[i].levels == im->levels && P_fb_cache[i].vtype == im->vtype) {
            idx = i; break;
        }
    }
    if (idx < 0) {
        if (P_nfb_cache >= 16) return VK_NULL_HANDLE;
        typeof(P_fb_cache[0]) *c = &P_fb_cache[P_nfb_cache];
        VkImageCreateInfo ic = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, im->fmt, {im->w, im->h, 1},
            im->levels, im->layers, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
        if (vkCreateImage(V.dev, &ic, NULL, &c->img)) return VK_NULL_HANDLE;
        VkMemoryRequirements rq; vkGetImageMemoryRequirements(V.dev, c->img, &rq);
        VkMemoryAllocateInfo ma = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, rq.size,
            vk_mem_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0)};
        if (vkAllocateMemory(V.dev, &ma, NULL, &c->mem) || vkBindImageMemory(V.dev, c->img, c->mem, 0)) {
            vkDestroyImage(V.dev, c->img, NULL); c->img = VK_NULL_HANDLE; return VK_NULL_HANDLE;
        }
        VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, c->img, im->vtype, im->fmt,
            {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY},
            {VK_IMAGE_ASPECT_COLOR_BIT, 0, im->levels, 0, im->layers}};
        if (vkCreateImageView(V.dev, &vi, NULL, &c->view)) {
            vkDestroyImage(V.dev, c->img, NULL); vkFreeMemory(V.dev, c->mem, NULL); c->img = VK_NULL_HANDLE; return VK_NULL_HANDLE;
        }
        VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
            c->img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, im->levels, 0, im->layers}};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
        c->fmt = im->fmt; c->w = im->w; c->h = im->h; c->layers = im->layers; c->levels = im->levels; c->vtype = im->vtype;
        idx = P_nfb_cache++;
    }
    vk_tex_prepare(cb, im);
    vk_img_barrier_all(cb);
    VkImageCopy copies[16];
    uint32_t nl = im->levels < 16 ? im->levels : 16;
    for (uint32_t lv = 0; lv < nl; lv++) {
        uint32_t lw = im->w >> lv ? im->w >> lv : 1, lh = im->h >> lv ? im->h >> lv : 1;
        copies[lv] = (VkImageCopy){
            {VK_IMAGE_ASPECT_COLOR_BIT, lv, 0, im->layers}, {0, 0, 0},
            {VK_IMAGE_ASPECT_COLOR_BIT, lv, 0, im->layers}, {0, 0, 0},
            {lw, lh, 1}
        };
    }
    vkCmdCopyImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, P_fb_cache[idx].img, VK_IMAGE_LAYOUT_GENERAL, nl, copies);
    vk_img_barrier_all(cb);
    if (out_img) *out_img = P_fb_cache[idx].img;
    return P_fb_cache[idx].view;
}
// On Maleoon (TBDR), sampling an image that is simultaneously bound as an active render-pass
// color attachment (in-place read-modify-write, e.g., OoT Switch 2 atmospheric composite pass)
// returns zeros and overwrites the target with black. Detect self-sampling before committing
// the render pass, copy the attachment to a snapshot image, and bind the snapshot for sampling.
static void fb_check_self_sample(void) {
    if (S.rast_discard || !S.sh[1] || !S.pass_open) return;
    if ((S.rt_depth_hidden && P_att[8].im) || S.rt_col_hidden) {
        vkimg_t *dim = S.rt_depth_hidden ? P_att[8].im : NULL;
        int hidden_sampled = 0;
        for (int st = 0; st < 2 && !hidden_sampled; st++) {
            vkshader_t *sh = S.sh[st];
            if (!sh) continue;
            for (int i = 0; i < sh->nbind && !hidden_sampled; i++) {
                const dmsv_bind *b = &sh->b[i];
                if (b->kind == RK_TEX_POOL || b->kind == RK_IMG_POOL) { hidden_sampled = 1; break; }
                if (b->kind == RK_SBUF) {
                    if (b->reg >= 0 && b->reg < 16 && S.ssbo[st][b->reg].addr && S.ssbo[st][b->reg].size) {
                        uint64_t slo = S.ssbo[st][b->reg].addr, shi = slo + S.ssbo[st][b->reg].size;
                        if (dim && S.rt_dep.mem && dim->size > 0) {
                            uint64_t alo = (uint64_t)(uintptr_t)S.rt_dep.mem, ahi = alo + (uint64_t)dim->size;
                            if (slo < ahi && alo < shi) { hidden_sampled = 1; break; }
                        }
                        for (int c = 0; c < S.ncol && !hidden_sampled; c++) {
                            if (!(S.rt_col_hidden & (1u << c)) || !P_att[c].oim || !S.rt_col[c].mem || P_att[c].oim->size <= 0) continue;
                            uint64_t alo = (uint64_t)(uintptr_t)S.rt_col[c].mem, ahi = alo + (uint64_t)P_att[c].oim->size;
                            if (slo < ahi && alo < shi) { hidden_sampled = 1; break; }
                        }
                    }
                    continue;
                }
                if (b->kind != RK_TEX && b->kind != RK_TEX_UBO && b->kind != RK_TEX_C2A) continue;
                int cnt = b->count ? b->count : 32;
                if (cnt > 32) cnt = 1;
                for (int k = 0; k < cnt && !hidden_sampled; k++) {
                    uint64_t h = b->kind == RK_TEX ? (b->reg >= 0 && b->reg < 256 ? bound_handle(S.tex[st][b->reg]) : 0) :
                                 b->kind == RK_TEX_UBO ? bound_handle(ubo_word(st, b->reg, b->off + 8 * k)) : (b->off >= 0 ? c2_handle(st, b->off + 8 * k) : 0);
                    int tid = (int)(h & 0xfffff);
                    if (!tid) continue;
                    unsigned ck = ((unsigned)tid * 2654435761u ^ (unsigned)b->dim * 97u ^ (unsigned)(b->flags & 1)) % TVC;
                    if (g_tvc[ck].epoch == g_set_epoch && g_tvc[ck].gen == g_tex_gen && g_tvc[ck].tid == tid &&
                        g_tvc[ck].dim == b->dim && g_tvc[ck].arr == (b->flags & 1)) {
                        vkimg_t *im = g_tvc[ck].im;
                        if (dim && im == dim) { hidden_sampled = 1; break; }
                        for (int c = 0; c < S.ncol; c++)
                            if ((S.rt_col_hidden & (1u << c)) && P_att[c].oim == im) { hidden_sampled = 1; break; }
                    } else {
                        const view_t *v = NULL; const tex_t *t = NULL;
                        if (vk_tex_by_id(tid, &v, &t) && t) {
                            if (dim && (uint64_t)(uintptr_t)t->pool == dim->pool && t->off == dim->off &&
                                t->d.width == dim->w && t->d.height == dim->h) {
                                hidden_sampled = 1; break;
                            }
                            for (int c = 0; c < S.ncol; c++) {
                                vkimg_t *am = (S.rt_col_hidden & (1u << c)) ? P_att[c].oim : NULL;
                                if (am && (uint64_t)(uintptr_t)t->pool == am->pool && t->off == am->off &&
                                    t->d.width == am->w && t->d.height == am->h) {
                                    hidden_sampled = 1; break;
                                }
                            }
                        }
                    }
                }
            }
        }
        if (hidden_sampled) {
            uint8_t drop_col = S.rt_col_hidden;
            int drop_dep = S.rt_depth_hidden;
            vk_end_pass();
            if (drop_dep) { S.rt_has_dep = 0; S.rt_has_dview = 0; }
            if (drop_col) {
                for (int c = 0; c < S.rt_n; c++) if (drop_col & (1u << c)) { S.rt_has_col[c] = 0; S.rt_has_cview[c] = 0; }
                while (S.rt_n > 0 && !S.rt_has_col[S.rt_n - 1]) S.rt_n--;
            }
            if (!begin_pass()) return;
        }
    }
    if (S.ncol <= 0) return;
    vkshader_t *fs = S.sh[1];
    vkimg_t *hits[8]; int nhits = 0, need_new = 0;
    for (int i = 0; i < fs->nbind; i++) {
        const dmsv_bind *b = &fs->b[i];
        if (b->kind != RK_TEX && b->kind != RK_TEX_UBO && b->kind != RK_TEX_C2A) continue;
        int cnt = b->count ? b->count : 32;
        if (cnt > 32) cnt = 1;
        for (int k = 0; k < cnt; k++) {
            uint64_t h = b->kind == RK_TEX ? (b->reg >= 0 && b->reg < 256 ? bound_handle(S.tex[1][b->reg]) : 0) :
                         b->kind == RK_TEX_UBO ? bound_handle(ubo_word(1, b->reg, b->off + 8 * k)) : (b->off >= 0 ? c2_handle(1, b->off + 8 * k) : 0);
            int tid = (int)(h & 0xfffff);
            if (!tid) continue;
            vkimg_t *im = NULL;
            unsigned ck = ((unsigned)tid * 2654435761u ^ (unsigned)b->dim * 97u ^ (unsigned)(b->flags & 1)) % TVC;
            if (g_tvc[ck].epoch == g_set_epoch && g_tvc[ck].gen == g_tex_gen && g_tvc[ck].tid == tid &&
                g_tvc[ck].dim == b->dim && g_tvc[ck].arr == (b->flags & 1)) {
                im = g_tvc[ck].im;
            } else {
                const view_t *v = NULL; const tex_t *t = NULL;
                if (vk_tex_by_id(tid, &v, &t) && t) {
                    for (int c = 0; c < S.ncol; c++) {
                        vkimg_t *am = P_att[c].oim;
                        if (am && P_ca[c].imageView && P_ca[c].loadOp != VK_ATTACHMENT_LOAD_OP_CLEAR &&
                            (uint64_t)(uintptr_t)t->pool == am->pool && t->off == am->off &&
                            t->d.width == am->w && t->d.height == am->h) {
                            im = vk_tex(t); break;
                        }
                    }
                }
            }
            if (!im) continue;
            for (int c = 0; c < S.ncol; c++) {
                if (P_att[c].oim == im && P_ca[c].imageView && P_ca[c].loadOp != VK_ATTACHMENT_LOAD_OP_CLEAR) {
                    // Check exact subresource overlap (mip level + array layer): sampling mip L-1 while
                    // rendering mip L of the same VkImage (e.g. MK8D 480x272 bloom pyramid) is disjoint in Vulkan
                    // and must not trigger 7 redundant full-mip-chain snapshot copies per frame.
                    const view_t *sv = NULL; const tex_t *st = NULL;
                    if (vk_tex_by_id(tid, &sv, &st) && sv) {
                        const view_t *cv = S.rt_has_cview[c] ? &S.rt_cview[c] : NULL;
                        uint32_t rt_lv = (cv && cv->set_levels && cv->base_level < im->levels) ? cv->base_level : 0;
                        uint32_t rt_ly = (cv && cv->set_layers && cv->min_layer < im->layers) ? cv->min_layer : 0;
                        uint32_t rt_nly = P_att[c].layers ? P_att[c].layers : 1;
                        uint32_t sv_lv = (sv->set_levels && sv->base_level < im->levels) ? sv->base_level : 0;
                        uint32_t sv_nlv = (sv->set_levels && sv->nlevels) ? sv->nlevels : (im->levels > sv_lv ? im->levels - sv_lv : 1);
                        uint32_t sv_ly = (sv->set_layers && sv->min_layer < im->layers) ? sv->min_layer : 0;
                        uint32_t sv_nly = (sv->set_layers && sv->nlayers) ? sv->nlayers : (im->layers > sv_ly ? im->layers - sv_ly : 1);
                        if (!(rt_lv >= sv_lv && rt_lv < sv_lv + sv_nlv) || !(rt_ly < sv_ly + sv_nly && sv_ly < rt_ly + rt_nly))
                            continue;
                    }
                    int dup = 0;
                    for (int q = 0; q < nhits; q++) if (hits[q] == im) dup = 1;
                    if (!dup && nhits < 8) hits[nhits++] = im;
                    int have = 0;
                    for (int q = 0; q < P_nfb; q++) if (P_fb[q].im == im) have = 1;
                    if (!have) need_new = 1;
                    break;
                }
            }
        }
    }
    if (!need_new || !nhits) return;
    if (S.pass_open == 1) {
        vk_end_pass();
        if (!begin_pass()) return;
    }
    VkCommandBuffer cb = vk_cmd();
    for (int q = 0; q < nhits && P_nfb < 8; q++) {
        int have = 0;
        for (int j = 0; j < P_nfb; j++) if (P_fb[j].im == hits[q]) have = 1;
        if (have) continue;
        VkImage simg = VK_NULL_HANDLE;
        VkImageView sv = fb_snap_copy(cb, hits[q], &simg);
        if (sv) {
            P_fb[P_nfb].im = hits[q];
            P_fb[P_nfb].img = simg;
            P_fb[P_nfb].view = sv;
            P_nfb++;
            static int fblog;
            if (fblog++ < 16) VKLOG("self-feedback snapshot: pass %d %ux%u fmt %d (FS %016llx)", g_sub_pass, hits[q]->w, hits[q]->h, hits[q]->fmt, (unsigned long long)fs->key);
        }
    }
}
#endif
// everything a draw needs bound; 0 when the draw cannot be done (logged once per reason)
static int prepare_draw(int prim, int indexed) {
    // DM_VK_CB_DRAWS (read every submission, default 128, 0 = never): the replay is cut every that many draws and what is recorded goes to the GPU at once
    // (vk_cmd_split), so the GPU works on the frame while the rest is replayed instead of after all of it: NEO's Scramble Crossing 36.7 → 15.7 ms a frame
    g_cb_draws++;   // the cut itself happens between passes (begin_pass); inside one only with DM_VK_PASS_SPLIT (below): a pass cut in two stores and reloads its attachments
    vd_arm();   // DM_VK_VDUMP: the inputs of the first draw of a watched pass
    g_tracing = g_draw_i == g_bis_trace && g_bis_trace >= 0;
    // the change being tried applies to the found draw and every later one (the later draws are refused too: changing one draw alone proves nothing)
    int var = g_bis_trace >= 0 && g_draw_i >= g_bis_trace ? g_bis_var : 0; if (g_bis_var) g_tracing = 0;   // full logs only the first time
    g_var_now = 0;
    if (var == 6) vk_end_pass();   // a new pass for this draw
    // A program may have no fragment stage (a depth-only draw: NVN binds by stage mask, and Metroid Dread draws about nine a frame so in its intro; nvn_mtl.m makes them vertex-only pipelines):
    // drawn with no fragment shader and no colour written (Vulkan leaves colour outputs undefined without one), as before only rasterizer-discard draws were
    if (!S.sh[0]) { g_vkst.skip_prog++; VKRED_ONCE(50, "draw with a program whose shaders are not in the bundle: skipped"); return 0; }
    if (g_x_nogs && S.sh[2]) return 0;   // DM_VK_X_NOGS=1 (live, A/B): draws with a geometry shader are left out
    for (int i = 0; i < g_x_nskipvs; i++) if (S.sh[0]->key == g_x_skipvs[i]) return 0;   // DM_VK_X_SKIPVS=<key>[,<key>...] (live, up to 8): draws with these vertex shaders are left out
    // A run of draws with rasterizer discard gets a pass of its own: the pass ends where such a run begins and where it ends (and begin_pass puts a barrier
    // before the next). They are vertex shaders that write memory the later draws read: Xenoblade Chronicles 3 transforms its meshes with point draws
    // (724ddce6 then 37d04447, cf66cef4), which share passes with its G-buffer draws. NVN's GPU runs draws in order; Adreno, a tiled GPU, runs the vertex
    // shaders of a pass's draws in its binning pass, and draws read vertices not yet written: thin black slivers over the cliffs and grass in 17-20 of
    // 361 frames, 0 with this (0 also with the draws of 37d04447 and cf66cef4 left out). A pass for each such draw instead, splitting the runs, lost
    // Noah's hair (724ddce6's draws come in pairs in one pass); the run kept together draws it. About +1 ms of replay, +0.1 ms of GPU a frame, 33.2 ms
    // frames held. DM_VK_X_RDKEEP=1 (live, A/B): they stay in the pass
    // Where a run ends, the memory its shaders wrote is read by a transfer (rd_read): with barriers alone, the draws of the next passes still met vertices the
    // run had not written yet. Xenoblade Chronicles 3 sways its grass with point draws (5f6491f9 for its depth pre-pass, c0882609 for its G-buffer) whose records
    // the grass cards draw from, the G-buffer's with depth EQUAL against the pre-pass: whole blades failed the test and stayed black, a different few each frame
    // (the grass flicker, stable on the Switch). Grass blades the G-buffer never wrote: 900-2,300 a frame, 0 with this (8 dumps); flicker on screen 4.2-7.7
    // spiking blocks a frame, 0.0-0.5. Everything the two passes read matched (records over 60 frames, instances, index data, shader code: the G-buffer's
    // vertex shader drawing the pre-pass too changed nothing), and a full GPU wait after each submission, explicit barrier bits or a barrier to vertex input
    // did not help; drawing from a copy of the records did, as did a command buffer cut or a transfer read of the written buffer at either end of the run.
    // About +0.45 ms of GPU a frame, 33.2 ms frames held. DM_VK_RD_TOUCH=0 (live, A/B): no read
    { static int prev; static uint64_t wa[16]; static int nwa; int rd = S.rast_discard; if (!g_x_rdkeep && rd != prev && S.pass_open) vk_end_pass();
      if (rd) { if (!prev) nwa = 0; for (int r = 0; r < 16 && nwa < 16; r++) { uint64_t x = S.ssbo[0][r].addr; int have = 0; for (int i = 0; i < nwa; i++) have |= wa[i] == x; if (x && !have) wa[nwa++] = x; } }
      else if (prev && g_rd_touch && !S.pass_open) rd_read(wa, nwa);
      prev = rd; }
    // DM_VK_PASS_SPLIT=n (live, 0 = off): a pass is ended after every n of its draws and begun again on the same attachments (every load op LOAD: clears folded into
    // the first part's load ops are not run again), with a cut before it (begin_pass, g_psplit_now), so its first parts reach the GPU while the replay records the rest:
    // DM_VK_CB_DRAWS cuts only between passes, and Unicorn Overlord's battle map draws ~2,030 of its ~3,546 draws in one 1280x720 pass (13.3 ms of GPU, all after its
    // replay: the 15.5 ms GPU tail). Not inside a run of rasterizer discard (it stays in one pass, see above), and only a pass without depth: a pass that goes on with a
    // depth buffer begun in an earlier command buffer meets Adreno's stale LRZ (begin_pass). DM_VK_PASS_SPLIT_DEPTH=1 (live, A/B) splits those too, with begin_pass's
    // write-back of a depth texel (lrz_touch) before the second part. The pipeline, dynamic state, sets and buffers are bound again (vk_end_pass, g_cmd_gen); deferred
    // uniform updates stay deferred (the draws read their shadows), as at any cut. Only while vk_cmd_split can still begin a part: otherwise the pass would be cut for nothing
    if (g_psplit > 0 && g_x_cbdraws > 0 && S.pass_open == 1 && g_pass_draws >= (uint64_t)g_psplit && !S.rast_discard && (!S.daspect || g_psplit_depth)) {
        int vk_cmd_parts_left(void); if (vk_cmd_parts_left() > 0) { { static int n; if (n++ < 3) VKLOG("pass split: pass %d (%ux%u) after %llu draws, depth %d", g_sub_pass - 1, S.pass_w, S.pass_h, (unsigned long long)g_pass_draws, S.dfmt); }
            vk_end_pass(); g_psplit_now = 1; } }
    else if (g_psplit > 0 && S.pass_open == 1 && g_pass_draws == (uint64_t)g_psplit && S.daspect && !g_psplit_depth) { static int n; if (n++ < 3) VKLOG("pass split: pass %d (%ux%u) has depth (format %d): not split", g_sub_pass - 1, S.pass_w, S.pass_h, S.dfmt); }
    if (g_x_rtdup == 8 && S.rt_n > 1) {
        uint8_t cur_omit = S.pass_open ? S.dup_omit : rt_cur_dup_omit(S.dup_prefer);
        if (cur_omit) {
            uint8_t new_omit = rt_cur_dup_next_omit(cur_omit, rt_draw_write_slots(S.sh[1]));
            if (new_omit != cur_omit) {
                if (S.pass_open == 1) vk_end_pass();
                else if (S.pass_open == 2) {
                    if (P_cleared) (void)pass_commit();
                    vk_end_pass();
                }
                S.dup_prefer = (uint8_t)~new_omit;
            }
        }
    }
    if (!begin_pass()) { g_vkst.skip_rt++; return 0; }
#if defined(DM_OHOS)
    fb_check_self_sample();
#endif
    if (!pass_commit()) { g_vkst.skip_rt++; return 0; }
    if (g_x_tracepass >= 0 && g_sub_pass - 1 == g_x_tracepass && g_x_tp_ok) g_tracing = 1;
    uint64_t t0 = tick();
    VkCommandBuffer cb = vk_cmd();
    if (g_no_cull < 0) g_no_cull = getenv("DM_VK_NOCULL") != NULL;
    pkey k; memset(&k, 0, sizeof k);
    for (int i = 0; i < 3; i++) k.key[i] = S.sh[i] ? S.sh[i]->key : 0;
    k.topo = topo(prim); k.restart = S.prim_restart && (k.topo == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP || k.topo == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP || k.topo == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN) && indexed;
    k.raster_discard = S.rast_discard; k.alt = (uint32_t)g_spv_alt; k.cull = g_no_cull ? 0 : S.poly.cull;
    // counter-clockwise front faces in Vulkan's framebuffer: Vulkan's clip space has y down, Metal's up (nvn_mtl.m: CCW when (front == CCW) != lower left), and the
    // lower-left origin mode flips the viewport again, so CCW when (front == CCW) == lower left. Taken as given, upper-left games (NEO) culled their ground and walls
    k.front = ((S.poly.front == NVN_FRONT_FACE_CCW) == (g_lower_left != 0)) != (g_flipy != 0); k.mode = S.poly.mode; k.depth_clamp = S.depth_clamp;
    k.bias_en = (S.poly.offset_en & (S.poly.mode == 0 ? 1 : S.poly.mode == 1 ? 2 : 4)) != 0;
    if (var == 2) k.bias_en = 0;
    if (var == 8) k.raster_discard = 1;   // no fragment shader in the pipeline
    int has_depth = (S.daspect & VK_IMAGE_ASPECT_DEPTH_BIT) != 0, has_stencil = (S.daspect & VK_IMAGE_ASPECT_STENCIL_BIT) != 0;
#if defined(DM_OHOS)
    if (S.rt_depth_hidden) { has_depth = 0; has_stencil = 0; }
#endif
    float db_b[2];
    int db_mode = has_depth ? dbnd_resolve(S.dbnd.on, S.dbnd.lo, S.dbnd.hi, db_b) : DBND_OFF;
    if (db_mode == DBND_EMPTY) return 0;   // impossible depth bounds: no fragment passes (nvn_dbnd.h)
    k.dt = has_depth && S.ds.dt && (S.ds.df != NVN_COMPARE_FUNC_ALWAYS || S.ds.dw);
    k.dw = has_depth && S.ds.dw; k.df = S.ds.df; k.st = has_stencil && S.ds.st;
    if (P_att[8].im) {
        if (k.dw) P_att[8].im->ds_clean_mask &= ~1u;
        if (k.st && stencil_draw_may_write(k.dt)) P_att[8].im->ds_clean_mask &= ~2u;
    }
    k.dbnd = dbnd_hw_on() && db_mode == DBND_TEST;
    if (g_x_depthvs && k.key[0] == g_x_depthvs) k.df = g_x_depthfunc;
    if (g_x_logfs && S.sh[1] && S.sh[1]->key == g_x_logfs) VKLOG("logfs: present %llu pass %d (%ux%u, %llu draws before): depth attachment %d test %d (state %d) func %u write %u; depth range %.9g %.9g; viewport %.1f %.1f %.1f %.1f; scissor %d %d %d %d%s",
        (unsigned long long)g_tex_frame, g_sub_pass - 1, S.pass_w, S.pass_h, (unsigned long long)g_pass_draws, has_depth, k.dt, S.ds.dt, k.df, k.dw, S.dnear, S.dfar, S.vp[0][0], S.vp[0][1], S.vp[0][2], S.vp[0][3],
        S.sc_set ? S.sc.x : 0, S.sc_set ? S.sc.y : 0, S.sc_set ? S.sc.w : (int)S.pass_w, S.sc_set ? S.sc.h : (int)S.pass_h, S.sc_set ? "" : " (unset: full pass)");
    if (g_x_logfs && S.sh[1] && S.sh[1]->key == g_x_logfs) {
        int tid0 = (int)(bound_handle(S.img[1][0]) & 0xfffff), tid1 = (int)(bound_handle(S.img[1][1]) & 0xfffff);
        const view_t *vt = NULL; const tex_t *tt0 = NULL, *tt1 = NULL;
        if (tid0) vk_tex_by_id(tid0, &vt, &tt0);
        if (tid1) vk_tex_by_id(tid1, &vt, &tt1);
        VKLOG("logfs: image slots st1: %#llx %#llx (tids %d %d): tex0 %ux%u fmt %#x pool %p+%#llx serial %llu; tex1 %ux%u fmt %#x pool %p+%#llx",
            (unsigned long long)bound_handle(S.img[1][0]), (unsigned long long)bound_handle(S.img[1][1]), tid0, tid1,
            tt0 ? tt0->d.width : 0, tt0 ? tt0->d.height : 0, tt0 ? tt0->d.format : 0, tt0 ? (const void *)tt0->pool : NULL, tt0 ? (unsigned long long)tt0->off : 0ull, tt0 ? (unsigned long long)tt0->serial : 0ull,
            tt1 ? tt1->d.width : 0, tt1 ? tt1->d.height : 0, tt1 ? tt1->d.format : 0, tt1 ? (const void *)tt1->pool : NULL, tt1 ? (unsigned long long)tt1->off : 0ull);
    }
    // A depth buffer that a fragment shader wrote through gl_FragDepth: Adreno's early culling (LRZ) then rejects whole triangles of later draws that test it, in some frames
    // and not others, with the same draws, state and depth contents. Hades II downsamples its scene depth into a 640x360 D24S8 with such a shader (Blit2DDepth), then
    // draws its lights into it with the depth test on and no depth write: the lights went out in turn every 24-48 frames (whole halves of light quads missing in pass dumps),
    // and Xenoblade Chronicles 3's cloud dome (its depth downsampled the same way) lost whole triangles. The light shader rewritten to write gl_FragDepth = gl_FragCoord.z
    // (the same depth, tested after the shader) brought the pulses to 0 in 5 recordings, against 8-21; neither writing the depth image back by transfer (one texel or the
    // whole image) nor waiting for the GPU after each submission changed them. So draws that test such a buffer (written in the last two presents) use that variant.
    // Not with a depth bias (gl_FragCoord.z need not carry it). DM_VK_FDZ=0 (live): never
    { vkimg_t *dim = has_depth ? P_att[8].im : NULL; vkshader_t *fsh = k.raster_discard ? NULL : S.sh[1];
      if (dim && fsh && fsh->depth_repl && k.dt && k.dw) dim->fdz_frame = g_tex_frame + 1;
      k.fdz = g_fdz && dim && fsh && !fsh->depth_repl && k.dt && !k.bias_en && dim->fdz_frame && g_tex_frame + 1 - dim->fdz_frame <= 2;
      if (k.fdz && g_fdz == 2 && dim->fmt == VK_FORMAT_D16_UNORM) k.fdz = 2; }
    k.sf[0] = S.ds.sf_f; k.sf[1] = S.ds.sf_b; k.sfail[0] = S.ds.fail_f; k.szfail[0] = S.ds.zfail_f; k.szpass[0] = S.ds.zpass_f; k.sfail[1] = S.ds.fail_b; k.szfail[1] = S.ds.zfail_b; k.szpass[1] = S.ds.zpass_b;
    // vertex input: every location the vertex shader reads
    vkshader_t *vsh = S.sh[0]; uint32_t in_mask = vsh ? vsh->local[0] : 0, int_mask = vsh ? vsh->local[1] | vsh->local[2] : 0, sint_mask = vsh ? vsh->local[1] : 0;
    uint32_t used_streams = 0, zero_attr[16], nzero = 0;
    uint32_t maxbind = V.props.limits.maxVertexInputBindings; if (maxbind > 16) maxbind = 16;
    int zero_binding = -1, zero_shared = 0;
    for (int loc = 0; loc < 16; loc++) {
        if (!(in_mask >> loc & 1)) continue;
        va_st a; memcpy(&a, &S.vattr[loc], 4);
        if (a.stream >= sizeof S.vbuf / sizeof S.vbuf[0]) {
            VKRED_ONCE(98, "vertex attribute location %d selects invalid NVN stream %u; zero-filled", loc, (unsigned)a.stream);
            zero_attr[nzero++] = k.nattr;
            k.attr[k.nattr++] = (typeof(k.attr[0])){(uint32_t)loc, 0, int_mask >> loc & 1 ? VK_FORMAT_R32G32B32A32_UINT : VK_FORMAT_R32G32B32A32_SFLOAT, 0};
            continue;
        }
        VkFormat f = a.fmt ? vertex_format(a.fmt, int_mask >> loc & 1, sint_mask >> loc & 1) : VK_FORMAT_UNDEFINED;
        if (f == VK_FORMAT_UNDEFINED || !S.vbuf[a.stream].address) {
            // reads the zero buffer: the binding is filled in below, once every real stream is known,
            // so it can never collide with one of them (a later location may still use that stream)
            zero_attr[nzero++] = k.nattr;
            k.attr[k.nattr++] = (typeof(k.attr[0])){(uint32_t)loc, 0, int_mask >> loc & 1 ? VK_FORMAT_R32G32B32A32_UINT : VK_FORMAT_R32G32B32A32_SFLOAT, 0};
            continue; }
        k.attr[k.nattr++] = (typeof(k.attr[0])){(uint32_t)loc, a.stream, f, a.offset};
        used_streams |= 1u << a.stream;
    }
    for (int s = 0; s < (int)maxbind; s++) if (used_streams >> s & 1) k.bind[k.nbind++] = (typeof(k.bind[0])){(uint32_t)s, S.vstream[s].stride, S.vstream[s].divisor ? 1u : 0u, S.vstream[s].divisor};
    if (nzero) {
        // NVN has 16 vertex streams, 0..15. The synthetic zero stream used to be binding 16, but
        // Vulkan requires binding < maxVertexInputBindings (16 on Maleoon 910): such a pipeline is
        // rejected there with the generic VK_ERROR_OUT_OF_HOST_MEMORY (-1), and all of its draws
        // are skipped for the whole run (5 BOTW scene pipelines, 2268 skipped draws). Give the zero
        // stream a legal binding no real stream took. PIPE_MAGIC was bumped: recorded keys with
        // binding 16 have the same layout and would otherwise be prewarmed as invalid pipelines.
        for (uint32_t s = 0; s < maxbind; s++) if (!(used_streams >> s & 1)) { zero_binding = (int)s; break; }
        if (zero_binding < 0) {
            // all 16 streams taken: the missing attributes read stream 0 instead of zeros (degraded,
            // but a duplicate binding description would make the whole pipeline invalid)
            zero_binding = 0; zero_shared = 1; VKRED_ONCE(88, "no free vertex input binding for the zero stream: sharing binding 0");
        }
        for (uint32_t i = 0; i < nzero; i++) k.attr[zero_attr[i]].binding = (uint32_t)zero_binding;
        if (!zero_shared) k.bind[k.nbind++] = (typeof(k.bind[0])){(uint32_t)zero_binding, 0, 0, 0};
    }
    // attachments and blending
    k.ncol = (uint32_t)S.ncol; k.dfmt = S.dfmt; k.samples = S.samples ? S.samples : 1; k.a2c = S.ms.a2c;
    k.logic_en = S.color.logic_op != 3 && S.color.logic_op != 0 && 0;   // logic ops: not on mobile render targets in version 1
    k.logic_op = S.color.logic_op;
    for (int i = 0; i < S.ncol; i++) {
        k.cfmt[i] = S.cfmt[i];
        k.wmask[i] = S.cfmt[i] && S.sh[1] ? (S.chmask.mask >> (4 * i)) & 0xf : 0;   // no fragment shader: no colour written
#if defined(DM_OHOS)
        if (S.rt_col_hidden & (1u << i)) k.wmask[i] = 0;
#endif
        if (P_dup_owner[i] >= 0 && S.sh[1] && ((S.chmask.mask >> (4 * i)) & 0xf) &&
            (!S.sh[1]->out_locs || (S.sh[1]->out_locs & (1u << i))) &&
            ((S.chmask.mask >> (4 * P_dup_owner[i])) & 0xf) &&
            (!S.sh[1]->out_locs || (S.sh[1]->out_locs & (1u << P_dup_owner[i])))) {
            static int reports; if (reports++ < 16) VKLOG("[RED] RT_DUP drops writable slot %u simultaneously with owner %d, FS %016llx outputs %#x mask %#x", i, P_dup_owner[i], (unsigned long long)S.sh[1]->key, S.sh[1]->out_locs, (S.chmask.mask >> (4 * i)) & 0xf);
        }
        const vkfmt_t *f = S.rt_has_col[i] ? vk_fmt(S.rt_col[i].d.format) : NULL;
        if (((S.color.blend_en >> i) & 1) && f && !f->is_int) {
            k.blend_en |= 1u << i;
            k.bl[i].src = S.blend[i].src_rgb; k.bl[i].dst = S.blend[i].dst_rgb; k.bl[i].srca = S.blend[i].src_a; k.bl[i].dsta = S.blend[i].dst_a; k.bl[i].eq = S.blend[i].eq_rgb; k.bl[i].eqa = S.blend[i].eq_a;
        }
    }
    // On Maleoon (TBDR), coarse depth-only terrain pre-passes with large positive slope bias
    // (e.g. BotW's 362679b14007e5cc: ncol=6, wmask=0, stencil=0, pofs.factor=30) can poke in front
    // of concave rock/cliff transitions and leave pure-black (0,0,0) triangles in the G-buffer.
    // Skipping them removes the black patches and avoids 65 redundant pre-pass draws per frame.
    if (g_skip_coarse_zpre && k.ncol > 0 && !k.st && k.dt && k.dw && k.bias_en && S.pofs.factor >= 16.0f) {
        int any_wm = 0; for (uint32_t i = 0; i < k.ncol; i++) any_wm |= k.wmask[i];
        if (!any_wm) return 0;
    }
    // Dual-source blending: NVN blends colour target 0 with the shader's output 1 as its second source (factors SRC1_*, 0x10-0x13), the translator declares that output at
    // location 1, and Vulkan takes the second source only from location 0, index 1 (with location 1 the blend reads undefined values: Pokémon Legends: Arceus's post effects,
    // shader ha_post_effects variation 4, washed the whole picture out; the validation layer named it). Such a pipeline takes the fragment shader's dual-source variant
    #define SRC1F(x) ((x) >= 0x10 && (x) <= 0x13)
    k.dual = (k.blend_en & 1) && S.sh[1] && !k.raster_discard && (SRC1F(k.bl[0].src) || SRC1F(k.bl[0].dst) || SRC1F(k.bl[0].srca) || SRC1F(k.bl[0].dsta));
    #undef SRC1F
    // Output numbers the fragment shader does not write (or slots >= 1 under dual-source blending, where spv_dual remaps location 1 to location 0 index 1):
    // zero write mask and disable blending, matching Maxwell hardware and upstream nvn_mtl.m:20214-20224 (avoids UB on Vulkan/Maleoon when wmask is non-zero).
    if (g_x_fsoutmask && S.sh[1] && !k.raster_discard) {
        int dual_ok = k.dual && (S.sh[1]->out_locs & 2u) && !(S.sh[1]->out_locs & ~3u);
        for (int i = 0; i < S.ncol; i++) {
            int unwritten = !(S.sh[1]->out_locs & (1u << i)) || (dual_ok && i >= 1);
            if (!unwritten) continue;
            if (k.wmask[i] && g_tracing)
                VKLOG("  FS_OUT_MASK: FS %016llx outputs %#x disables slot %u mask %#x%s",
                      (unsigned long long)S.sh[1]->key, S.sh[1]->out_locs, i, k.wmask[i], dual_ok && i >= 1 ? " (dual)" : "");
            k.wmask[i] = 0;
            k.blend_en &= ~(1u << i);
            memset(&k.bl[i], 0, sizeof k.bl[i]);
        }
    }
    k.clip_neg1 = !g_depth_zero;
    k.clip_map = k.clip_neg1 && !V.has_depth_clip_ctl && !k.raster_discard && !g_x_noclipmap;
    // layout and pipeline
    VkDescriptorSetLayout dsl[5] = {0}; int nsets = 0;
    for (int st = 0; st < 3; st++) if (S.sh[st] && !(st == 1 && k.raster_discard)) {
        dsl[S.sh[st]->set] = S.sh[st]->dsl; if (S.sh[st]->set + 1 > nsets) nsets = S.sh[st]->set + 1;
#if defined(DM_OHOS)
        if (S.sh[st]->pool_set >= 0) { dsl[S.sh[st]->pool_set] = S.sh[st]->pool_dsl; if (S.sh[st]->pool_set + 1 > nsets) nsets = S.sh[st]->pool_set + 1; }
#endif
    }
    // the last draw's set layouts and what vk_pipeline_layout made of them (it fills absent stages with the empty layout): its lock and hash took ~10% of the
    // replay thread on Unicorn Overlord's battle map. Pipeline layouts are never destroyed
    static VkDescriptorSetLayout l_in[5], l_out[5]; static int l_n = -1; static VkPipelineLayout l_lay; VkPipelineLayout layout;
    if (nsets == l_n && !memcmp(dsl, l_in, sizeof l_in)) { memcpy(dsl, l_out, sizeof l_out); layout = l_lay; }
    else { memcpy(l_in, dsl, sizeof l_in); l_n = nsets; layout = l_lay = vk_pipeline_layout(dsl, nsets); memcpy(l_out, dsl, sizeof l_out); }
    // descriptor sets first: the views they are given decide which shader variants the pipeline takes (integer texels, vk_shader_module)
    g_var_now = var;
    VkDescriptorSet sets[5] = {0};
    uint32_t dofs[5][96], ndofs = 0, dall[3 * 96];
    uint64_t t1d = tick();
    for (int st = 0; st < 3; st++) if (S.sh[st] && !(st == 1 && k.raster_discard)) {
        sets[S.sh[st]->set] = stage_set(st, S.sh[st], dofs[S.sh[st]->set]); k.um[st] = g_num_um; k.im[st] = g_num_im;
#if defined(DM_OHOS)
        if (S.sh[st]->pool_set >= 0) sets[S.sh[st]->pool_set] = stage_pool_set(st, S.sh[st]);
#endif
    }
    uint64_t tdesc = tick() - t1d; g_vkst.ns_desc += tdesc; if (g_prof_on) g_prof_ns[5] += tdesc;
    if (g_tracing) {
        VKLOG("  pipeline: topology %u restart %u discard %u cull %u front %u mode %u clamp %u bias %u; depth test %u write %u func %u stencil %u; attributes %u bindings %u; colour %u (format %u) samples %u a2c %u; blend enable %#x logic %u/%u; fragment depth variant %u (depth written by a shader at present %llu, now %llu)",
              k.topo, k.restart, k.raster_discard, k.cull, k.front, k.mode, k.depth_clamp, k.bias_en, k.dt, k.dw, k.df, k.st, k.nattr, k.nbind, k.ncol, k.cfmt[0], k.samples, k.a2c, k.blend_en, k.logic_en, k.logic_op,
              k.fdz, has_depth && P_att[8].im ? (unsigned long long)P_att[8].im->fdz_frame : 0ull, (unsigned long long)g_tex_frame + 1);
        if (k.st) VKLOG("  stencil: func %u/%u fail %u/%u zfail %u/%u pass %u/%u; compare mask %#x/%#x write mask %#x/%#x reference %#x/%#x", k.sf[0], k.sf[1], k.sfail[0], k.sfail[1], k.szfail[0], k.szfail[1], k.szpass[0], k.szpass[1],
                        (unsigned)S.smask[0], (unsigned)S.smask[1], (unsigned)S.swmask[0], (unsigned)S.swmask[1], (unsigned)S.sref[0], (unsigned)S.sref[1]);
        for (uint32_t i = 0; i < k.ncol; i++) VKLOG("  blend %u: src %#x dst %#x eq %u, alpha src %#x dst %#x eq %u, write mask %#x", i, k.bl[i].src, k.bl[i].dst, k.bl[i].eq, k.bl[i].srca, k.bl[i].dsta, k.bl[i].eqa, k.wmask[i]);
        for (uint32_t i = 0; i < k.nattr; i++) VKLOG("  attribute location %u binding %u format %u offset %u", k.attr[i].loc, k.attr[i].binding, k.attr[i].fmt, k.attr[i].off);
        for (uint32_t i = 0; i < k.nbind; i++) VKLOG("  binding %u stride %u rate %u divisor %u", k.bind[i].binding, k.bind[i].stride, k.bind[i].rate, k.bind[i].divisor);
    }
    crumb_draw(k.key[0], k.key[1], k.key[2]);
    VkPipeline p = graphics_pipeline(&k, layout);
    uint64_t t1 = tick(); g_vkst.ns_pipe += t1 - t0 - tdesc;
    if (!p) { g_vkst.skip_pipe++; return 0; }
    if (g_ubolog_key && g_ubolog_n > 0 && S.sh[0] && S.sh[0]->key == g_ubolog_key) {   // DM_VK_UBO_LOG: the pipeline the draw got, and its key's hash
        uint64_t kh = fnv(1469598103934665603ull, &k, sizeof k); VKLOG("ubo: present %llu pipeline %p key %016llx um %llx/%llx im %llx/%llx", (unsigned long long)g_tex_frame, (void *)p, (unsigned long long)kh,
              (unsigned long long)k.um[0], (unsigned long long)k.um[1], (unsigned long long)k.im[0], (unsigned long long)k.im[1]); }
    g_vkst.draws++; if (++g_pass_draws > g_vkst.max_pass_draws) g_vkst.max_pass_draws = g_pass_draws;
    if (!k.raster_discard && S.sh[1]) {
        for (int ci = 0; ci < S.ncol && ci < 8; ci++) {
            if (k.wmask[ci]) { img_col_dirty(P_att[ci].im); img_col_dirty(P_att[ci].oim); }
        }
    }
    uint32_t at[6] = {0};   // where each set's dynamic offsets start in dall
    for (int i = 0; i < nsets; i++) { at[i] = ndofs; for (int st = 0; st < 3; st++)   // the dynamic offsets: by set, then binding
        if (S.sh[st] && !(st == 1 && k.raster_discard) && S.sh[st]->set == i) { memcpy(dall + ndofs, dofs[i], sizeof(uint32_t) * (size_t)S.sh[st]->ndyn); ndofs += (uint32_t)S.sh[st]->ndyn; } }
    at[nsets] = ndofs;
#if defined(DM_OHOS)
    for (int i = 0; i < nsets; i++) if (!sets[i]) sets[i] = empty_set_for(dsl[i]);
#else
    for (int i = 0; i < nsets; i++) if (!sets[i]) sets[i] = vk_alloc_set(dsl[i]);   // an absent stage's set: from the empty layout vk_pipeline_layout filled in
#endif
    {
        uint32_t active_mask = 0, wm_slots = 0; uint8_t partial_wm = 0;
        for (int i = 0; i < (int)k.ncol && i < 8; i++) {
            uint32_t cm = (S.chmask.mask >> (4 * i)) & 0xfu;
            if (S.cfmt[i] && !(S.rt_col_hidden & (1u << i)) && cm) active_mask |= 1u << i;
            if (k.wmask[i]) { wm_slots |= 1u << i; if (k.wmask[i] != cm) partial_wm = 1; }
        }
        int dbg_mode = g_tracing || g_var_now || g_x_tracepass >= 0 || g_ubolog_key || P_sp_capture ||
                       (g_x_logfs && S.sh[1] && S.sh[1]->key == g_x_logfs) || (dbg_draw() & 3) || draw_allowed() != 1;
        g_gd_pass.ncol = k.ncol;
        g_gd_pass.has_depth = (has_depth && !S.rt_depth_hidden) ? 1u : 0u;
        g_gd_pass.n_deferred = g_gd_n;
        g_gd_pass.hint_omit_mask = (g_gd_pass.has_depth && k.ncol >= 4 && vk_gd_popcount(active_mask) >= 3u)
            ? vk_gd_hint_get(g_gd_hints, S.pass_w, S.pass_h, k.ncol, k.dfmt, k.cfmt, S.dup_omit, active_mask) : 0u;
        uint32_t prev_omit = g_gd_pass.omit_mask;
        vk_gd_draw_t gd_dw = {
            .active_mask = active_mask, .wm_slots = wm_slots,
            .enabled = (uint8_t)(g_x_gbuf_defer != 0),
            .dt = (uint8_t)k.dt, .dw = (uint8_t)k.dw, .df = (uint8_t)k.df,
            .st = (uint8_t)k.st, .blend_en = (uint8_t)(k.blend_en != 0), .logic_en = (uint8_t)k.logic_en,
            .dual = (uint8_t)k.dual, .raster_discard = (uint8_t)k.raster_discard,
            .depth_repl = (uint8_t)(S.sh[1] && S.sh[1]->depth_repl),
            .may_write_mem = (uint8_t)draw_may_write_mem(),
            .is_indirect = (uint8_t)g_gd_req_ind, .is_tf = (uint8_t)(g_gd_req_tf != 0),
            .debug_mode = (uint8_t)dbg_mode,
            .has_fs_out = (uint8_t)(S.sh[1] && S.sh[1]->out_locs != 0),
            .partial_wmask = partial_wm,
        };
        int gd_act = vk_gd_classify(&g_gd_pass, &gd_dw);
        if (g_gd_pass.omit_mask != prev_omit && g_gd_pass.active_mask)
            vk_gd_hint_put(g_gd_hints, &g_gd_hint_clk, S.pass_w, S.pass_h, k.ncol, k.dfmt, k.cfmt, S.dup_omit, g_gd_pass.active_mask, g_gd_pass.omit_mask);
        if (gd_act == VK_GD_ACT_FLUSH_PASS && g_gd_n) gbuf_defer_flush(cb);
        else if (gd_act == VK_GD_ACT_DEFER) {
            uint32_t dof_base = 0;
            if (gbuf_defer_dofs_push(dall, ndofs, &dof_base)) {
                memset(&g_gd_cap, 0, sizeof g_gd_cap);
                g_gd_cap.pipe = p; g_gd_cap.lay = layout; g_gd_cap.nsets = (uint32_t)nsets; g_gd_cap.ndofs = ndofs; g_gd_cap.dof_base = dof_base;
                memcpy(g_gd_cap.at, at, sizeof at); memcpy(g_gd_cap.sets, sets, sizeof sets);
                float vx = S.vp[0][0], vy = S.vp[0][1], vw = S.vp[0][2], vh = S.vp[0][3];
                if (vw == 0 && vh == 0) { vw = (float)S.pass_w; vh = (float)S.pass_h; }
                VkViewport vp = {vx, vy, vw, vh, S.dnear, S.dfar};
                if (g_lower_left && !g_flipy) { vp.y = (float)S.pass_h - vy; vp.height = -vh; }
                else if (!g_lower_left && g_flipy) { vp.y = vy + vh; vp.height = -vh; }
                { uint32_t sw; memcpy(&sw, S.vp_sw[0], 4); if (sw == 0x100) { vp.y += vp.height; vp.height = -vp.height; } }
                if (vp.minDepth < 0) vp.minDepth = 0; if (vp.maxDepth > 1) vp.maxDepth = 1;
                VkRect2D sc = scissor_rect();
                { int32_t vx0 = (int32_t)fmaxf(vp.x, 0), vy0 = (int32_t)fmaxf(fminf(vp.y, vp.y + vp.height), 0), vx1 = (int32_t)(vp.x + vp.width), vy1 = (int32_t)fmaxf(vp.y, vp.y + vp.height);
                  int32_t x0 = sc.offset.x > vx0 ? sc.offset.x : vx0, y0 = sc.offset.y > vy0 ? sc.offset.y : vy0, x1 = sc.offset.x + (int32_t)sc.extent.width < vx1 ? sc.offset.x + (int32_t)sc.extent.width : vx1, y1 = sc.offset.y + (int32_t)sc.extent.height < vy1 ? sc.offset.y + (int32_t)sc.extent.height : vy1;
                  if (x0 < g_pass_bb[0]) g_pass_bb[0] = x0; if (y0 < g_pass_bb[1]) g_pass_bb[1] = y0; if (x1 > g_pass_bb[2]) g_pass_bb[2] = x1; if (y1 > g_pass_bb[3]) g_pass_bb[3] = y1; }
                g_gd_cap.vp = vp; g_gd_cap.sc = sc; memcpy(g_gd_cap.bc, S.blendc, sizeof g_gd_cap.bc);
                memcpy(g_gd_cap.sm, S.smask, sizeof g_gd_cap.sm); memcpy(g_gd_cap.sw, S.swmask, sizeof g_gd_cap.sw); memcpy(g_gd_cap.sr, S.sref, sizeof g_gd_cap.sr);
                g_gd_cap.po = S.pofs;
                float lw = 1.0f;
                if (wline_hw_on() && S.line_width > 0.0f && isfinite(S.line_width)) {
                    float lo = V.props.limits.lineWidthRange[0], hi = V.props.limits.lineWidthRange[1];
                    if (hi < lo) { lo = hi = 1.0f; }
                    lw = S.line_width < lo ? lo : S.line_width > hi ? hi : S.line_width;
                }
                g_gd_cap.lw = lw;
                if (dbnd_hw_on() && dbnd_resolve(S.dbnd.on, S.dbnd.lo, S.dbnd.hi, g_gd_cap.db) == DBND_TEST) g_gd_cap.has_db = 1;
                g_gd_cap.nbind = k.nbind;
                for (uint32_t i = 0; i < k.nbind; i++) {
                    uint32_t b = k.bind[i].binding; VkBuffer buf; VkDeviceSize off;
                    if (!zero_shared && zero_binding >= 0 && b == (uint32_t)zero_binding) { buf = vk_zero_buffer(); off = 0; }
                    else if (!vk_buf_at(S.vbuf[b].address, 1, &buf, &off)) { buf = vk_zero_buffer(); off = 0; VKRED_ONCE(51, "vertex buffer outside the memory pools"); }
                    g_gd_cap.bind_slot[i] = b; g_gd_cap.vb[i] = buf; g_gd_cap.vo[i] = off;
                }
                (void)indexed;
                return 2;
            }
            if (g_gd_n) gbuf_defer_flush(cb);
        }
    }
    if (p != S.bound_pipe) { uint64_t tb = g_prof_on ? tick() : 0; vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p); S.bound_pipe = p; if (g_prof_on) g_prof_ns[4] += tick() - tb; }
    set_dynamic(cb);
    if (var == 1) { vkCmdSetDepthBias(cb, 0, 0, 0); memset(&g_bc.po, 0xff, sizeof g_bc.po); }
    // DM_VK_SETSPLIT=1 (live): under the same layout, only the run of sets whose handle or dynamic offsets changed is bound again. Adreno's vkCmdBindDescriptorSets
    // took ~22% of the replay thread on Unicorn Overlord's battle map (one load in it), and a draw that moves only its vertex stage's offsets sent the fragment set too
    if (!(dbg_draw() & 4) && g_setsplit && !bc_fresh() && g_bc.lay == layout && g_bc.nsets == (uint32_t)nsets && g_bc.ndofs == ndofs) {
        int lo = -1, hi = -1;
        for (int i = 0; i < nsets; i++) if (g_bc.sets[i] != sets[i] || memcmp(g_bc.dofs + at[i], dall + at[i], sizeof *dall * (at[i + 1] - at[i]))) { if (lo < 0) lo = i; hi = i; }
        if (lo >= 0) { for (int i = lo; i <= hi; i++) vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, (uint32_t)i, 1, sets + i, at[i + 1] - at[i], dall + at[i]);
            memcpy(g_bc.sets + lo, sets + lo, sizeof *sets * (size_t)(hi - lo + 1)); memcpy(g_bc.dofs + at[lo], dall + at[lo], sizeof *dall * (at[hi + 1] - at[lo])); } }
    else if (!(dbg_draw() & 4)) { int fresh = bc_fresh();
        if (fresh || g_bc.lay != layout || g_bc.nsets != (uint32_t)nsets || g_bc.ndofs != ndofs || memcmp(g_bc.sets, sets, sizeof *sets * (size_t)nsets) || memcmp(g_bc.dofs, dall, sizeof *dall * ndofs)) {
            for (int i = 0; i < nsets; i++) vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, (uint32_t)i, 1, sets + i, at[i + 1] - at[i], dall + at[i]);
            g_bc.lay = layout; g_bc.nsets = (uint32_t)nsets; g_bc.ndofs = ndofs; memcpy(g_bc.sets, sets, sizeof *sets * (size_t)nsets); memcpy(g_bc.dofs, dall, sizeof *dall * ndofs); } }
    // vertex buffers
    for (uint32_t i = 0; i < k.nbind; i++) {
        uint32_t b = k.bind[i].binding; VkBuffer buf; VkDeviceSize off;
        if (!zero_shared && zero_binding >= 0 && b == (uint32_t)zero_binding) { buf = vk_zero_buffer(); off = 0; }
        else if (!vk_buf_at(S.vbuf[b].address, 1, &buf, &off)) { buf = vk_zero_buffer(); off = 0; VKRED_ONCE(51, "vertex buffer outside the memory pools"); }
        if (g_var_now == 5) { buf = vk_zero_buffer(); off = 0; }
        if (!(dbg_draw() & 2) && b < maxbind) { int fresh = bc_fresh(); if (fresh || g_bc.vb[b] != buf || g_bc.vo[b] != off) { vkCmdBindVertexBuffers(cb, b, 1, &buf, &off); g_bc.vb[b] = buf; g_bc.vo[b] = off; } }
    }
    (void)indexed;
    return 1;
}
// quads without an index buffer: one buffer of 0 1 2 0 2 3, 4 5 6 4 6 7, ... for up to QUAD_MAX quads (more are drawn as the first QUAD_MAX)
#define QUAD_MAX 65536u
static VkBuffer quad_index_buffer(uint32_t *nq) {
    static VkBuffer b; static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    if (*nq > QUAD_MAX) { VKRED_ONCE(58, "quad draw of %u quads: the first %u drawn", *nq, QUAD_MAX); *nq = QUAD_MAX; }
    pthread_mutex_lock(&mu);
    if (!b) {
        VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, QUAD_MAX * 6 * 4, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, VK_SHARING_MODE_EXCLUSIVE};
        VKCHK(vkCreateBuffer(V.dev, &bi, NULL, &b)); VkMemoryRequirements req; vkGetBufferMemoryRequirements(V.dev, b, &req);
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size, vk_mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0)};
        VkDeviceMemory m; VKCHK(vkAllocateMemory(V.dev, &ai, NULL, &m)); VKCHK(vkBindBufferMemory(V.dev, b, m, 0));
        uint32_t *p; VKCHK(vkMapMemory(V.dev, m, 0, VK_WHOLE_SIZE, 0, (void **)&p));
        static const uint32_t pat[6] = {0, 1, 2, 0, 2, 3};
        for (uint32_t q = 0; q < QUAD_MAX; q++) for (int k = 0; k < 6; k++) p[q * 6 + k] = q * 4 + pat[k];
    }
    pthread_mutex_unlock(&mu);
    return b;
}
// quads and quad strips: expanded on the CPU via the shared nvn_expand_primitive (nvn_primitive.h)
static int quad_indices(uint32_t count, const uint8_t *src, int itype, int32_t first, VkBuffer *buf, VkDeviceSize *off) {
    uint32_t nq = count / 4; if (!nq) return 0;
    uint32_t *d = vk_scratch((VkDeviceSize)nq * 6 * 4, 4, buf, off);
    unsigned bytes = itype == 0 ? 1 : itype == 1 ? 2 : 4;
    uint32_t n = nvn_expand_primitive(d, src, count, bytes, 7, 0, 0);
    if (!src && first) for (uint32_t i = 0; i < n; i++) d[i] += (uint32_t)first;
    return (int)n;
}
static int quad_strip_indices(uint32_t count, const uint8_t *src, int itype, uint32_t first, int restart_on, VkBuffer *buf, VkDeviceSize *off) {
    if (count < 4) return 0;
    uint32_t max_q = (count - 2) / 2;
    uint32_t *d = vk_scratch((VkDeviceSize)max_q * 6 * 4, 4, buf, off);
    unsigned bytes = itype == 0 ? 1 : itype == 1 ? 2 : 4;
    uint32_t restart = itype == 0 ? 0xffu : itype == 1 ? 0xffffu : 0xffffffffu;
    uint32_t n = nvn_expand_primitive(d, src, count, bytes, 8, src && restart_on, restart);
    if (!src && first) for (uint32_t i = 0; i < n; i++) d[i] += first;
    return (int)n;
}
// ---------------- transform feedback ----------------
// NVN's capture state (OP_TF_BIND / OP_TF_STATE). Each capturing draw (feedback on, a vertex shader translated with Xfb: shader_vk.py xfb_layout) is a Vulkan capture of its own:
// the buffers bound at the bytes written so far, Begin, the draw, End. So no pipeline is bound and no pass ends while a capture is active, and no counter buffer is read back:
// the host counts the bytes, as nvn_mtl.m tf_draw does (vertices the primitives emit × the buffer's stride). Xenoblade Chronicles 3 steps its GPU particles this way (8 shaders,
// up to 9 outputs interleaved in one buffer); before, those draws wrote nothing and the particles kept stale or zero state
static uint32_t xfb_verts(int prim, uint32_t n) {   // vertices a capture writes for n vertices of this primitive (strips and fans are written as lists)
    switch (topo(prim)) {
    case VK_PRIMITIVE_TOPOLOGY_LINE_LIST: return n & ~1u;
    case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP: return n >= 2 ? (n - 1) * 2 : 0;
    case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST: return n / 3 * 3;
    case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP: case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN: return n >= 3 ? (n - 2) * 3 : 0;
    default: return n;
    }
}
static int xfb_begin(VkCommandBuffer cb) {   // inside the pass, after the pipeline is bound; 1 when a capture began
    vkshader_t *vs = S.sh[0];
    if (!g_tf_on || !V.has_xfb || !vs || !vs->xfb || !g_xfb_on) return 0;
    VkBuffer b[4]; VkDeviceSize o[4], n[4];
    for (int k = 0; k < 4; k++) {
        vkpool_t *p = g_tf[k].addr ? vk_pool_of(g_tf[k].addr + g_tf_off[k], 4) : NULL;
        if (vs->xfb_stride[k] && p && g_tf_off[k] < g_tf[k].size && vk_buf_at(g_tf[k].addr + g_tf_off[k], 4, &b[k], &o[k])) {
            n[k] = g_tf[k].size - g_tf_off[k]; if (o[k] + n[k] > p->hi - p->lo) n[k] = p->hi - p->lo - o[k];
        } else { vk_scratch(64, 64, &b[k], &o[k]); n[k] = 64; if (vs->xfb_stride[k]) VKRED_ONCE(83, "transform feedback buffer %d unbound, full or outside the memory pools: its capture is dropped", k); }
    }
    vkCmdBindTransformFeedbackBuffersEXT(cb, 0, 4, b, o, n);
    vkCmdBeginTransformFeedbackEXT(cb, 0, 0, NULL, NULL);
    return 1;
}
static void xfb_end(VkCommandBuffer cb, int prim, uint32_t count, uint32_t inst) {   // after the draw: the capture ends and the bytes it wrote are counted
    vkCmdEndTransformFeedbackEXT(cb, 0, 0, NULL, NULL);
    uint32_t v = xfb_verts(prim, count) * (inst ? inst : 1); g_tf_in_pass = 1; g_tf_verts += v;
    for (int k = 0; k < 4; k++) {
        uint64_t m = (uint64_t)v * S.sh[0]->xfb_stride[k]; if (!m || !g_tf[k].addr) continue;
        if (g_tf_off[k] + m > g_tf[k].size) m = g_tf[k].size > g_tf_off[k] ? g_tf[k].size - g_tf_off[k] : 0;
        void vk_gpu_wrote(uint64_t a, uint64_t n); if (m) vk_gpu_wrote(g_tf[k].addr + g_tf_off[k], m);
        g_tf_off[k] += m;
    }
}
// DrawTransformFeedback draws the vertices the captures ended into one control buffer wrote: counted since Begin (g_tf_verts) and kept by control buffer address at End / Pause
// (a table by address: Xenoblade Chronicles 3 gives every particle emitter a control buffer of its own, hundreds of them, 32 bytes apart)
enum { TFC = 4096 }; static struct { uint64_t ctl; uint32_t verts; } g_tf_ctl[TFC];
static int tf_ctl_slot(uint64_t ctl, int add) {   // the entry of a control buffer; with add, a new one (the oldest in its probe range is replaced when they are all taken)
    unsigned h = (unsigned)((ctl >> 5) * 2654435761u) % TFC;
    for (int k = 0; k < 16; k++) { unsigned i = (h + (unsigned)k) % TFC; if (g_tf_ctl[i].ctl == ctl) return (int)i; if (!g_tf_ctl[i].ctl) return add ? (int)i : -1; }
    return add ? (int)h : -1;
}
static void tf_state(const p_tf_state *t) {
    switch (t->what & 3) {
    case 0: memset(g_tf_off, 0, sizeof g_tf_off); g_tf_verts = 0; g_tf_on = 1; break;   // Begin: written from the start of each buffer
    case 3: g_tf_on = 1; break;                                          // Resume: on from the bytes written
    default: g_tf_on = 0;                                                // End / Pause: what was captured is read by later draws (as vertices), after the barrier the next pass begins with
        if (g_tf_in_pass) { vk_end_pass(); g_tf_in_pass = 0; }
        int i = tf_ctl_slot(t->ctl, 1); g_tf_ctl[i].ctl = t->ctl; g_tf_ctl[i].verts = g_tf_verts;
    }
}
static void draw(const p_draw *d);
static void trace_draw(const char *kind, int prim, uint32_t count, uint32_t inst, int itype) {
    VKLOG("draw: %s prim %d count %u instances %u itype %d; shaders %016llx %016llx %016llx; targets %d (formats %d %d %d %d) depth format %d samples %u, pass %ux%u; viewport %.0f %.0f %.0f %.0f; streams:",
          kind, prim, count, inst, itype, (unsigned long long)(S.sh[0] ? S.sh[0]->key : 0), (unsigned long long)(S.sh[1] ? S.sh[1]->key : 0), (unsigned long long)(S.sh[2] ? S.sh[2]->key : 0),
          S.ncol, S.cfmt[0], S.cfmt[1], S.cfmt[2], S.cfmt[3], S.dfmt, S.samples, S.pass_w, S.pass_h, S.vp[0][0], S.vp[0][1], S.vp[0][2], S.vp[0][3]);
    for (int i = 0; i < S.rt_n; i++) if (S.rt_bad[i]) VKLOG("  colour target %d: not a texture object (first word %#x): left out", i, S.rt_bad[i]);
    for (int i = 0; i < S.rt_n; i++) if (S.rt_has_col[i]) { vkimg_t *im = vk_tex(&S.rt_col[i]); const tex_t *t = &S.rt_col[i];
        VKLOG("  colour target %d: serial %llu → image %p: %ux%ux%u layers %u levels %u samples %u fmt %d vtype %d; nvn target %d format %#x flags %#x stride %u size %llu pool %p+%#llx",
              i, (unsigned long long)t->serial, (void *)im, im ? im->w : 0, im ? im->h : 0, im ? im->d : 0, im ? im->layers : 0, im ? im->levels : 0, im ? im->samples : 0, im ? im->fmt : 0, im ? im->vtype : 0,
              t->d.target, t->d.format, t->d.flags, t->d.stride, (unsigned long long)t->L.size, (const void *)t->pool, (unsigned long long)t->off);
        if (S.rt_has_cview[i]) { const view_t *v = &S.rt_cview[i]; VKLOG("  its view: levels %d (%u+%u) layers %d (%u+%u) target %d (%u) format %d (%#x)",
              v->set_levels, v->base_level, v->nlevels, v->set_layers, v->min_layer, v->nlayers, v->set_target, v->target, v->set_format, v->format); } }
    if (S.rt_has_dep) { vkimg_t *im = vk_tex(&S.rt_dep); const tex_t *t = &S.rt_dep;
        VKLOG("  depth target: serial %llu → image %p: %ux%u fmt %d; nvn format %#x flags %#x size %llu pool %p+%#llx", (unsigned long long)t->serial, (void *)im, im ? im->w : 0, im ? im->h : 0,
              im ? im->fmt : 0, t->d.format, t->d.flags, (unsigned long long)t->L.size, (const void *)t->pool, (unsigned long long)t->off); }
    VKLOG("  scissor set %d: %d %d %d %d; depth range %.3f %.3f; viewport count first %.1f %.1f %.1f %.1f", S.sc_set, S.sc.x, S.sc.y, S.sc.w, S.sc.h, S.dnear, S.dfar, S.vp[0][0], S.vp[0][1], S.vp[0][2], S.vp[0][3]);
    vkshader_t *vsh = S.sh[0]; uint32_t in_mask = vsh ? vsh->local[0] : 0;
    for (int l = 0; l < 16; l++) if (in_mask >> l & 1) {
        va_st a; memcpy(&a, &S.vattr[l], sizeof a);
        unsigned stream = a.stream;
        if (stream >= sizeof S.vstream / sizeof S.vstream[0]) {
            VKLOG("  location %d: attrib state %#x has invalid stream %u", l, S.vattr[l], stream); continue;
        }
        VKLOG("  location %d: attrib state %#x (stream %u offset %u format %#x) stride %u divisor %u buffer %#llx +%llu",
              l, S.vattr[l], stream, (unsigned)a.offset, (unsigned)a.fmt,
              S.vstream[stream].stride, S.vstream[stream].divisor,
              (unsigned long long)S.vbuf[stream].address, (unsigned long long)S.vbuf[stream].size);
    }
}
// Vertex fetches past a stream's bound size. NVN binds each stream with a size (BindVertexBuffers), and Maxwell's fetch reads zeros past it; Vulkan's binding carries no
// size here (robustBufferAccess is off), so Adreno read on into whatever followed the stream in the pool. agl draws full-screen passes past their streams: Super Mario
// Odyssey's alNoiseShader 9 vertices from a 36-byte stream (one triangle) and an alProgramShader pass 18 vertices from 72 bytes, every frame in Cap Kingdom; the extra
// vertices made triangles of the pool's next bytes (on Metal the hard-edged mist slabs of the Cascade Kingdom, seedds/nxnative issue #558; issue #42 here, seams on
// volumetrics). For a direct draw, a stream whose last
// element read (the last vertex, the last instance of a per-instance stream, element 0 of a stride-0 stream) reaches past its bound size is bound as a copy of its bound
// bytes followed by zeros. Indexed and indirect draws are not bounded (their last element is not known without reading the indices or the arguments).
// DM_VK_VBOUND=0 (live): bound as before (A/B)
static uint32_t vfmt_bytes(VkFormat f) {   // a vertex attribute's bytes (the formats vertex_format returns)
    if (f >= VK_FORMAT_R8_UNORM && f <= VK_FORMAT_R8_SRGB) return 1;
    if (f >= VK_FORMAT_R8G8_UNORM && f <= VK_FORMAT_R8G8_SRGB) return 2;
    if (f >= VK_FORMAT_R8G8B8_UNORM && f <= VK_FORMAT_B8G8R8_SRGB) return 3;
    if (f >= VK_FORMAT_R8G8B8A8_UNORM && f <= VK_FORMAT_A2B10G10R10_SINT_PACK32) return 4;
    if (f >= VK_FORMAT_R16_UNORM && f <= VK_FORMAT_R16_SFLOAT) return 2;
    if (f >= VK_FORMAT_R16G16_UNORM && f <= VK_FORMAT_R16G16_SFLOAT) return 4;
    if (f >= VK_FORMAT_R16G16B16_UNORM && f <= VK_FORMAT_R16G16B16_SFLOAT) return 6;
    if (f >= VK_FORMAT_R16G16B16A16_UNORM && f <= VK_FORMAT_R16G16B16A16_SFLOAT) return 8;
    if (f >= VK_FORMAT_R32_UINT && f <= VK_FORMAT_R32_SFLOAT) return 4;
    if (f >= VK_FORMAT_R32G32_UINT && f <= VK_FORMAT_R32G32_SFLOAT) return 8;
    if (f >= VK_FORMAT_R32G32B32_UINT && f <= VK_FORMAT_R32G32B32_SFLOAT) return 12;
    if (f == VK_FORMAT_B10G11R11_UFLOAT_PACK32 || f == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32) return 4;
    return 16;
}
static uint64_t g_vbound_n;
static void vbuf_bound(VkCommandBuffer cb, uint32_t first, uint32_t nvert, uint32_t binst, uint32_t inst) {
    vkshader_t *vsh = S.sh[0]; if (!g_vbound || !vsh || !nvert || (dbg_draw() & 2) || g_var_now == 5) return;
    uint32_t in_mask = vsh->local[0], int_mask = vsh->local[1] | vsh->local[2], sint_mask = vsh->local[1]; uint64_t need[16] = {0};
    for (int loc = 0; loc < 16; loc++) {
        if (!(in_mask >> loc & 1)) continue;
        va_st a; memcpy(&a, &S.vattr[loc], 4);
        if (a.stream >= 16) { VKRED_ONCE(98, "vertex bound check: location %d selects invalid NVN stream %u", loc, (unsigned)a.stream); continue; }
        if (!a.fmt || !S.vbuf[a.stream].address) continue;
        VkFormat f = vertex_format(a.fmt, int_mask >> loc & 1, sint_mask >> loc & 1); if (f == VK_FORMAT_UNDEFINED) continue;
        uint32_t s = a.stream, st = S.vstream[s].stride, dv = S.vstream[s].divisor;
        uint64_t last = !st ? 0 : dv ? binst + (inst - 1) / dv : (uint64_t)first + nvert - 1, e = last * st + a.offset + vfmt_bytes(f);
        if (e > need[s]) need[s] = e;
    }
    for (uint32_t s = 0; s < 16; s++) {
        uint64_t n = need[s], sz = S.vbuf[s].size; if (n <= sz || !sz) continue;
        if (n > (16u << 20)) { VKRED_ONCE(87, "vertex stream %u: a draw reads %llu bytes of a %llu-byte binding: not bounded", s, (unsigned long long)n, (unsigned long long)sz); continue; }
        VkBuffer b; VkDeviceSize o; uint8_t *p = vk_scratch(n, 16, &b, &o);
        vk_ubd_read(S.vbuf[s].address, sz, p); memset(p + sz, 0, (size_t)(n - sz));
        vkCmdBindVertexBuffers(cb, s, 1, &b, &o); g_bc.vb[s] = b; g_bc.vo[s] = o;
        if (g_vbound_n++ < 8) VKLOG("vertex stream %u: draw of %u vertices from %u (shader %016llx) reads %llu bytes past its bound %llu: bound as a copy padded with zeros",
                                    s, nvert, first, (unsigned long long)vsh->key, (unsigned long long)(n - sz), (unsigned long long)sz);
    }
}
static void vbuf_bound_cap(gd_entry_t *e, uint32_t first, uint32_t nvert, uint32_t binst, uint32_t inst) {
    vkshader_t *vsh = S.sh[0]; if (!g_vbound || !vsh || !nvert || (dbg_draw() & 2) || g_var_now == 5) return;
    uint32_t in_mask = vsh->local[0], int_mask = vsh->local[1] | vsh->local[2], sint_mask = vsh->local[1]; uint64_t need[16] = {0};
    for (int loc = 0; loc < 16; loc++) {
        if (!(in_mask >> loc & 1)) continue;
        va_st a; memcpy(&a, &S.vattr[loc], 4);
        if (a.stream >= 16) continue;
        if (!a.fmt || !S.vbuf[a.stream].address) continue;
        VkFormat f = vertex_format(a.fmt, int_mask >> loc & 1, sint_mask >> loc & 1); if (f == VK_FORMAT_UNDEFINED) continue;
        uint32_t s = a.stream, st = S.vstream[s].stride, dv = S.vstream[s].divisor;
        uint64_t last = !st ? 0 : dv ? binst + (inst - 1) / dv : (uint64_t)first + nvert - 1, en = last * st + a.offset + vfmt_bytes(f);
        if (en > need[s]) need[s] = en;
    }
    for (uint32_t s = 0; s < 16; s++) {
        uint64_t n = need[s], sz = S.vbuf[s].size; if (n <= sz || !sz || n > (16u << 20)) continue;
        VkBuffer b; VkDeviceSize o; uint8_t *p = vk_scratch(n, 16, &b, &o);
        vk_ubd_read(S.vbuf[s].address, sz, p); memset(p + sz, 0, (size_t)(n - sz));
        if (e) { for (uint32_t i = 0; i < e->nbind; i++) if (e->bind_slot[i] == s) { e->vb[i] = b; e->vo[i] = o; } }
    }
}
static void gbuf_defer_flush(VkCommandBuffer cb) {
    if (!g_gd_n) return;
    static int gd_logs;
    if (gd_logs++ < 8)
        VKLOG("GBUF_DEFER flushed %u draws (pass %d %ux%u omit=%#x active=%#x)",
              g_gd_n, g_sub_pass - 1, S.pass_w, S.pass_h, g_gd_pass.omit_mask | g_gd_pass.hint_omit_mask, g_gd_pass.active_mask);
    g_bc_stale = 1; S.bound_pipe = VK_NULL_HANDLE;
    uint32_t maxbind = V.props.limits.maxVertexInputBindings < 16 ? V.props.limits.maxVertexInputBindings : 16;
    for (uint32_t idx = 0; idx < g_gd_n; idx++) {
        const gd_entry_t *e = &g_gd[idx];
        int fresh = bc_fresh();
        if (e->pipe != S.bound_pipe) { vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, e->pipe); S.bound_pipe = e->pipe; }
        if (!BC_SAME(vp, e->vp)) { vkCmdSetViewport(cb, 0, 1, &e->vp); g_bc.vp = e->vp; }
        if (!BC_SAME(sc, e->sc)) { vkCmdSetScissor(cb, 0, 1, &e->sc); g_bc.sc = e->sc; }
        if (!BC_SAME(bc, e->bc)) { vkCmdSetBlendConstants(cb, e->bc); memcpy(g_bc.bc, e->bc, sizeof g_bc.bc); }
        if (!BC_SAME(sm, e->sm)) { vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_BIT, (uint32_t)e->sm[0]); vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_BACK_BIT, (uint32_t)e->sm[1]); memcpy(g_bc.sm, e->sm, sizeof g_bc.sm); }
        if (!BC_SAME(sw, e->sw)) { vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_BIT, (uint32_t)e->sw[0]); vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_BACK_BIT, (uint32_t)e->sw[1]); memcpy(g_bc.sw, e->sw, sizeof g_bc.sw); }
        if (!BC_SAME(sr, e->sr)) { vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_BIT, (uint32_t)e->sr[0]); vkCmdSetStencilReference(cb, VK_STENCIL_FACE_BACK_BIT, (uint32_t)e->sr[1]); memcpy(g_bc.sr, e->sr, sizeof g_bc.sr); }
        if (!BC_SAME(po, e->po)) { vkCmdSetDepthBias(cb, e->po.units, e->po.clamp, e->po.factor); g_bc.po = e->po; }
        if (fresh || g_bc.line != e->lw) { vkCmdSetLineWidth(cb, e->lw); g_bc.line = e->lw; }
        if (e->has_db && (fresh || g_bc.db[0] != e->db[0] || g_bc.db[1] != e->db[1])) { vkCmdSetDepthBounds(cb, e->db[0], e->db[1]); g_bc.db[0] = e->db[0]; g_bc.db[1] = e->db[1]; }
        const uint32_t *dall = g_gd_dofs + e->dof_base;
        if (g_setsplit && !fresh && g_bc.lay == e->lay && g_bc.nsets == e->nsets && g_bc.ndofs == e->ndofs) {
            int lo = -1, hi = -1;
            for (uint32_t i = 0; i < e->nsets; i++) if (g_bc.sets[i] != e->sets[i] || memcmp(g_bc.dofs + e->at[i], dall + e->at[i], sizeof *dall * (e->at[i + 1] - e->at[i]))) { if (lo < 0) lo = (int)i; hi = (int)i; }
            if (lo >= 0) { for (int i = lo; i <= hi; i++) vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, e->lay, (uint32_t)i, 1, e->sets + i, e->at[i + 1] - e->at[i], dall + e->at[i]);
                memcpy(g_bc.sets + lo, e->sets + lo, sizeof *e->sets * (size_t)(hi - lo + 1)); memcpy(g_bc.dofs + e->at[lo], dall + e->at[lo], sizeof *dall * (e->at[hi + 1] - e->at[lo])); }
        } else if (fresh || g_bc.lay != e->lay || g_bc.nsets != e->nsets || g_bc.ndofs != e->ndofs || memcmp(g_bc.sets, e->sets, sizeof *e->sets * e->nsets) || (e->ndofs && memcmp(g_bc.dofs, dall, sizeof *dall * e->ndofs))) {
            for (uint32_t i = 0; i < e->nsets; i++) vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, e->lay, i, 1, e->sets + i, e->at[i + 1] - e->at[i], dall + e->at[i]);
            g_bc.lay = e->lay; g_bc.nsets = e->nsets; g_bc.ndofs = e->ndofs; memcpy(g_bc.sets, e->sets, sizeof *e->sets * e->nsets); if (e->ndofs) memcpy(g_bc.dofs, dall, sizeof *dall * e->ndofs);
        }
        for (uint32_t i = 0; i < e->nbind; i++) {
            uint32_t b = e->bind_slot[i];
            if (b < maxbind && (fresh || g_bc.vb[b] != e->vb[i] || g_bc.vo[b] != e->vo[i])) {
                vkCmdBindVertexBuffers(cb, b, 1, &e->vb[i], &e->vo[i]); g_bc.vb[b] = e->vb[i]; g_bc.vo[b] = e->vo[i];
            }
        }
        if (e->indexed) {
            bc_index(cb, e->ib, e->io, e->it);
            vkCmdDrawIndexed(cb, e->count, e->inst, 0, e->voff, e->first_inst);
        } else {
            vkCmdDraw(cb, e->count, e->inst, e->first, e->first_inst);
        }
    }
    g_gd_n = 0; g_gd_dofs_n = 0; g_bc_stale = 1; S.bound_pipe = VK_NULL_HANDLE;
}
static void draw(const p_draw *d) {
    if (P_sp_capture && P_nsp < 16) { P_sp[P_nsp].idxed = 0; P_sp[P_nsp].d = *d; P_nsp++; }
    if (d->mdi_cnt) VKRED_ONCE(52, "multi-draw indirect with a count: drawn once");
    int prim = d->prim;
    // before prepare_draw, whose driver segment carries it (c0 + 0x644): set after it, each draw's segment had the draw before's. An indirect draw's is in GPU memory: 0
    g_draw_binst = d->ind ? 0 : (uint32_t)d->base_instance;
    int exp_qs = (prim == 8 && !d->ind);
    g_gd_req_ind = d->ind != 0; g_gd_req_tf = (g_tf_on && V.has_xfb && S.sh[0] && S.sh[0]->xfb && g_xfb_on);
    int prep = prepare_draw((prim == 7 || exp_qs) ? 4 : prim, prim == 7 || exp_qs);
    if (!prep) return;
    vd3_draw(0, d);
    if (g_lyr_cap && g_lyr_n < 8) { g_lyr[g_lyr_n].idxed = 0; g_lyr[g_lyr_n].d = *d; g_lyr_n++; }   // (after prepare_draw, which arms the capture for the pass's first draw)
    VkCommandBuffer cb = vk_cmd();
    int g_ok = draw_allowed(); if (g_ok == 2 || (g_tracing && g_x_tracepass >= 0)) trace_draw("draw", d->prim, (uint32_t)d->count, (uint32_t)d->instances, -1);
    if (g_tracing && g_x_tracepass >= 0) VKLOG("  draw params: first %d count %u base_instance %d instances %d", d->first, (unsigned)d->count, d->base_instance, d->instances);
    if (g_tracing && g_x_tracepass >= 0 && !d->ind && S.vbuf[0].address) {   // the first vertices stream 0 gives the draw (with the deferred updates), every word as a float
        uint32_t st = S.vstream[0].stride ? S.vstream[0].stride : 16, nw = st / 4 < 16 ? st / 4 : 16;
        for (uint32_t v = 0; v < (uint32_t)d->count && v < 4; v++) { uint64_t o = (uint64_t)((uint32_t)d->first + v) * st; if (o + nw * 4 > S.vbuf[0].size) break;
            float w[16]; vk_ubd_read(S.vbuf[0].address + o, nw * 4, (uint8_t *)w); char t[400]; int k = 0; for (uint32_t i = 0; i < nw; i++) k += snprintf(t + k, sizeof t - k, " %g", w[i]);
            VKLOG("  vertex %u of stream 0 (+%llu):%s", (uint32_t)d->first + v, (unsigned long long)o, t); } }
    if (g_var_now == 10 && prim == 7) g_ok = 0; if (g_var_now == 11 && prim != 7) g_ok = 0;   // bisection: quads from the found draw on, or the rest
    { static int nq, nn; if (g_var_now) { if (prim == 7) nq++; else nn++; if ((nq + nn) % 50 == 1) VKLOG("draws from the found one on: %d quads, %d others", nq, nn); } }
    uint32_t inst = d->instances ? (uint32_t)d->instances : 1;
    { static int n; if (n < 12 && (d->ind || (uint32_t)d->count > (1u << 20) || inst > (1u << 16))) { n++;
        VKLOG("unusual draw: count %u instances %u indirect %#llx prim %d first %d", (unsigned)d->count, inst, (unsigned long long)d->ind, d->prim, d->first); } }
    if (prep == 2) {
        if (!g_ok || (dbg_draw() & 1)) return;
        if (prim == 7) {
            uint32_t nq = (uint32_t)d->count / 4; if (!nq) return;
            vbuf_bound_cap(&g_gd_cap, (uint32_t)d->first, nq * 4, (uint32_t)d->base_instance, inst);
            g_gd_cap.indexed = 1; g_gd_cap.ib = quad_index_buffer(&nq); g_gd_cap.io = 0; g_gd_cap.it = VK_INDEX_TYPE_UINT32;
            g_gd_cap.count = nq * 6; g_gd_cap.inst = inst; g_gd_cap.voff = d->first; g_gd_cap.first_inst = (uint32_t)d->base_instance;
        } else if (exp_qs) {
            VkBuffer qb; VkDeviceSize qo;
            int n = quad_strip_indices((uint32_t)d->count, NULL, 2, (uint32_t)d->first, 0, &qb, &qo); if (!n) return;
            vbuf_bound_cap(&g_gd_cap, (uint32_t)d->first, (uint32_t)d->count, (uint32_t)d->base_instance, inst);
            g_gd_cap.indexed = 1; g_gd_cap.ib = qb; g_gd_cap.io = qo; g_gd_cap.it = VK_INDEX_TYPE_UINT32;
            g_gd_cap.count = (uint32_t)n; g_gd_cap.inst = inst; g_gd_cap.voff = 0; g_gd_cap.first_inst = (uint32_t)d->base_instance;
        } else {
            if (prim == 2) VKRED_ONCE(54, "line loops drawn as line strips");
            vbuf_bound_cap(&g_gd_cap, (uint32_t)d->first, (uint32_t)d->count, (uint32_t)d->base_instance, inst);
            g_gd_cap.indexed = 0; g_gd_cap.count = (uint32_t)d->count; g_gd_cap.inst = inst; g_gd_cap.first = (uint32_t)d->first; g_gd_cap.first_inst = (uint32_t)d->base_instance;
        }
        g_gd[g_gd_n++] = g_gd_cap;
        return;
    }
    if (d->ind) {
        VkBuffer b; VkDeviceSize o;
        if (g_tf_on && S.sh[0] && S.sh[0]->xfb) VKRED_ONCE(84, "indirect draw under transform feedback: not captured");
        if (vk_buf_at(d->ind, 16, &b, &o)) if (!(dbg_draw() & 1) && g_ok) vkCmdDrawIndirect(cb, b, o, 1, 16); else VKRED_ONCE(53, "indirect draw arguments outside the memory pools");
        return;
    }
    if (prim == 7) {   // quads: the triangle list indices of one static buffer (built once), the first vertex as the vertex offset
        uint32_t nq = (uint32_t)d->count / 4; if (!nq) return;
        vbuf_bound(cb, (uint32_t)d->first, nq * 4, (uint32_t)d->base_instance, inst);
        if (g_tf_on && S.sh[0] && S.sh[0]->xfb) VKRED_ONCE(85, "quads under transform feedback: not captured");
        VkBuffer qb = quad_index_buffer(&nq);
        bc_index(cb, qb, 0, VK_INDEX_TYPE_UINT32); if (!(dbg_draw() & 1) && g_ok) vkCmdDrawIndexed(cb, nq * 6, inst, 0, g_var_now == 4 ? 0 : d->first, (uint32_t)d->base_instance); return; }
    if (exp_qs) {
        VkBuffer qb; VkDeviceSize qo;
        int n = quad_strip_indices((uint32_t)d->count, NULL, 2, (uint32_t)(g_var_now == 4 ? 0 : d->first), 0, &qb, &qo);
        if (!n) return;
        vbuf_bound(cb, (uint32_t)d->first, (uint32_t)d->count, (uint32_t)d->base_instance, inst);
        bc_index(cb, qb, qo, VK_INDEX_TYPE_UINT32);
        if (!(dbg_draw() & 1) && g_ok) vkCmdDrawIndexed(cb, (uint32_t)n, inst, 0, 0, (uint32_t)d->base_instance);
        return;
    }
    if (prim == 2) VKRED_ONCE(54, "line loops drawn as line strips");
    vbuf_bound(cb, (uint32_t)d->first, (uint32_t)d->count, (uint32_t)d->base_instance, inst);
    if (!(dbg_draw() & 1) && g_ok) { int xf = xfb_begin(cb); vkCmdDraw(cb, (uint32_t)d->count, inst, (uint32_t)d->first, (uint32_t)d->base_instance); if (xf) xfb_end(cb, prim, (uint32_t)d->count, inst); }
}
static void draw_idx(const p_draw_idx *d) {
    if (P_sp_capture && P_nsp < 16) { P_sp[P_nsp].idxed = 1; P_sp[P_nsp].di = *d; P_nsp++; }
    if (d->mdi_cnt) VKRED_ONCE(55, "multi-draw indirect (indexed) with a count: drawn once");
    int prim = d->prim;
    g_draw_binst = d->ind ? 0 : (uint32_t)d->base_instance;   // before prepare_draw (see draw)
    int exp_qs = (prim == 8 && !d->ind);
    g_gd_req_ind = d->ind != 0; g_gd_req_tf = (g_tf_on && V.has_xfb && S.sh[0] && S.sh[0]->xfb && g_xfb_on);
    int prep = prepare_draw((prim == 7 || exp_qs) ? 4 : prim, 1);
    if (!prep) return;
    vd3_draw(1, d);
    if (g_lyr_cap && g_lyr_n < 8) { g_lyr[g_lyr_n].idxed = 1; g_lyr[g_lyr_n].di = *d; g_lyr_n++; }
    VkCommandBuffer cb = vk_cmd();
    int g_ok = draw_allowed(); if (g_ok == 2 || (g_tracing && g_x_tracepass >= 0)) trace_draw("indexed draw", d->prim, (uint32_t)d->count, (uint32_t)d->instances, d->itype);
    if (g_var_now == 11) g_ok = 0;
    VkIndexType it = d->itype == 0 ? VK_INDEX_TYPE_UINT8_EXT : d->itype == 1 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
    uint32_t isz = d->itype == 0 ? 1 : d->itype == 1 ? 2 : 4;
    VkBuffer ib; VkDeviceSize io;
    if (!vk_buf_at(d->ibuf, 1, &ib, &io)) { VKRED_ONCE(56, "index buffer outside the memory pools"); return; }
    if (g_vd_cur) vd_range(2, 0, 0, d->ibuf, 256);
    if (prep == 2) {
        if (!g_ok || (dbg_draw() & 1)) return;
        uint32_t inst = d->instances ? (uint32_t)d->instances : 1;
        if (prim == 7) {
            VkBuffer b; VkDeviceSize o; int n = quad_indices((uint32_t)d->count, (const uint8_t *)(uintptr_t)d->ibuf, d->itype, 0, &b, &o); if (!n) return;
            g_gd_cap.indexed = 1; g_gd_cap.ib = b; g_gd_cap.io = o; g_gd_cap.it = VK_INDEX_TYPE_UINT32;
            g_gd_cap.count = (uint32_t)n; g_gd_cap.inst = inst; g_gd_cap.voff = d->base_vertex; g_gd_cap.first_inst = (uint32_t)d->base_instance;
        } else if (exp_qs) {
            VkBuffer b; VkDeviceSize o; int n = quad_strip_indices((uint32_t)d->count, (const uint8_t *)(uintptr_t)d->ibuf, d->itype, 0, S.prim_restart, &b, &o); if (!n) return;
            g_gd_cap.indexed = 1; g_gd_cap.ib = b; g_gd_cap.io = o; g_gd_cap.it = VK_INDEX_TYPE_UINT32;
            g_gd_cap.count = (uint32_t)n; g_gd_cap.inst = inst; g_gd_cap.voff = d->base_vertex; g_gd_cap.first_inst = (uint32_t)d->base_instance;
        } else {
            if (d->itype == 0 && !V.has_u8) {
                uint32_t cnt = (uint32_t)d->count;
                const uint8_t *src = (const uint8_t *)(uintptr_t)d->ibuf;
                uint16_t *w = vk_scratch((VkDeviceSize)cnt * 2, 2, &ib, &io);
                for (uint32_t i = 0; i < cnt; i++) w[i] = src[i];
                it = VK_INDEX_TYPE_UINT16; isz = 2;
            }
            if (io % isz) { VKRED_ONCE(57, "index buffer offset not aligned to its index size"); return; }
            g_gd_cap.indexed = 1; g_gd_cap.ib = ib; g_gd_cap.io = io; g_gd_cap.it = it;
            g_gd_cap.count = (uint32_t)d->count; g_gd_cap.inst = inst; g_gd_cap.voff = d->base_vertex; g_gd_cap.first_inst = (uint32_t)d->base_instance;
        }
        g_gd[g_gd_n++] = g_gd_cap;
        return;
    }
    if (g_ubolog_key && S.sh[0] && S.sh[0]->key == g_ubolog_key && g_ubolog_n > 0) {   // DM_VK_UBO_LOG: the index data the draw reads (CPU view at replay)
        const uint8_t *ix = (const uint8_t *)(uintptr_t)d->ibuf; uint64_t h = 1469598103934665603ull; uint32_t mn = ~0u, mx = 0;
        for (uint32_t i = 0; i < (uint32_t)d->count; i++) { uint32_t v = isz == 1 ? ix[i] : isz == 2 ? ((const uint16_t *)ix)[i] : ((const uint32_t *)ix)[i]; h = (h ^ v) * 1099511628211ull; if (v < mn) mn = v; if (v > mx) mx = v; }
        VKLOG("ubo: present %llu index buffer %#llx count %d base vertex %d indirect %#llx hash %016llx range %u..%u", (unsigned long long)g_tex_frame, (unsigned long long)d->ibuf, d->count, d->base_vertex,
              (unsigned long long)d->ind, (unsigned long long)h, mn, mx);
        if (S.vbuf[0].address && mn != ~0u) { uint32_t st = S.vstream[0].stride ? S.vstream[0].stride : 12; uint64_t v0 = (uint64_t)(int64_t)d->base_vertex + mn;   // the first vertex this draw reads, every word
            if ((v0 + 1) * st <= S.vbuf[0].size) { const float *vf = (const float *)(uintptr_t)(S.vbuf[0].address + v0 * st); char t[512]; int k = 0;
                for (uint32_t i = 0; i < st / 4 && i < 24; i++) k += snprintf(t + k, sizeof t - k, " %g", vf[i]);
                VKLOG("ubo: present %llu first vertex read (%llu):%s", (unsigned long long)g_tex_frame, (unsigned long long)v0, t); } }
        static uint64_t dumped; if (dumped != h && S.vbuf[0].address && d->count <= 4096) { dumped = h; char t[1024]; int k = 0; uint32_t i0 = 0;   // once per index data: every index,
            for (uint32_t i = 0; i < (uint32_t)d->count; i++) { uint32_t v = isz == 1 ? ix[i] : isz == 2 ? ((const uint16_t *)ix)[i] : ((const uint32_t *)ix)[i];   // then every word of stream 0's vertices
                k += snprintf(t + k, sizeof t - k, " %u", v); if (k > 900 || i + 1 == (uint32_t)d->count) { VKLOG("ubo: indices from %u:%s", i0, t); k = 0; i0 = i + 1; } }
            uint32_t st = S.vstream[0].stride ? S.vstream[0].stride : 12, nv = (uint32_t)(S.vbuf[0].size / st);
            for (uint32_t i = 0; i < nv && i <= mx; i++) { const float *vf = (const float *)(uintptr_t)(S.vbuf[0].address + (uint64_t)i * st);   // every word of stream 0's vertex (up to 8)
                for (uint32_t w = 0; w < st / 4 && w < 8; w++) k += snprintf(t + k, sizeof t - k, "%s%g", w ? "," : " ", vf[w]);
                if (k > 800 || i + 1 == nv || i == mx) { VKLOG("ubo: vertices to %u:%s", i, t); k = 0; } } } }
    uint32_t inst = d->instances ? (uint32_t)d->instances : 1;
    { static int n; if (n < 12 && (d->itype == 0 || d->ind || (uint32_t)d->count > (1u << 20) || inst > (1u << 16))) { n++;
        VKLOG("unusual indexed draw: itype %d count %u instances %u indirect %#llx prim %d base vertex %d", d->itype, (unsigned)d->count, inst, (unsigned long long)d->ind, d->prim, d->base_vertex); } }
    if (d->ind) {
        if (d->itype == 0 && !V.has_u8) { VKRED_ONCE(59, "indirect draw with 8-bit indices on device without VK_EXT_index_type_uint8: skipped"); return; }
        VkBuffer b; VkDeviceSize o; bc_index(cb, ib, io, it); if (vk_buf_at(d->ind, 20, &b, &o)) if (!(dbg_draw() & 1) && g_ok) vkCmdDrawIndexedIndirect(cb, b, o, 1, 20); return;
    }
    if (prim == 7) { VkBuffer b; VkDeviceSize o; int n = quad_indices((uint32_t)d->count, (const uint8_t *)(uintptr_t)d->ibuf, d->itype, 0, &b, &o); if (!n) return;
        bc_index(cb, b, o, VK_INDEX_TYPE_UINT32); if (!(dbg_draw() & 1) && g_ok) vkCmdDrawIndexed(cb, (uint32_t)n, inst, 0, d->base_vertex, (uint32_t)d->base_instance); return; }
    if (exp_qs) { VkBuffer b; VkDeviceSize o; int n = quad_strip_indices((uint32_t)d->count, (const uint8_t *)(uintptr_t)d->ibuf, d->itype, 0, S.prim_restart, &b, &o); if (!n) return;
        bc_index(cb, b, o, VK_INDEX_TYPE_UINT32); if (!(dbg_draw() & 1) && g_ok) vkCmdDrawIndexed(cb, (uint32_t)n, inst, 0, d->base_vertex, (uint32_t)d->base_instance); return; }
    if (d->itype == 0 && !V.has_u8) {   // CPU widen u8 -> u16 when VK_EXT_index_type_uint8 is absent
        uint32_t cnt = (uint32_t)d->count;
        const uint8_t *src = (const uint8_t *)(uintptr_t)d->ibuf;
        uint16_t *w = vk_scratch((VkDeviceSize)cnt * 2, 2, &ib, &io);
        for (uint32_t i = 0; i < cnt; i++) w[i] = src[i];
        it = VK_INDEX_TYPE_UINT16; isz = 2;
    }
    if (io % isz) { VKRED_ONCE(57, "index buffer offset not aligned to its index size"); return; }
    bc_index(cb, ib, io, it);
    if (!(dbg_draw() & 1) && g_ok) { int xf = xfb_begin(cb); vkCmdDrawIndexed(cb, (uint32_t)d->count, inst, 0, d->base_vertex, (uint32_t)d->base_instance); if (xf) xfb_end(cb, prim, (uint32_t)d->count, inst); }
}
static nvn_hmap g_cpipes = {.klen = 24};   // {shader, its integer-texel bindings}
static pthread_mutex_t g_cpipe_mu = PTHREAD_MUTEX_INITIALIZER;   // the replay thread and compute_warm
#if defined(DM_OHOS)
static int cs_skip_hmma(vkshader_t *cs) {
    // On OHOS/Maleoon, libbishenggpucompiler hangs indefinitely compiling massive Switch 2
    // Ampere Tensor-Core HMMA compute shaders (dmsh_hmma*, e.g. NDVE neural video enhancer),
    // and segfaults (sig=11 addr=0x18) on giant (>128 KB) compute shaders using OpImageGather ConstOffsets.
    if (cs->hmma_skip) return cs->hmma_skip == 2;
    static int allow = -1;
    if (allow < 0) { const char *e = getenv("DM_VK_ALLOW_HMMA"); allow = (e && atoi(e)) ? 1 : 0; }
    int skip = 0;
    if (!allow && cs->spv && cs->nspv > 16384) {
        if (memmem(cs->spv, (size_t)cs->nspv * 4, "dmsh_hmma", 9) != NULL) skip = 1;
        else if (cs->nspv > 32768) {
            const uint32_t *w = cs->spv; uint32_t nw = cs->nspv;
            for (uint32_t i = 5; i < nw;) {
                uint32_t n = w[i] >> 16, op = w[i] & 0xffff;
                if (!n || i + n > nw) break;
                if (op == 96 && n >= 7 && (w[i + 6] & 0x20u)) { skip = 1; break; }   // OpImageGather with ConstOffsets (0x20)
                i += n;
            }
        }
    }
    cs->hmma_skip = skip ? 2 : 1;
    return skip;
}
#endif
static VkPipeline compute_build(vkshader_t *cs, uint64_t um, uint64_t im) {   // (VkPipeline)1 when it fails
#if defined(DM_OHOS)
    if (cs_skip_hmma(cs)) {
        VKLOG("skipping HMMA compute shader %016llx (%u KB) on OHOS/Maleoon", (unsigned long long)cs->key, (unsigned)(cs->nspv * 4 / 1024));
        return (VkPipeline)1;
    }
#endif
    VkDescriptorSetLayout dsl[5] = {cs->dsl}; int nsets = 1; VkPipeline p;
#if defined(DM_OHOS)
    if (cs->pool_set == 1) { dsl[1] = cs->pool_dsl; nsets = 2; }
#endif
    int bs = build_begin();   // (the crash dump's note: build_pipeline)
    if (bs >= 0) { snprintf(g_build[bs].what, sizeof g_build[bs].what, "compute pipeline, shader %016llx, integer-texel views %#llx/%#llx", (unsigned long long)cs->key, (unsigned long long)um, (unsigned long long)im); g_build[bs].phase = 1; }
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, vk_shader_module(cs, um, im, 0, 0), "main", NULL}, vk_pipeline_layout(dsl, nsets), VK_NULL_HANDLE, -1};
    if (bs >= 0) g_build[bs].phase = 2;
    VkResult r = vkCreateComputePipelines(V.dev, V.pcache, 1, &ci, NULL, &p); build_end(bs);
    if (r) { LOG("[RED] [vk] compute pipeline failed: %016llx", (unsigned long long)cs->key); p = (VkPipeline)1; }
    return p;
}
// Compute pipelines made ahead. One depends only on its shader (and integer-texel variants, rare), and building one costs Adreno 45-105 ms: Super Mario Odyssey's
// particle emitters run on compute shaders (EffectPtcl), and the first cap throw at a breakable object built one on the replay thread (a 65 ms frame), the first scenes
// several. A game has few (Odyssey 41), so at the first submission a background thread builds every compute shader in the bundle with no integer-texel variant
static void *compute_warm(void *arg) {
    (void)arg; pthread_setname_np(pthread_self(), "vk compute warm"); setpriority(PRIO_PROCESS, 0, 10);
    int vk_shader_keys(uint32_t stage, uint64_t *out, int max); static uint64_t keys[4096]; int n = vk_shader_keys(5, keys, 4096), made = 0; uint64_t t0 = tick();
    for (int i = 0; i < n; i++) {
        uint64_t ck[3] = {keys[i], 0, 0};
        pthread_mutex_lock(&g_cpipe_mu); int have = nvn_hm_get(&g_cpipes, ck) != NULL; pthread_mutex_unlock(&g_cpipe_mu);
        vkshader_t *cs = have ? NULL : vk_shader(keys[i], 5); if (!cs) continue;
        VkPipeline p = compute_build(cs, 0, 0); made++;
        pthread_mutex_lock(&g_cpipe_mu); if (!nvn_hm_get(&g_cpipes, ck)) nvn_hm_put(&g_cpipes, ck, p); else if (p != (void *)1) vkDestroyPipeline(V.dev, p, NULL); pthread_mutex_unlock(&g_cpipe_mu);
    }
    VKLOG("compute pipelines made ahead: %d of %d compute shaders in %.0f ms", made, n, (tick() - t0) / 1e6);
    return NULL;
}
static void compute_warm_start(void) {
    if (getenv("DM_VK_NOPREWARM")) return;
#if defined(DM_OHOS)
    // On OHOS/Maleoon, pre-compiling every unused compute shader in shaders.dmsv can put
    // libbishenggpucompiler into an infinite loop while holding V.pcache's internal mutex,
    // deadlocking subsequent vkCreateGraphicsPipelines() on the replay thread during track loads.
    // Opt-in via DM_VK_PREWARM=1.
    { const char *e = getenv("DM_VK_PREWARM"); if (!(e && atoi(e))) return; }
#endif
    pthread_t t; pthread_attr_t a; pthread_attr_init(&a); pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED); pthread_create(&t, &a, compute_warm, NULL); pthread_attr_destroy(&a);
}
#if defined(DM_OHOS)
static int is_rgb_color_fmt(VkFormat fmt) {
    return fmt == VK_FORMAT_R8G8B8A8_UNORM || fmt == VK_FORMAT_R8G8B8A8_SRGB ||
           fmt == VK_FORMAT_B10G11R11_UFLOAT_PACK32 || fmt == VK_FORMAT_R16G16B16A16_SFLOAT ||
           fmt == VK_FORMAT_A2B10G10R10_UNORM_PACK32;
}
static vkimg_t *cs_color_img_out(const vkshader_t *cs) {
    for (int i = 0; i < cs->nbind; i++) {
        const dmsv_bind *b = &cs->b[i];
        if (b->kind != RK_IMG && b->kind != RK_IMG_UBO) continue;
        uint64_t h = b->kind == RK_IMG ? (b->reg >= 0 && b->reg < 32 ? bound_handle(S.img[5][b->reg]) : 0) : bound_handle(ubo_word(5, b->reg, b->off));
        int tid = (int)(h & 0xfffff);
        const view_t *v = NULL; const tex_t *t = NULL;
        if (!tid || !vk_tex_by_id(tid, &v, &t) || !t) continue;
        vkimg_t *im = vk_tex(t);
        if (im && im->aspect == VK_IMAGE_ASPECT_COLOR_BIT && im->w >= 640 && im->h >= 360 && is_rgb_color_fmt(im->fmt)) return im;
    }
    return NULL;
}
#endif
static void dispatch(const p_dispatch *d) {
    vkshader_t *cs = S.sh[5];
    if (!cs) { VKRED_ONCE(60, "dispatch with no compute shader in the bundle: skipped"); return; }
    vd3_draw(2, d);
#if defined(DM_OHOS)
    if (cs_skip_hmma(cs)) {
        static int hlog;
        if (hlog++ < 16) VKLOG("skipping HMMA dispatch %016llx (%u KB) before stage_set", (unsigned long long)cs->key, (unsigned)(cs->nspv * 4 / 1024));
        vkimg_t *dst = cs_color_img_out(cs);
        vkimg_t *src = (g_last_cs_img && dst && dst != g_last_cs_img && (dst->w > g_last_cs_img->w || dst->h > g_last_cs_img->h))
                       ? g_last_cs_img
                       : (g_last_rt_img && dst && dst != g_last_rt_img && (dst->w > g_last_rt_img->w || dst->h > g_last_rt_img->h))
                         ? g_last_rt_img : NULL;
        if (dst && src) {
            vk_end_pass_land();
            VkCommandBuffer cb = vk_cmd();
            vk_tex_prepare(cb, dst);
            vk_img_barrier_all(cb);
            static int blog, rtblog;
            int is_cs = src == g_last_cs_img;
            VkImageBlit r = {
                {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {(int32_t)src->w, (int32_t)src->h, 1}},
                {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {(int32_t)dst->w, (int32_t)dst->h, 1}}
            };
            vkCmdBlitImage(cb, src->img, VK_IMAGE_LAYOUT_GENERAL, dst->img, VK_IMAGE_LAYOUT_GENERAL, 1, &r, VK_FILTER_LINEAR);
            vk_img_barrier_all(cb);
            if ((is_cs && blog++ < 4) || (!is_cs && rtblog++ < 8))
                VKLOG("HMMA fallback blit %s %ux%u(fmt %d) -> %ux%u(fmt %d) (shader %016llx frame=%llu draws=%llu)",
                      is_cs ? "cs" : "rt", src->w, src->h, src->fmt, dst->w, dst->h, dst->fmt, (unsigned long long)cs->key,
                      (unsigned long long)g_tex_frame, (unsigned long long)(is_cs ? 0 : g_last_rt_draws));
            if (is_cs) g_last_cs_img = NULL;
            else { g_last_rt_img = NULL; g_last_rt_draws = 0; }
        }
        return;
    }
#endif
    g_vkst.dispatches++;
    vk_end_pass_land();
    VkCommandBuffer cb = vk_cmd();
    VkDescriptorSetLayout dsl[5] = {cs->dsl}; int nsets = 1;
#if defined(DM_OHOS)
    if (cs->pool_set == 1) { dsl[1] = cs->pool_dsl; nsets = 2; }
#endif
    VkPipelineLayout layout = vk_pipeline_layout(dsl, nsets);
    g_dispatch[0] = (uint32_t)d->x; g_dispatch[1] = (uint32_t)d->y; g_dispatch[2] = (uint32_t)d->z;
    g_dispatch_ind = d->ind != 0; g_c0_dim_buf = VK_NULL_HANDLE; g_c0_dim_off = 0;
    uint32_t dofs[96]; VkDescriptorSet set = stage_set(5, cs, dofs);
#if defined(DM_OHOS)
    VkDescriptorSet pset = (cs->pool_set == 1) ? stage_pool_set(5, cs) : VK_NULL_HANDLE;
#endif
    g_dispatch_ind = 0;
    uint64_t ck[3] = {cs->key, g_num_um, g_num_im};
    pthread_mutex_lock(&g_cpipe_mu); VkPipeline p = nvn_hm_get(&g_cpipes, ck); pthread_mutex_unlock(&g_cpipe_mu);
    if (!p) {
        uint64_t tb = g_prof_on ? tick() : 0; p = compute_build(cs, ck[1], ck[2]); if (g_prof_on) g_prof_ns[7] += tick() - tb;
        pthread_mutex_lock(&g_cpipe_mu); VkPipeline had = nvn_hm_get(&g_cpipes, ck);
        if (had) { if (p != (void *)1) vkDestroyPipeline(V.dev, p, NULL); p = had; } else nvn_hm_put(&g_cpipes, ck, p);   // (compute_warm made it meanwhile)
        pthread_mutex_unlock(&g_cpipe_mu);
    }
    if (p == (void *)1) return;
    vk_img_barrier_all(cb);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, (uint32_t)cs->ndyn, dofs);
#if defined(DM_OHOS)
    if (pset) vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 1, 1, &pset, 0, NULL);
#endif
    if (d->ind) {
        VkBuffer b; VkDeviceSize o;
        if (vk_buf_at(d->ind, 12, &b, &o)) {
            if (g_c0_dim_buf) {
                VkBufferCopy r0 = {o, g_c0_dim_off + 0x200, 12};
                vkCmdCopyBuffer(cb, b, g_c0_dim_buf, 1, &r0);
                if (dm_sdk_ounce()) {
                    VkBufferCopy r1 = {o, g_c0_dim_off + 4, 12};
                    vkCmdCopyBuffer(cb, b, g_c0_dim_buf, 1, &r1);
                }
                VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_UNIFORM_READ_BIT};
                vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
            }
            vkCmdDispatchIndirect(cb, b, o);
        }
    }
#if defined(DM_OHOS)
    else vkCmdDispatch(cb, (uint32_t)d->x, (uint32_t)d->y * (cs->y_mul ? cs->y_mul : 1u), (uint32_t)d->z);
#else
    else vkCmdDispatch(cb, (uint32_t)d->x, (uint32_t)d->y, (uint32_t)d->z);
#endif
    vk_img_barrier_all(cb);
#if defined(DM_OHOS)
    { vkimg_t *out_im = cs_color_img_out(cs); if (out_im) g_last_cs_img = out_im; }
#endif
    if (crumbs_on()) { crumb_t *c = crumb_cur(); if (c->n < 8) { c->k[c->n][0] = 0; c->k[c->n][1] = 0; c->k[c->n][2] = cs->key; c->n++; } crumb_mark(1); }
    if (g_x_tracepass == -2 && g_tex_frame >= g_trace_from && g_tex_frame <= g_trace_to) VKLOG("--- dispatch %016llx %dx%dx%d%s after pass %d", (unsigned long long)cs->key, d->x, d->y, d->z, d->ind ? " (indirect)" : "", g_sub_pass - 1);   // (DM_VK_TRACE_PASS=-2 lists the dispatches too)
}

// ---------------- copies and clears ----------------
static VkImageSubresourceLayers sub_of(vkimg_t *im, const view_t *v, int has_v, int z) {
    uint32_t lv = has_v && v->set_levels ? v->base_level : 0, ly = has_v && v->set_layers ? v->min_layer : 0;
    int layered = im->layers > 1;
    return (VkImageSubresourceLayers){im->aspect & VK_IMAGE_ASPECT_COLOR_BIT ? VK_IMAGE_ASPECT_COLOR_BIT : (im->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_STENCIL_BIT), lv, ly + (layered ? (uint32_t)z : 0), 1};
}
static void copy_b2t(const p_copy_b2t *c, int to_texture) {
    vk_end_pass_land();
    vkimg_t *im = vk_tex(c->tex); const vkfmt_t *f = vk_fmt(c->tex->d.format);
    if (!im || !f) return;
    VkBuffer b; VkDeviceSize o;
    if (!vk_buf_at(c->src, 1, &b, &o)) { VKRED_ONCE(70, "buffer of a buffer ↔ texture copy outside the memory pools"); return; }
    VkCommandBuffer cb = vk_cmd(); vk_tex_prepare(cb, im); vk_img_barrier_all(cb);
    unsigned bw = f->bw ? f->bw : 1, bh = f->bh ? f->bh : 1;
    uint32_t rowlen = S.row_stride > 0 && f->bpb ? (uint32_t)(S.row_stride / f->bpb) * bw : 0;
    uint32_t imgh = S.image_stride > 0 && S.row_stride > 0 ? (uint32_t)(S.image_stride / S.row_stride) * bh : 0;
    int layered = im->layers > 1, depth = c->r.depth ? c->r.depth : 1;
    VkBufferImageCopy r = {o, rowlen, imgh, sub_of(im, &c->view, c->has_view, c->r.zoffset), {c->r.xoffset, c->r.yoffset, layered ? 0 : c->r.zoffset},
                           {(uint32_t)c->r.width, (uint32_t)(c->r.height ? c->r.height : 1), layered ? 1 : (uint32_t)depth}};
    if (layered) r.imageSubresource.layerCount = (uint32_t)depth;
    if (f->dec) {   // a BC format the device lacks (gfx_vk_tex.c bc_decode): the blocks decoded on the CPU from the buffer's memory as the replay reaches the copy
        if (!to_texture) { VKRED_ONCE(71, "copy of a BC texture decoded on the CPU into a buffer: skipped"); return; }
        uint32_t w = (uint32_t)c->r.width, h = (uint32_t)(c->r.height ? c->r.height : 1), nz = (uint32_t)depth;
        size_t pitch = S.row_stride > 0 ? (size_t)S.row_stride : (size_t)((w + 3) / 4) * f->bpb, slice = S.image_stride > 0 ? (size_t)S.image_stride : pitch * ((h + 3) / 4), out = (size_t)w * h * f->dbpp;
        VkBuffer sb; VkDeviceSize so; uint8_t *p = vk_scratch(out * nz, 16, &sb, &so);
        for (uint32_t z = 0; z < nz; z++) vk_bc_decode(f, (const uint8_t *)(uintptr_t)c->src + z * slice, pitch, w, h, 1, p + z * out);
        b = sb; r.bufferOffset = so; r.bufferRowLength = 0; r.bufferImageHeight = 0;
    }
    if (g_watch_off >= 0) { char w[96]; snprintf(w, sizeof w, "buffer copy %s (buffer %#llx, %dx%d)", to_texture ? "destination" : "source", (unsigned long long)c->src, c->r.width, c->r.height); vk_watch(im, w); }
    if (to_texture) { vkCmdCopyBufferToImage(cb, b, im->img, VK_IMAGE_LAYOUT_GENERAL, 1, &r); im->gpu_w = 1; img_col_dirty(im); }
    else { vkCmdCopyImageToBuffer(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, b, 1, &r);
        void vk_gpu_wrote(uint64_t a, uint64_t n); vkpool_t *p = vk_pool_of(c->src, 1); vk_gpu_wrote(c->src, p ? p->hi - c->src : 1); }   // (to the pool's end: the copy's extent in memory is not worked out here)
    vk_img_barrier_all(cb);
}
// Scaled copies of depth and stencil: Adreno blits no depth-stencil format (Pokémon Legends: Arceus copies its 1920x1080 D24S8 depth to a 480x270 one, which stayed unwritten), so each
// aspect goes image → buffer, through dm/android/shaders/depthscale.comp (the nearest texel), buffer → image. Two device buffers kept from copy to copy, grown when a region needs more
#include "depthscale_comp.spv.h"
static struct { VkPipeline p; VkPipelineLayout pl; VkDescriptorSetLayout dl; VkDescriptorPool dp; VkBuffer b[2]; VkDeviceMemory m[2]; VkDeviceSize n[2]; VkDescriptorSet set; int bad; } g_dsc;
static int dsc_init(void) {
    if (g_dsc.p || g_dsc.bad) return !g_dsc.bad;
    VkDescriptorSetLayoutBinding lb[2] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}, {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
    VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 2, lb};
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 20};
    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 128};
    VkDescriptorPoolCreateInfo pi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 64, 1, &ps};
    VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof depthscale_comp_spv, depthscale_comp_spv}; VkShaderModule sm = VK_NULL_HANDLE;
    if (vkCreateDescriptorSetLayout(V.dev, &li, NULL, &g_dsc.dl) || vkCreateDescriptorPool(V.dev, &pi, NULL, &g_dsc.dp) || vkCreateShaderModule(V.dev, &mi, NULL, &sm)) { g_dsc.bad = 1; return 0; }
    VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &g_dsc.dl, 1, &pr};
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main", NULL}};
    if (vkCreatePipelineLayout(V.dev, &pli, NULL, &g_dsc.pl) || (ci.layout = g_dsc.pl, vkCreateComputePipelines(V.dev, VK_NULL_HANDLE, 1, &ci, NULL, &g_dsc.p))) g_dsc.bad = 1;
    vkDestroyShaderModule(V.dev, sm, NULL);
    if (g_dsc.bad) VKLOG("[RED] the scaled depth copy's compute pipeline could not be made");
    return !g_dsc.bad;
}
static int dsc_buf(int i, VkDeviceSize n) {   // buffer i holds at least n bytes
    if (g_dsc.n[i] >= n) return 1;
    if (g_dsc.b[i]) vk_defer_free_buffer(g_dsc.b[i], g_dsc.m[i]);
    g_dsc.b[i] = VK_NULL_HANDLE; g_dsc.n[i] = 0; g_dsc.set = VK_NULL_HANDLE; n = n < (1u << 20) ? 1u << 20 : n + n / 2;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, n, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE};
    if (vkCreateBuffer(V.dev, &bi, NULL, &g_dsc.b[i])) return 0;
    VkMemoryRequirements rq; vkGetBufferMemoryRequirements(V.dev, g_dsc.b[i], &rq);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, rq.size, vk_mem_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0)};
    if (vkAllocateMemory(V.dev, &ai, NULL, &g_dsc.m[i])) { vkDestroyBuffer(V.dev, g_dsc.b[i], NULL); g_dsc.b[i] = VK_NULL_HANDLE; return 0; }
    vkBindBufferMemory(V.dev, g_dsc.b[i], g_dsc.m[i], 0); g_dsc.n[i] = n;
    return 1;
}
static int depth_scale(VkCommandBuffer cb, vkimg_t *s, vkimg_t *d, VkImageSubresourceLayers ss, VkImageSubresourceLayers ds, const p_copy_t2t *k) {   // 1: copied
    if (s->fmt != d->fmt || !(s->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) || s->aspect != d->aspect || !dsc_init()) return 0;
    uint32_t sw = (uint32_t)k->sr.width, sh = (uint32_t)k->sr.height, dw = (uint32_t)k->dr.width, dh = (uint32_t)k->dr.height;
    for (int a = 0; a < 2; a++) {
        VkImageAspectFlags as = a ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT; if (!(s->aspect & as)) continue;
        uint32_t bytes = a ? 1 : s->fmt == VK_FORMAT_D16_UNORM ? 0 : 4; if (!bytes) return 0;   // (16-bit depth: two texels a word, not handled)
        if (!dsc_buf(0, ((VkDeviceSize)sw * sh * bytes + 3) & ~3ull) || !dsc_buf(1, ((VkDeviceSize)dw * dh * bytes + 3) & ~3ull)) return 0;
        if (!g_dsc.set) {
            VkDescriptorSetAllocateInfo sa = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, g_dsc.dp, 1, &g_dsc.dl};
            if (vkAllocateDescriptorSets(V.dev, &sa, &g_dsc.set)) { g_dsc.set = VK_NULL_HANDLE; VKRED_ONCE(76, "scaled depth copy: no descriptor set left"); return 0; }
            VkDescriptorBufferInfo bi[2] = {{g_dsc.b[0], 0, VK_WHOLE_SIZE}, {g_dsc.b[1], 0, VK_WHOLE_SIZE}};
            VkWriteDescriptorSet w[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, g_dsc.set, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &bi[0], NULL},
                                         {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, g_dsc.set, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &bi[1], NULL}};
            vkUpdateDescriptorSets(V.dev, 2, w, 0, NULL);
        }
        VkImageSubresourceLayers sl = ss, dl = ds; sl.aspectMask = as; dl.aspectMask = as;
        VkBufferImageCopy r = {0, 0, 0, sl, {k->sr.xoffset, k->sr.yoffset, 0}, {sw, sh, 1}};
        vkCmdCopyImageToBuffer(cb, s->img, VK_IMAGE_LAYOUT_GENERAL, g_dsc.b[0], 1, &r); vk_img_barrier_all(cb);
        uint32_t pc[5] = {sw, sh, dw, dh, bytes}, n = bytes == 4 ? dw * dh : (dw * dh + 3) / 4, groups = (n + 63) / 64, gx = groups < 65535 ? groups : 65535, gy = (groups + gx - 1) / gx;
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_dsc.p);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_dsc.pl, 0, 1, &g_dsc.set, 0, NULL);
        vkCmdPushConstants(cb, g_dsc.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
        vkCmdDispatch(cb, gx, gy, 1); vk_img_barrier_all(cb);
        VkBufferImageCopy w = {0, 0, 0, dl, {k->dr.xoffset, k->dr.yoffset, 0}, {dw, dh, 1}};
        vkCmdCopyBufferToImage(cb, g_dsc.b[1], d->img, VK_IMAGE_LAYOUT_GENERAL, 1, &w); vk_img_barrier_all(cb);
    }
    S.bound_pipe = VK_NULL_HANDLE;   // the compute pipeline took the bind point the replay's dispatches use
    return 1;
}
// 仅供显式 copy_t2t 的局部实验：首次遇到格式对时缓存开关，默认保持原路径。
// D32/R32 均为每像素 4 字节；借独立临时 buffer 搬运位模式，不做跨 aspect 的 image copy，
// 也不参与自动 alias。同一次提交中不能复用此 buffer，交给现有 fence 延迟释放。
static bool copy_d32_r32(VkCommandBuffer cb, vkimg_t *s, vkimg_t *d, VkImageSubresourceLayers ss, VkImageSubresourceLayers ds, const p_copy_t2t *c) {
    // Only depth-to-colour: arbitrary R32 values are not valid depth values on all devices.
    if (s->fmt != VK_FORMAT_D32_SFLOAT || d->fmt != VK_FORMAT_R32_SFLOAT) return false;
    static int enabled = -1;
    if (enabled < 0) { const char *e = getenv("DM_VK_D32_R32_COPY"); enabled = e && !strcmp(e, "1"); }
    if (!enabled || (c->flags & DM_COPY_RESOLVE) || s->samples != 1 || d->samples != 1 || s->d != 1 || d->d != 1) return false;
    if (c->sr.width <= 0 || c->sr.height <= 0 || c->sr.width != c->dr.width || c->sr.height != c->dr.height ||
        c->sr.depth < 0 || c->sr.depth > 1 || c->dr.depth < 0 || c->dr.depth > 1) return false;

    // 在原路径裁剪之前校验完整区域；先检查 mip 再移位，用减法避免 offset + size 溢出。
    const vkimg_t *images[2] = {s, d};
    const NVNcopyRegion *regions[2] = {&c->sr, &c->dr};
    const view_t *views[2] = {c->has_sv ? &c->sv : NULL, c->has_dv ? &c->dv : NULL};
    VkImageSubresourceLayers subs[2] = {ss, ds};
    for (int i = 0; i < 2; i++) {
        const vkimg_t *im = images[i]; const NVNcopyRegion *r = regions[i]; const view_t *v = views[i];
        VkImageSubresourceLayers sub = subs[i];
        if (im->vtype != VK_IMAGE_VIEW_TYPE_2D && im->vtype != VK_IMAGE_VIEW_TYPE_2D_ARRAY &&
            im->vtype != VK_IMAGE_VIEW_TYPE_CUBE && im->vtype != VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) return false;
        VkImageAspectFlags aspect = im->fmt == VK_FORMAT_D32_SFLOAT ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        if (!im->img || im->aspect != aspect || sub.aspectMask != aspect || sub.layerCount != 1 ||
            sub.mipLevel >= im->levels || sub.mipLevel >= 32 || sub.baseArrayLayer >= im->layers ||
            r->xoffset < 0 || r->yoffset < 0 || r->zoffset < 0 || (!im->w || !im->h)) return false;
        // sub_of 的层相加是 uint32_t；这里重新计算，拒绝负 z、回绕或单层图的非零 z。
        uint64_t layer = v && v->set_layers ? v->min_layer : 0;
        if (im->layers > 1) layer += (uint32_t)r->zoffset;
        else if (r->zoffset) return false;
        if (layer >= im->layers || layer != sub.baseArrayLayer) return false;
        uint32_t w = im->w >> sub.mipLevel, h = im->h >> sub.mipLevel;
        if (!w) w = 1; if (!h) h = 1;
        if ((uint32_t)r->xoffset >= w || (uint32_t)r->yoffset >= h ||
            (uint32_t)r->width > w - (uint32_t)r->xoffset || (uint32_t)r->height > h - (uint32_t)r->yoffset) return false;
    }
    if (!(s->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) || !(d->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) return false;
    uint32_t w = (uint32_t)c->sr.width, h = (uint32_t)c->sr.height;
    if ((VkDeviceSize)w > UINT64_MAX / 4 / h) return false;
    VkDeviceSize n = (VkDeviceSize)w * h * 4;
    VkBuffer b = VK_NULL_HANDLE; VkDeviceMemory m = VK_NULL_HANDLE;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, n,
        VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE};
    if (vkCreateBuffer(V.dev, &bi, NULL, &b) != VK_SUCCESS) return false;
    VkMemoryRequirements rq; vkGetBufferMemoryRequirements(V.dev, b, &rq);
    uint32_t type = vk_mem_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    if (type == UINT32_MAX) { vkDestroyBuffer(V.dev, b, NULL); return false; }
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, rq.size, type};
    if (vkAllocateMemory(V.dev, &ai, NULL, &m) != VK_SUCCESS) { vkDestroyBuffer(V.dev, b, NULL); return false; }
    if (vkBindBufferMemory(V.dev, b, m, 0) != VK_SUCCESS) {
        vkDestroyBuffer(V.dev, b, NULL); vkFreeMemory(V.dev, m, NULL); return false;
    }

    // 外层已 prepare 两张图并设置屏障；资源全部就绪后才记录 copy，失败路径不留下半次搬运。
    VkBufferImageCopy r = {0, 0, 0, ss, {c->sr.xoffset, c->sr.yoffset, 0}, {w, h, 1}};
    VkBufferImageCopy t = {0, 0, 0, ds, {c->dr.xoffset, c->dr.yoffset, 0}, {w, h, 1}};
    vkCmdCopyImageToBuffer(cb, s->img, VK_IMAGE_LAYOUT_GENERAL, b, 1, &r);
    vk_img_barrier_all(cb);
    vkCmdCopyBufferToImage(cb, b, d->img, VK_IMAGE_LAYOUT_GENERAL, 1, &t);
    vk_img_barrier_all(cb);
    d->gpu_w = 1;
    img_col_dirty(d);
#if defined(DM_OHOS)
    vk_tex_mark_write(d);
#endif
    vk_defer_free_buffer(b, m);
    static unsigned reports;
    if (reports < 8) { reports++; VKLOG("D32_R32_COPY: format %d -> %d size %ux%u pool %#llx+%#llx -> %#llx+%#llx present %llu",
        s->fmt, d->fmt, w, h, (unsigned long long)s->pool, (unsigned long long)s->off,
        (unsigned long long)d->pool, (unsigned long long)d->off, (unsigned long long)g_tex_frame); }
    return true;
}
static void copy_t2t(const p_copy_t2t *c) {
    vk_end_pass();
    vkimg_t *s = vk_tex(c->src), *d = vk_tex(c->dst);
    if (!s || !d) return;
    vk_watch(s, "copy source"); vk_watch(d, "copy destination");
    VkCommandBuffer cb = vk_cmd(); vk_tex_prepare(cb, s); vk_tex_prepare(cb, d); vk_img_barrier_all(cb);
    VkImageSubresourceLayers ss = sub_of(s, &c->sv, c->has_sv, c->sr.zoffset), ds = sub_of(d, &c->dv, c->has_dv, c->dr.zoffset);
    if (copy_d32_r32(cb, s, d, ss, ds, c)) return;
    // Vulkan refuses (vkEndCommandBuffer fails for the whole submission) a region outside either image or a blit the format cannot do: regions are clipped
    // to both images' levels, a copy with nothing left is skipped
    int32_t sw = (int32_t)(s->w >> ss.mipLevel ? s->w >> ss.mipLevel : 1), sh = (int32_t)(s->h >> ss.mipLevel ? s->h >> ss.mipLevel : 1);
    int32_t dw = (int32_t)(d->w >> ds.mipLevel ? d->w >> ds.mipLevel : 1), dh = (int32_t)(d->h >> ds.mipLevel ? d->h >> ds.mipLevel : 1);
    p_copy_t2t k = *c; c = &k; d->gpu_w = 1; d->ds_clean_mask = 0; img_col_dirty(d);
#if defined(DM_OHOS)
    vk_tex_mark_write(d);
#endif
    if (k.sr.height <= 0) k.sr.height = 1; if (k.dr.height <= 0) k.dr.height = 1;
    if (ss.mipLevel >= s->levels || ds.mipLevel >= d->levels || k.sr.xoffset < 0 || k.sr.yoffset < 0 || k.dr.xoffset < 0 || k.dr.yoffset < 0 || k.sr.xoffset >= sw || k.sr.yoffset >= sh || k.dr.xoffset >= dw || k.dr.yoffset >= dh) {
        VKRED_ONCE(72, "texture copy outside its images (src %dx%d @%d,%d of %dx%d level %u, dst %dx%d @%d,%d of %dx%d level %u): skipped", c->sr.width, c->sr.height, c->sr.xoffset, c->sr.yoffset, sw, sh, ss.mipLevel,
                   c->dr.width, c->dr.height, c->dr.xoffset, c->dr.yoffset, dw, dh, ds.mipLevel); vk_img_barrier_all(cb); return; }
    int same = k.sr.width == k.dr.width && k.sr.height == k.dr.height;
    if (k.sr.xoffset + k.sr.width > sw) { VKRED_ONCE(73, "texture copy source region clipped to its image"); k.sr.width = sw - k.sr.xoffset; if (same) k.dr.width = k.sr.width; }
    if (k.sr.yoffset + k.sr.height > sh) { VKRED_ONCE(73, "texture copy source region clipped to its image"); k.sr.height = sh - k.sr.yoffset; if (same) k.dr.height = k.sr.height; }
    if (k.dr.xoffset + k.dr.width > dw) { VKRED_ONCE(74, "texture copy destination region clipped to its image"); k.dr.width = dw - k.dr.xoffset; if (same) k.sr.width = k.dr.width; }
    if (k.dr.yoffset + k.dr.height > dh) { VKRED_ONCE(74, "texture copy destination region clipped to its image"); k.dr.height = dh - k.dr.yoffset; if (same) k.sr.height = k.dr.height; }
    if (k.sr.width <= 0 || k.sr.height <= 0 || k.dr.width <= 0 || k.dr.height <= 0) { vk_img_barrier_all(cb); return; }
    if (!(c->flags & DM_COPY_RESOLVE) && !(k.sr.width == k.dr.width && k.sr.height == k.dr.height && s->fmt == d->fmt)) {   // a blit: both formats must allow it (and linear filtering)
        VkFormatProperties sp, dp; vkGetPhysicalDeviceFormatProperties(V.pd, s->fmt, &sp); vkGetPhysicalDeviceFormatProperties(V.pd, d->fmt, &dp);
        if (!(sp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) || !(dp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT) || (s->aspect != d->aspect)) {
            if (depth_scale(cb, s, d, ss, ds, &k)) return;
            VKRED_ONCE(75, "texture blit between formats %d → %d that cannot be blitted (%dx%d → %dx%d, present %llu): skipped", s->fmt, d->fmt, k.sr.width, k.sr.height, k.dr.width, k.dr.height, (unsigned long long)g_tex_frame); vk_img_barrier_all(cb); return; }
        if (!(sp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) || (s->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) k.flags &= ~1u;   // nearest where linear is not allowed
    }
    if (s == d && !memcmp(&ss, &ds, sizeof ss) && k.sr.xoffset == k.dr.xoffset && k.sr.yoffset == k.dr.yoffset && k.sr.width == k.dr.width && k.sr.height == k.dr.height && k.sr.zoffset == k.dr.zoffset) {
        vk_img_barrier_all(cb); return; }   // a copy of a region onto itself (two textures over the same storage): nothing to do, and Vulkan forbids overlapping copies
    if (c->flags & DM_COPY_RESOLVE) {
        VkImageResolve r = {ss, {c->sr.xoffset, c->sr.yoffset, 0}, ds, {c->dr.xoffset, c->dr.yoffset, 0}, {(uint32_t)c->sr.width, (uint32_t)c->sr.height, 1}};
        vkCmdResolveImage(cb, s->img, VK_IMAGE_LAYOUT_GENERAL, d->img, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
    } else if (c->sr.width == c->dr.width && c->sr.height == c->dr.height && s->fmt == d->fmt) {
        VkImageCopy r = {ss, {c->sr.xoffset, c->sr.yoffset, s->layers > 1 ? 0 : c->sr.zoffset}, ds, {c->dr.xoffset, c->dr.yoffset, d->layers > 1 ? 0 : c->dr.zoffset},
                         {(uint32_t)c->sr.width, (uint32_t)(c->sr.height ? c->sr.height : 1), s->layers > 1 ? 1 : (uint32_t)(c->sr.depth ? c->sr.depth : 1)}};
        vkCmdCopyImage(cb, s->img, VK_IMAGE_LAYOUT_GENERAL, d->img, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
    } else {
        VkImageBlit r = {ss, {{c->sr.xoffset, c->sr.yoffset, 0}, {c->sr.xoffset + c->sr.width, c->sr.yoffset + (c->sr.height ? c->sr.height : 1), 1}},
                         ds, {{c->dr.xoffset, c->dr.yoffset, 0}, {c->dr.xoffset + c->dr.width, c->dr.yoffset + (c->dr.height ? c->dr.height : 1), 1}}};
        vkCmdBlitImage(cb, s->img, VK_IMAGE_LAYOUT_GENERAL, d->img, VK_IMAGE_LAYOUT_GENERAL, 1, &r, (c->flags & 1) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
    }
    vk_img_barrier_all(cb);
}
static void clear_tex(const p_clear_tex *c) {
    if (getenv("DM_VK_LOG_CLEAR")) { const vkfmt_t *cf = c->tex ? vk_fmt(c->tex->d.format) : NULL;
        if (c->is_uint) VKLOG("clear texture: rgba %u %u %u %u (integer)", c->c.u[0], c->c.u[1], c->c.u[2], c->c.u[3]);
        else if (cf && (cf->depth || cf->stencil)) VKLOG("clear texture: depth %.6f stencil %u", c->c.f[0], c->c.u[1]);
        else VKLOG("clear texture: rgba %.4f %.4f %.4f %.4f", c->c.f[0], c->c.f[1], c->c.f[2], c->c.f[3]); }
    vk_end_pass();
    vkimg_t *im = vk_tex(c->tex); if (!im) return;
    VkCommandBuffer cb = vk_cmd(); vk_tex_prepare(cb, im); vk_img_barrier_all(cb); im->gpu_w = 1; im->ds_clean_mask = 0; img_col_dirty(im);
    VkImageSubresourceLayers l = sub_of(im, &c->view, c->has_view, c->r.zoffset);
    VkImageSubresourceRange rg = {l.aspectMask, l.mipLevel, 1, l.baseArrayLayer, im->layers > 1 ? (uint32_t)(c->r.depth ? c->r.depth : 1) : 1};
    if (c->r.xoffset || c->r.yoffset || (uint32_t)c->r.width < (im->w >> l.mipLevel) || (uint32_t)c->r.height < (im->h >> l.mipLevel)) VKRED_ONCE(71, "partial texture clear: the whole level is cleared");
    if (im->aspect & VK_IMAGE_ASPECT_COLOR_BIT) { VkClearColorValue v; memcpy(&v, c->c.u, 16); vkCmdClearColorImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &rg); }
    else { VkClearDepthStencilValue v = {c->c.f[0], c->c.u[1]}; rg.aspectMask = im->aspect; vkCmdClearDepthStencilImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &rg); }
    vk_img_barrier_all(cb);
}

int vk_cs_sb_masks(uint64_t serial, uint32_t *ro, uint32_t *wr) {
#if defined(DM_OHOS)
    extern vkshader_t *vk_shader_cached(uint64_t key, int stage);
    const prog_t *p = own_prog_find(serial);
    if (!p) return 0;
    uint8_t k[8];
    for (unsigned i = 0; i < 6; i++) {
        if (!prog_key(p, i, k)) break;
        vkshader_t *s = vk_shader_cached(key64(k), 5);
        if (!s) continue;
        uint32_t rmask = 0, wmask = 0;
        for (int bi = 0; bi < s->nbind; bi++) {
            const dmsv_bind *b = &s->b[bi];
            if (b->kind == RK_SBUF_UBO) return 0;   // indirect pointer: keep conservative
            if (b->kind != RK_SBUF || b->reg < 0 || b->reg >= 16) continue;
            uint32_t bit = 1u << b->reg;
            if (bi >= 64 || ((s->sb_rw_mask >> bi) & 1)) wmask |= bit;
            else rmask |= bit;
        }
        *ro = rmask; *wr = wmask;
        return 1;
    }
#else
    (void)serial; (void)ro; (void)wr;
#endif
    return 0;
}
// ---------------- the record walker ----------------
static int rt_colors_same(const p_set_rt *r) {
    int n = r->n > 8 ? 8 : r->n; if (n != S.rt_n) return 0;
    for (int i = 0; i < n; i++) {
        int has = r->color[i] != NULL && r->color[i]->magic == MAGIC('T', 'E', 'X', 0);
        if (has != S.rt_has_col[i] || (has && memcmp(r->color[i], &S.rt_col[i], sizeof S.rt_col[i]))) return 0;
        if (r->has_cview[i] != S.rt_has_cview[i] || (r->has_cview[i] && memcmp(&r->cview[i], &S.rt_cview[i], sizeof S.rt_cview[i]))) return 0;
    }
    return 1;
}
#if defined(DM_OHOS)
static int rt_colors_subset(const p_set_rt *r, uint8_t *hidden_out) {
    int n = r->n > 8 ? 8 : r->n;
    if (n > S.rt_n) return 0;
    uint8_t hidden = 0;
    for (int i = 0; i < S.rt_n; i++) {
        int has = i < n && r->color[i] != NULL && r->color[i]->magic == MAGIC('T', 'E', 'X', 0);
        if (has) {
            if (!S.rt_has_col[i] || memcmp(r->color[i], &S.rt_col[i], sizeof S.rt_col[i])) return 0;
            if (r->has_cview[i] != S.rt_has_cview[i] || (r->has_cview[i] && memcmp(&r->cview[i], &S.rt_cview[i], sizeof S.rt_cview[i]))) return 0;
        } else if (S.rt_has_col[i]) {
            hidden |= (uint8_t)(1u << i);
        }
    }
    if (hidden && S.rt_n > 2) return 0;   // keep wide G-buffer MRT passes (3+ targets) closing cleanly to avoid shrinking TBDR tile size
    *hidden_out = hidden;
    return 1;
}
static int rt_depth_same(const p_set_rt *r) {
    int hd = r->depth != NULL && r->depth->magic == MAGIC('T', 'E', 'X', 0);
    if (hd != S.rt_has_dep || (hd && memcmp(r->depth, &S.rt_dep, sizeof S.rt_dep))) return 0;
    if (r->has_dview != S.rt_has_dview || (r->has_dview && memcmp(&r->dview, &S.rt_dview, sizeof S.rt_dview))) return 0;
    return 1;
}
#endif
static int rt_same(const p_set_rt *r) {   // the targets the open pass draws into already
    if (!rt_colors_same(r)) return 0;
    int hd = r->depth != NULL && r->depth->magic == MAGIC('T', 'E', 'X', 0);
    if (hd != S.rt_has_dep || (hd && memcmp(r->depth, &S.rt_dep, sizeof S.rt_dep))) return 0;
    if (r->has_dview != S.rt_has_dview || (r->has_dview && memcmp(&r->dview, &S.rt_dview, sizeof S.rt_dview))) return 0;
    return 1;
}
static void set_rt(const p_set_rt *r, const uint8_t *next_p) {
    (void)next_p;
    if (S.pass_open && !g_x_nokeep && rt_same(r)) {
#if defined(DM_OHOS)
        if ((S.rt_depth_hidden || S.rt_col_hidden) && g_gd_n && S.pass_open == 1) gbuf_defer_flush(vk_cmd());
        S.rt_depth_hidden = 0;
        S.rt_col_hidden = 0;
#endif
        g_vkst.rt_kept++; return;
    }   // the same targets again (Unity sets them before many draws): the pass goes on
#if defined(DM_OHOS)
    // TBDR subset continuation ([C0..Cn, D] -> [C0..Ck, D] or [C0..Ck]): keep the render pass open with
    // unbound color slots' wmask=0 and/or depth tests+writes disabled; fb_check_self_sample() splits safely
    // if a later draw samples or SSBO-overlaps any hidden attachment.
    if (S.pass_open && !g_x_nokeep && g_rt_sub_depth) {
        uint8_t hidden = 0;
        int hd = r->depth != NULL && r->depth->magic == MAGIC('T', 'E', 'X', 0);
        if (rt_colors_subset(r, &hidden) && (rt_depth_same(r) || (S.rt_has_dep && !hd))) {
            uint8_t new_dh = (S.rt_has_dep && !hd) ? 1 : 0;
            if ((hidden != S.rt_col_hidden || new_dh != S.rt_depth_hidden) && g_gd_n && S.pass_open == 1) gbuf_defer_flush(vk_cmd());
            S.rt_col_hidden = hidden;
            S.rt_depth_hidden = new_dh;
            g_vkst.rt_kept++;
            return;
        }
    }
#endif
    vk_end_pass();
    S.dup_prefer = 0;
    S.rt_n = r->n > 8 ? 8 : r->n;
    for (int i = 0; i < S.rt_n; i++) {
        S.rt_has_col[i] = r->color[i] != NULL && r->color[i]->magic == MAGIC('T', 'E', 'X', 0); if (S.rt_has_col[i]) S.rt_col[i] = *r->color[i];
        S.rt_bad[i] = r->color[i] && !S.rt_has_col[i] ? r->color[i]->magic | 1u : 0;
        S.rt_has_cview[i] = r->has_cview[i]; if (r->has_cview[i]) S.rt_cview[i] = r->cview[i];
    }
    S.rt_has_dep = r->depth != NULL && r->depth->magic == MAGIC('T', 'E', 'X', 0); if (S.rt_has_dep) S.rt_dep = *r->depth;
    S.rt_has_dview = r->has_dview; if (r->has_dview) S.rt_dview = r->dview;
#if defined(DM_OHOS)
    // TBDR depth pre-attach lookahead ([C] -> [C, D]): if a color-only pass is followed shortly by the same
    // color targets plus a matching-size depth target, pre-attach D now with rt_depth_hidden=1 so both run
    // in one uninterrupted TBDR render pass.
    if (!S.rt_has_dep && S.rt_n > 0 && S.rt_has_col[0] && !g_x_nokeep && g_rt_sub_depth && next_p) {
        const uint8_t *q = next_p;
        for (int step = 0; step < 48; step++) {
            op_hdr qh; memcpy(&qh, q, sizeof qh);
            if (!qh.size || qh.op == OP_END || qh.op == OP_CALL || qh.op == OP_DISPATCH ||
                qh.op == OP_BARRIER || qh.op == OP_COPY_B2T || qh.op == OP_COPY_T2B ||
                qh.op == OP_COPY_T2T || qh.op == OP_CLEAR_TEX || qh.op == OP_FENCE_SYNC ||
                qh.op == OP_SIGNAL_EVENT || qh.op == OP_TF_STATE) break;
            if (qh.op == OP_SET_RT) {
                const p_set_rt *r2 = (const p_set_rt *)(q + 8);
                if (r2->depth && r2->depth->magic == MAGIC('T', 'E', 'X', 0) && rt_colors_same(r2) &&
                    r2->depth->d.width == S.rt_col[0].d.width && r2->depth->d.height == S.rt_col[0].d.height &&
                    r2->depth->d.samples == S.rt_col[0].d.samples) {
                    S.rt_has_dep = 1; S.rt_dep = *r2->depth;
                    S.rt_has_dview = r2->has_dview; if (r2->has_dview) S.rt_dview = r2->dview;
                    S.rt_depth_hidden = 1;
                }
                break;
            }
            q += qh.size;
        }
    }
#endif
}
static void bind_handles_rec(uint32_t op, const void *a) {
    p_bind_handles tmp; const p_bind_handles *b = bind_rec(op, a, &tmp);
    if (b->defer && b->src && b->n > 0 && b->n <= 32) memcpy((void *)b->h, (const void *)(uintptr_t)b->src, 8 * (size_t)b->n);
    int st = b->stage; if (st < 0 || st > 5) return;
    for (int i = 0; i < b->n; i++) {
        int slot = b->first + i;
        uint64_t *d = NULL;
        if (op == OP_BIND_TEX || op == OP_BIND_TEX1) { if (slot >= 0 && slot < 256) d = &S.tex[st][slot]; }
        else if (op == OP_BIND_SAMP) { if (slot >= 0 && slot < 128) d = &S.samp[st][slot]; }
        else if (op == OP_BIND_IMG) { if (slot >= 0 && slot < 32) d = &S.img[st][slot]; }
        if (d && *d != b->h[i]) { *d = b->h[i]; g_bind_gen[st]++; }   // only a change counts: games bind the same handles again before many draws (stage_set's memo)
    }
}
#if defined(DM_OHOS)
static int cs_overlaps_rt(vkshader_t *cs) {
    if (!cs) return 1;
    for (int i = 0; i < cs->nbind; i++) {
        const dmsv_bind *b = &cs->b[i];
        if (b->kind == RK_TEX_POOL || b->kind == RK_IMG_POOL) return 1;
        if (b->kind == RK_SBUF) {
            if (b->reg >= 0 && b->reg < 16 && S.ssbo[5][b->reg].addr && S.ssbo[5][b->reg].size) {
                uint64_t slo = S.ssbo[5][b->reg].addr, shi = slo + S.ssbo[5][b->reg].size;
                for (int c = 0; c < S.rt_n; c++) {
                    if (!S.rt_has_col[c] || !S.rt_col[c].mem || !S.rt_col[c].L.size) continue;
                    uint64_t alo = (uint64_t)(uintptr_t)S.rt_col[c].mem, ahi = alo + S.rt_col[c].L.size;
                    if (slo < ahi && alo < shi) return 1;
                }
                if (S.rt_has_dep && S.rt_dep.mem && S.rt_dep.L.size) {
                    uint64_t alo = (uint64_t)(uintptr_t)S.rt_dep.mem, ahi = alo + S.rt_dep.L.size;
                    if (slo < ahi && alo < shi) return 1;
                }
            }
            continue;
        }
        if (b->kind == RK_IMG || b->kind == RK_TEX || b->kind == RK_TEX_UBO || b->kind == RK_TEX_C2A) {
            int cnt = b->count ? b->count : 1;
            if (cnt > 8) return 1;
            for (int k = 0; k < cnt; k++) {
                uint64_t h = b->kind == RK_IMG ? (b->reg >= 0 && b->reg < 32 ? bound_handle(S.img[5][b->reg]) : 0) :
                             b->kind == RK_TEX ? (b->reg >= 0 && b->reg < 256 ? bound_handle(S.tex[5][b->reg]) : 0) :
                             b->kind == RK_TEX_UBO ? bound_handle(ubo_word(5, b->reg, b->off + 8 * k)) : (b->off >= 0 ? c2_handle(5, b->off + 8 * k) : 0);
                int tid = (int)(h & 0xfffff);
                if (!tid) continue;
                const view_t *v = NULL; const tex_t *t = NULL;
                if (!vk_tex_by_id(tid, &v, &t) || !t) continue;
                for (int c = 0; c < S.rt_n; c++) {
                    if (S.rt_has_col[c] && S.rt_col[c].pool == t->pool && S.rt_col[c].off == t->off) return 1;
                }
                if (S.rt_has_dep && S.rt_dep.pool == t->pool && S.rt_dep.off == t->off) return 1;
            }
        }
    }
    return 0;
}
static int gfx_sh_has_rw(vkshader_t *sh) {
    if (!sh) return 0;
    for (int i = 0; i < sh->nbind; i++) {
        uint8_t k = sh->b[i].kind;
        if (k == RK_SBUF || k == RK_IMG || k == RK_IMG_POOL) return 1;
    }
    return 0;
}
// Hoist RT-disjoint compute dispatches ahead of an upcoming render pass (upstream 4e4d06cd1 idea) so
// tiny mid-pass compute emitters do not split a TBDR render pass and force tile store+load round trips.
static void cs_hoist_scan(const uint8_t *next_p) {
    if (!g_cs_hoist || S.pass_open || !next_p || g_nhoisted_disp >= 16) return;
    if (!S.rt_n && !S.rt_has_dep) return;
    // Quick check: is there even an OP_DISPATCH within the next 48 ops before pass-ending ops?
    const uint8_t *q = next_p;
    int has_disp = 0;
    for (int step = 0; step < 48; step++) {
        op_hdr qh; memcpy(&qh, q, sizeof qh);
        if (!qh.size || qh.op == OP_END || qh.op == OP_CALL || qh.op == OP_COPY_B2T ||
            qh.op == OP_COPY_T2B || qh.op == OP_COPY_T2T || qh.op == OP_CLEAR_TEX ||
            qh.op == OP_COPY_B2B || qh.op == OP_CLEAR_BUF || qh.op == OP_UPDATE_UB ||
            qh.op == OP_FENCE_SYNC || qh.op == OP_SIGNAL_EVENT || qh.op == OP_TF_STATE ||
            qh.op == OP_RENDER_COND) break;
        if (qh.op == OP_SET_RT) {
            const p_set_rt *r2 = (const p_set_rt *)(q + 8);
            uint8_t hid = 0;
            if (!rt_same(r2) && !rt_colors_subset(r2, &hid)) break;
        }
        if (qh.op == OP_BARRIER) {
            int32_t fl = *(const int32_t *)(q + 8);
            if (fl & ~(0x20 | 0x4 | 0x2 | 0x1)) break;
        }
        if (qh.op == OP_DISPATCH) { has_disp = 1; break; }
        q += qh.size;
    }
    if (!has_disp) return;
    // Save compute stage state so we can replay compute bindings cleanly and restore before the pass runs.
    vkshader_t *sv_sh5 = S.sh[5];
    const prog_t *sv_prog = S.prog;
    p_bind_buf sv_ubo5[16], sv_ssbo5[16];
    memcpy(sv_ubo5, S.ubo[5], sizeof sv_ubo5);
    memcpy(sv_ssbo5, S.ssbo[5], sizeof sv_ssbo5);
    uint64_t sv_tex5[256], sv_samp5[128], sv_img5[32];
    memcpy(sv_tex5, S.tex[5], sizeof sv_tex5);
    memcpy(sv_samp5, S.samp[5], sizeof sv_samp5);
    memcpy(sv_img5, S.img[5], sizeof sv_img5);
    uint8_t sv_push1[0x800];
    memcpy(sv_push1, S.push[1], sizeof sv_push1);
    vkshader_t *cur_gfx[3] = {S.sh[0], S.sh[1], S.sh[2]};
    int hoisted_any = 0;
    const uint8_t *prev_sh_bar = NULL;
    q = next_p;
    for (int step = 0; step < 48 && g_nhoisted_disp < 16; step++) {
        op_hdr qh; memcpy(&qh, q, sizeof qh);
        if (!qh.size || qh.op == OP_END || qh.op == OP_CALL || qh.op == OP_COPY_B2T ||
            qh.op == OP_COPY_T2B || qh.op == OP_COPY_T2T || qh.op == OP_CLEAR_TEX ||
            qh.op == OP_COPY_B2B || qh.op == OP_CLEAR_BUF || qh.op == OP_UPDATE_UB ||
            qh.op == OP_FENCE_SYNC || qh.op == OP_SIGNAL_EVENT || qh.op == OP_TF_STATE ||
            qh.op == OP_RENDER_COND) break;
        const uint8_t *qa = q + 8;
        if (qh.op == OP_SET_RT) {
            const p_set_rt *r2 = (const p_set_rt *)qa;
            uint8_t hid = 0;
            if (!rt_same(r2) && !rt_colors_subset(r2, &hid)) break;
        } else if (qh.op == OP_BARRIER) {
            int32_t fl = *(const int32_t *)qa;
            if (fl & ~(0x20 | 0x4 | 0x2 | 0x1)) break;
            if (fl == 0x20) prev_sh_bar = q;
        } else if (qh.op == OP_BIND_PROGRAM) {
            const p_bind_program *bp = (const p_bind_program *)qa;
            uint32_t mask = bp->stages ? (uint32_t)bp->stages & 0x3f : 0x3f;
            if (mask & 0x20) {
                vkshader_t *sv0 = S.sh[0], *sv1 = S.sh[1], *sv2 = S.sh[2], *sv3 = S.sh[3], *sv4 = S.sh[4];
                p_bind_program cs_bp = *bp; cs_bp.stages = 0x20;
                bind_program(&cs_bp);
                S.sh[0] = sv0; S.sh[1] = sv1; S.sh[2] = sv2; S.sh[3] = sv3; S.sh[4] = sv4;
            }
            if (mask & 0x7) {
                for (int st = 0; st < 3; st++) if (mask & (1u << st)) cur_gfx[st] = NULL;
                if (bp->prog) {
                    int vk_shader_stage(uint64_t key);
                    for (int i = 0; i < 6; i++) {
                        uint8_t key[8]; if (!prog_key(bp->prog, i, key)) continue;
                        uint64_t k64 = key64(key); int st = vk_shader_stage(k64);
                        if (st >= 0 && st < 3 && (mask & (1u << st))) cur_gfx[st] = vk_shader(k64, st);
                    }
                }
            }
        } else if (qh.op == OP_BIND_UBO || qh.op == OP_BIND_UBO_SMALL) {
            p_bind_buf tmp; const p_bind_buf *b = bind_buf_rec(qh.op, qa, &tmp);
            if (b->stage == 5 && b->index >= 0 && b->index < 16) { S.ubo[5][b->index] = *b; g_ubo_gen[5]++; }
        } else if (qh.op == OP_BIND_SSBO) {
            const p_bind_buf *b = (const p_bind_buf *)qa;
            if (b->stage == 5 && b->index >= 0 && b->index < 16) { S.ssbo[5][b->index] = *b; g_bind_gen[5]++; }
        } else if (qh.op == OP_BIND_TEX || qh.op == OP_BIND_SAMP || qh.op == OP_BIND_IMG || qh.op == OP_BIND_TEX1) {
            p_bind_handles tmp; const p_bind_handles *bh = bind_rec(qh.op, qa, &tmp);
            if (bh->stage == 5) bind_handles_rec(qh.op, qa);
        } else if (qh.op == OP_PUSH_CONST) {
            const p_push_const *pc = (const p_push_const *)qa;
            if (pc->compute && (size_t)pc->offset + pc->size <= sizeof S.push[1]) {
                memcpy(S.push[1] + pc->offset, pc->data, pc->size); g_bind_gen[5]++;
            }
        } else if (qh.op == OP_DRAW || qh.op == OP_DRAW_IDX) {
            if (gfx_sh_has_rw(cur_gfx[0]) || gfx_sh_has_rw(cur_gfx[1]) || gfx_sh_has_rw(cur_gfx[2])) break;
            prev_sh_bar = NULL;
        } else if (qh.op == OP_DISPATCH) {
            const p_dispatch *d = (const p_dispatch *)qa;
            if (d->ind || !S.sh[5] || cs_skip_hmma(S.sh[5]) || cs_overlaps_rt(S.sh[5])) break;
            dispatch(d);
            g_hoisted_disp[g_nhoisted_disp++] = q;
            if (prev_sh_bar && g_nhoisted_bar < 16) { g_hoisted_bar[g_nhoisted_bar++] = prev_sh_bar; prev_sh_bar = NULL; }
            hoisted_any = 1;
        }
        q += qh.size;
    }
    S.sh[5] = sv_sh5; S.prog = sv_prog;
    memcpy(S.ubo[5], sv_ubo5, sizeof sv_ubo5);
    memcpy(S.ssbo[5], sv_ssbo5, sizeof sv_ssbo5);
    memcpy(S.tex[5], sv_tex5, sizeof sv_tex5);
    memcpy(S.samp[5], sv_samp5, sizeof sv_samp5);
    memcpy(S.img[5], sv_img5, sizeof sv_img5);
    memcpy(S.push[1], sv_push1, sizeof sv_push1);
    if (hoisted_any) { g_bind_gen[5]++; g_ubo_gen[5]++; }
}
static int hoisted_take(const uint8_t **arr, int *n, const uint8_t *p) {
    for (int i = 0; i < *n; i++) {
        if (arr[i] == p) { arr[i] = arr[--(*n)]; return 1; }
    }
    return 0;
}
#endif
uint32_t g_sub_ops[64];   // record ops replayed in the open submission, by op (logged when the driver refuses it)
static void exec_ops(const uint8_t *p);
// DM_VK_PROF=1 (start-up): a 1 ms CPU-time timer on the replay thread samples where it is; every 20 s the most frequent places are logged: offsets in this library,
// time in other libraries charged to the first caller of ours ("via:"), or with =2 the place itself (libc, the driver). Resolve offsets with llvm-symbolizer
// on the debug build's libdmhost.so. Simpleperf is refused on retail devices; this found the command pool resets and render pass begins that took half the replay
#include <signal.h>
#include <sys/syscall.h>
static _Atomic uint64_t g_prof_pc[16384], g_prof_leaf[16384], g_prof_lr[16384], g_prof_st[16384][6]; static _Atomic uint32_t g_prof_n; static uintptr_t g_prof_lo, g_prof_hi;   // this library's text, for the first frame of ours
static void prof_sig(int sig, siginfo_t *si, void *ucv) { (void)sig; (void)si; ucontext_t *u = ucv; uint64_t pc = u->uc_mcontext.pc;
    if (pc < g_prof_lo || pc >= g_prof_hi) {   // outside this library: charge it to our first caller on the frame chain (marked with bit 63)
        uint64_t lr = u->uc_mcontext.regs[30] & 0x7fffffffffull, fp = u->uc_mcontext.regs[29], sp = u->uc_mcontext.sp, c = 0;
        if (lr >= g_prof_lo && lr < g_prof_hi) c = lr;
        for (int k = 0; k < 12 && !c && fp && !(fp & 7) && fp >= sp && fp - sp < 0x400000; k++) { uint64_t r = ((const uint64_t *)(uintptr_t)fp)[1] & 0x7fffffffffull; if (r >= g_prof_lo && r < g_prof_hi) c = r; fp = ((const uint64_t *)(uintptr_t)fp)[0]; }
        if (c) pc = c | (1ull << 63); }
    uint32_t i = atomic_fetch_add(&g_prof_n, 1); if (i < 16384) { atomic_store(&g_prof_pc[i], pc); atomic_store(&g_prof_leaf[i], u->uc_mcontext.pc); atomic_store(&g_prof_lr[i], u->uc_mcontext.regs[30]);
        uint64_t fp = u->uc_mcontext.regs[29], sp = u->uc_mcontext.sp;   // the frame chain's return addresses (DM_VK_PROF_OUT)
        for (int k = 0; k < 6; k++) { uint64_t r = 0; if (fp && !(fp & 7) && fp >= sp && fp - sp < 0x400000) { r = ((const uint64_t *)(uintptr_t)fp)[1] & 0x7fffffffffull; fp = ((const uint64_t *)(uintptr_t)fp)[0]; } else fp = 0; atomic_store(&g_prof_st[i][k], r); } } }
#if defined(DM_OHOS)
#include <sys/tgkill.h>
// OHOS has no SIGEV_THREAD_ID: a SIGEV_SIGNAL timer signals the whole process and the handler runs on whichever thread takes it (sampling tid 0x100b that
// way recorded the replay thread's calls). A sampler thread sends SIGPROF to the one tid, so the handler runs on that thread's own context
static void *prof_tgkill(void *a) { int tid = (int)(intptr_t)a; for (;;) { usleep(1000); tgkill((int)getpid(), tid, SIGPROF); } return NULL; }
#endif
static void prof_tick(void) {
    // armed by the first DM_VK_PROF=1 it sees, read every 64 frames: a ctl.txt env line can start it after loading (Xenoblade Chronicles 3 crashed loading a save with it on from start-up)
    static int on; static unsigned chk; static uint64_t last; if (!on && !(chk++ & 63)) { const char *e = getenv("DM_VK_PROF"); on = e && atoi(e);
        if (on) { Dl_info d0; if (dladdr((void *)prof_tick, &d0)) { g_prof_lo = (uintptr_t)d0.dli_fbase; g_prof_hi = g_prof_lo + 0x4000000; }
            struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_sigaction = prof_sig; sa.sa_flags = SA_SIGINFO | SA_RESTART; sigaction(SIGPROF, &sa, NULL);
            // DM_VK_PROF_TID=<tid>: sample that thread of the process instead (its CPU-time clock; e.g. the game's main thread), and DM_VK_PROF_OUT=<file>: append the raw samples (leaf pc, lr) there
            const char *tt = getenv("DM_VK_PROF_TID"); pid_t tid = tt && atoi(tt) > 0 ? (pid_t)atoi(tt) : (pid_t)syscall(SYS_gettid);
#if defined(DM_OHOS)
            pthread_t pth; if (!pthread_create(&pth, NULL, prof_tgkill, (void *)(intptr_t)tid)) { pthread_detach(pth); VKLOG("[prof] sampling thread %d every 1 ms (tgkill)", (int)tid); }
            else VKLOG("[RED] [prof] sampler thread for %d failed", (int)tid);
#else
            clockid_t clk = tt && atoi(tt) > 0 ? (clockid_t)((~(unsigned)tid << 3) | 6) : CLOCK_THREAD_CPUTIME_ID;   // Linux MAKE_THREAD_CPUCLOCK(tid, CPUCLOCK_SCHED)
            struct sigevent ev; memset(&ev, 0, sizeof ev);
            ev.sigev_notify = SIGEV_THREAD_ID; ev.sigev_signo = SIGPROF; ev._sigev_un._tid = tid;
            timer_t tm; if (!timer_create(clk, &ev, &tm)) { struct itimerspec it = {{0, 1000000}, {0, 1000000}}; timer_settime(tm, 0, &it, NULL); VKLOG("[prof] sampling thread %d every 1 ms of its CPU time", (int)tid); } else VKLOG("[RED] [prof] timer_create for thread %d failed", (int)tid);
#endif
            } }
    if (!on) return; uint64_t now = tnow(); if (!last) last = now; if (now - last < 20000000000ull) return; last = now;
    uint32_t n = atomic_exchange(&g_prof_n, 0); if (n > 16384) n = 16384;
    { const char *po = getenv("DM_VK_PROF_OUT"); FILE *pf = po ? fopen(po, "ab") : NULL;
      if (pf) { for (uint32_t i = 0; i < n; i++) { uint64_t v[8] = {atomic_load(&g_prof_leaf[i]), atomic_load(&g_prof_lr[i])}; for (int k = 0; k < 6; k++) v[2 + k] = atomic_load(&g_prof_st[i][k]); fwrite(v, sizeof v, 1, pf); } fclose(pf); } }
    Dl_info di; uintptr_t base = dladdr((void *)prof_tick, &di) ? (uintptr_t)di.dli_fbase : 0;
    static uint64_t pcs[16384]; static uint32_t cnt[16384]; int np = 0;
    static int leaves = -1; if (leaves < 0) { const char *e = getenv("DM_VK_PROF"); leaves = e && atoi(e) == 2; }   // DM_VK_PROF=2: where the time is, not who called
    for (uint32_t i = 0; i < n; i++) { uint64_t pc = atomic_load(leaves ? &g_prof_leaf[i] : &g_prof_pc[i]); int k = 0; for (; k < np; k++) if (pcs[k] == pc) break; if (k == np) { pcs[np] = pc; cnt[np++] = 0; } cnt[k]++; }
    char line[4000]; int o = snprintf(line, sizeof line, "[prof] %u samples, top pcs (library offset:count):", n);
    for (int t = 0; t < 40 && o < (int)sizeof line - 40; t++) { int b = -1; for (int k = 0; k < np; k++) if (cnt[k] && (b < 0 || cnt[k] > cnt[b])) b = k; if (b < 0) break;
        uint64_t pc = pcs[b]; Dl_info d2;
        if (pc >> 63) o += snprintf(line + o, sizeof line - o, " via:%llx:%u", (unsigned long long)((pc & ~(1ull << 63)) - base), cnt[b]);
        else if (pc - base < 0x10000000) o += snprintf(line + o, sizeof line - o, " %llx:%u", (unsigned long long)(pc - base), cnt[b]);
        else if (dladdr((void *)(uintptr_t)pc, &d2) && d2.dli_fname) o += snprintf(line + o, sizeof line - o, " %s(%s)+%llx:%u", strrchr(d2.dli_fname, '/') ? strrchr(d2.dli_fname, '/') + 1 : d2.dli_fname, d2.dli_sname ? d2.dli_sname : "?", (unsigned long long)(pc - (uintptr_t)(d2.dli_saddr ? d2.dli_saddr : d2.dli_fbase)), cnt[b]);
        else o += snprintf(line + o, sizeof line - o, " ?%llx:%u", (unsigned long long)pc, cnt[b]);
        cnt[b] = 0; }
    VKLOG("%s", line);
}
void mtl_exec(const uint8_t *p) {   // timed at the top level only (OP_CALL nests)
    static int depth; uint64_t t0 = depth ? 0 : tnow(); depth++; if (depth == 1) prof_tick();
    exec_ops(p);
    if (!--depth) g_vkst.ns_exec += tnow() - t0;
}
static void exec_ops(const uint8_t *p) {
    for (;;) {
        op_hdr h; memcpy(&h, p, sizeof h);
        if (h.op < 64) g_sub_ops[h.op]++;
        static uint64_t skip = ~0ull; if (skip == ~0ull) { skip = 0; const char *e = getenv("DM_VK_SKIP_OPS"); for (const char *q = e; q && *q;) { char *n; long v = strtol(q, &n, 10); if (n == q) break; if (v > 0 && v < 64) skip |= 1ull << v; q = *n ? n + 1 : n; } }   // debugging: record ops not replayed
        if (h.op < 64 && h.op > 3 && (skip >> h.op & 1)) { p += h.size; continue; }
        const uint8_t *a = p + 8;
        switch (h.op) {
        case OP_END: return;
        case OP_BEGIN: break;
        case OP_JUMP: { const uint8_t *t; memcpy(&t, a, 8); p = t; continue; }
        case OP_CALL: { uint64_t t; memcpy(&t, a, 8); exec_ops((const uint8_t *)(uintptr_t)t); break; }
        case OP_SIGNAL_EVENT: { volatile uint32_t *val; uint32_t m, v; memcpy(&val, a, 8); memcpy(&m, a + 8, 4); memcpy(&v, a + 12, 4); mtl_sub_event(val, m, v); break; }
        case OP_REPORT_COUNTER: { uint64_t t, ad; memcpy(&t, a, 8); memcpy(&ad, a + 8, 8); if (DM_GAME_RENDER_COND) rc_note(ad, t == 0 || t == 0x10 ? 1 : 2); mtl_sub_counter(ad, (uint32_t)t); break; }
        case OP_RESET_COUNTER: break;
        case OP_FENCE_SYNC: { sync_t *s; memcpy(&s, a, 8); s->fence = mtl_last_fence() + 1; s->fenced = 1; break; }
        case OP_COPY_B2B: { uint64_t s_, d, n; memcpy(&s_, a, 8); memcpy(&d, a + 8, 8); memcpy(&n, a + 16, 8); mtl_sub_copy(s_, d, n); break; }
        case OP_CLEAR_BUF: { const p_clear_buf *c = (const p_clear_buf *)a; mtl_sub_fill(c->addr, c->size, c->value); break; }
        case OP_UPDATE_UB: { uint64_t d, n; memcpy(&d, a, 8); memcpy(&n, a + 8, 8); vk_sub_update(d, a + 16, n); break; }
        case OP_SET_RT:
            set_rt((const p_set_rt *)a, p + h.size);
#if defined(DM_OHOS)
            if (!S.pass_open) cs_hoist_scan(p + h.size);
#endif
            break;
        case OP_CLEAR_COLOR: if (!g_rc_skip) clear_color((const p_clear_color *)a); break;
        case OP_CLEAR_DS: if (!g_rc_skip) clear_ds((const p_clear_ds *)a); break;
        case OP_VIEWPORTS: { const p_viewports *v = (const p_viewports *)a; for (int i = 0; i < v->n && v->first + i < 16; i++) memcpy(S.vp[v->first + i], v->v[i], 16); break; }
        case OP_SCISSOR: S.sc = *(const p_scissor *)a; S.sc_set = 1; break;
        case OP_DEPTH_RANGE: { const p_depth_range *d = (const p_depth_range *)a; S.dnear = d->n; S.dfar = d->f; break; }
        case OP_BIND_PROGRAM: bind_program((const p_bind_program *)a); break;
        case OP_BIND_STATE: { const p_bind_state *s = (const p_bind_state *)a;
            switch (s->kind) {
            case 0: { blend_st b; memcpy(&b, s->bytes, sizeof b); if (b.target < 8) S.blend[b.target] = b; break; }
            case 1: memcpy(&S.color, s->bytes, sizeof S.color); break;
            case 2: memcpy(&S.chmask, s->bytes, sizeof S.chmask); break;
            case 3: memcpy(&S.ms, s->bytes, sizeof S.ms); break;
            case 4: memcpy(&S.poly, s->bytes, sizeof S.poly); break;
            case 5: memcpy(&S.ds, s->bytes, sizeof S.ds); break;
            }
            break; }
        case OP_BIND_VATTR: { const p_bind_vattr *v = (const p_bind_vattr *)a; memset(S.vattr, 0, sizeof S.vattr); for (int i = 0; i < v->n && i < 16; i++) S.vattr[v->first + i] = v->st[i]; break; }
        case OP_BIND_VSTREAM: { const p_bind_vstream *v = (const p_bind_vstream *)a; for (int i = 0; i < v->n && v->first + i < 16; i++) S.vstream[v->first + i] = v->st[i]; break; }
        // OHOS queue (nvn_queue.inc) emits the short record forms OP_BIND_VBUF1 / OP_BIND_UBO_SMALL: vbuf_rec / bind_buf_rec normalize their variant layouts
        case OP_BIND_VBUF: case OP_BIND_VBUF1: { p_bind_vbuf tmp; const p_bind_vbuf *v = vbuf_rec(h.op, a, &tmp); for (int i = 0; i < v->n && v->first + i < 16; i++) S.vbuf[v->first + i] = v->r[i]; break; }
        case OP_BIND_UBO: case OP_BIND_UBO_SMALL: { p_bind_buf tmp; const p_bind_buf *b = bind_buf_rec(h.op, a, &tmp); if (b->stage >= 0 && b->stage < 6 && b->index >= 0 && b->index < 16 && memcmp(&S.ubo[b->stage][b->index], b, sizeof *b)) { S.ubo[b->stage][b->index] = *b; g_ubo_gen[b->stage]++; } break; }
        case OP_BIND_SSBO: { const p_bind_buf *b = (const p_bind_buf *)a; if (b->stage >= 0 && b->stage < 6 && b->index >= 0 && b->index < 16 && memcmp(&S.ssbo[b->stage][b->index], b, sizeof *b)) { S.ssbo[b->stage][b->index] = *b; g_bind_gen[b->stage]++; } break; }
        case OP_BIND_TEX: case OP_BIND_SAMP: case OP_BIND_IMG: case OP_BIND_TEX1: bind_handles_rec(h.op, a); break;
        case OP_STENCIL: { const p_stencil *s = (const p_stencil *)a;
            for (int f = 0; f < 2; f++) if (s->face & (1 << f)) { if (s->which == 0) S.smask[f] = s->value_mask; else if (s->which == 1) S.swmask[f] = s->mask; else S.sref[f] = s->ref; }
            break; }
        case OP_POLY_OFFSET: S.pofs = *(const p_poly_offset *)a; break;
        case OP_BLEND_COLOR: memcpy(S.blendc, ((const p_blend_color *)a)->rgba, 16); break;
        case OP_DEPTH_CLAMP: S.depth_clamp = ((const p_depth_clamp *)a)->on; break;
        case OP_RAST_DISCARD: S.rast_discard = ((const p_rast_discard *)a)->on; break;
        case OP_PRIM_RESTART: S.prim_restart = ((const p_prim_restart *)a)->on; break;
        case OP_DRAW: { if (g_rc_skip) break; p_draw t; draw(draw_rec(a, h.size, &t)); break; }
        case OP_DRAW_IDX: { if (g_rc_skip) break; p_draw_idx t; draw_idx(draw_idx_rec(a, h.size, &t)); break; }
        case OP_DISPATCH:
#if defined(DM_OHOS)
            if (g_nhoisted_disp && hoisted_take(g_hoisted_disp, &g_nhoisted_disp, p)) break;
#endif
            vk_bar_clean = 0; dispatch((const p_dispatch *)a); break;
        case OP_BARRIER:   // the pass ends at every barrier: kept across XC3's fragment- and primitive-order barriers (0x1 0x2 0x4) its characters drew torn in some frames
#if defined(DM_OHOS)
            if (g_nhoisted_bar && hoisted_take(g_hoisted_bar, &g_nhoisted_bar, p)) break;
#endif
            if (g_x_listpasses && !g_trace_brief) VKLOG("    barrier %#x", *(const int32_t *)a);
            vk_end_pass(); vk_img_barrier_all(vk_cmd()); vk_bar_clean = 1; break;
        case OP_SET_TEX_POOL: case OP_SET_SAMP_POOL: {
            extern int nvn_dpool_base(const void *pool, int tex);
            int tex = h.op == OP_SET_TEX_POOL, b = nvn_dpool_base(((const p_set_pool *)a)->pool, tex);
            if (b != (tex ? S.tex_base : S.samp_base)) {
                if (tex) S.tex_base = b; else S.samp_base = b;
                for (int st = 0; st < 6; st++) g_bind_gen[st]++;
            }
            break;
        }
        case OP_COPY_STRIDE: { const p_copy_stride *c = (const p_copy_stride *)a; if (c->image) S.image_stride = c->stride; else S.row_stride = c->stride; break; }
        case OP_COPY_B2T: vk_bar_clean = 0; copy_b2t((const p_copy_b2t *)a, 1); break;
        case OP_COPY_T2B: vk_bar_clean = 0; copy_b2t((const p_copy_b2t *)a, 0); break;
        case OP_COPY_T2T: vk_bar_clean = 0; copy_t2t((const p_copy_t2t *)a); break;
        case OP_CLEAR_TEX: vk_bar_clean = 0; clear_tex((const p_clear_tex *)a); break;
        case OP_RENDER_COND: render_cond((const p_render_cond *)a); break;   // recorded only with the profile key render_cond (hle_nvn.c)
        case OP_TF_BIND: { const p_tf_bind *b = (const p_tf_bind *)a; if (b->index >= 0 && b->index < 4) g_tf[b->index] = *b; break; }
        case OP_TF_STATE: if (!V.has_xfb) VKRED_ONCE(80, "transform feedback: the device has none, its draws write nothing"); tf_state((const p_tf_state *)a); break;
        case OP_VP_SWIZZLE: { const p_vp_swizzle *b = (const p_vp_swizzle *)a; memcpy(S.vp_sw[b->first], b->sw, 4 * (size_t)b->n); break; }
        // OHOS: OP_PATCH_SIZE (nvnCommandBufferSetPatchSize) has no Vulkan counterpart here - tessellation is not
        // a replay stage on this backend (the Metal side skips tessellated draws too, nvn_mtl.m's draw gate);
        // BOTW sets it once at boot. Recorded and ignored, so the op does not fall into the unknown-op default.
        case OP_PATCH_SIZE: break;
        // OP_DEPTH_BOUNDS (nvnCommandBufferSetDepthBounds): evaluated through nvn_dbnd.h dbnd_resolve();
        // DBND_EMPTY skips draws even without hardware depthBounds, and DBND_TEST uses dynamic depth bounds when V.has_depth_bounds.
        case OP_DEPTH_BOUNDS: {
            S.dbnd = *(const p_depth_bounds *)a;
            static int dbl;
            if (dbl++ < 8) VKLOG("OP_DEPTH_BOUNDS: on=%d lo=%g hi=%g hw=%d", S.dbnd.on, S.dbnd.lo, S.dbnd.hi, dbnd_hw_on());
            break;
        }
        // OP_LINE_WIDTH (nvnLineWidth): forwarded to vkCmdSetLineWidth when V.has_wide_lines, otherwise clamped to 1.0f.
        case OP_LINE_WIDTH: {
            S.line_width = ((const p_line_width *)a)->w;
            static int lwl;
            if (lwl++ < 8) VKLOG("OP_LINE_WIDTH: w=%g range=[%g,%g] hw=%d", S.line_width, V.props.limits.lineWidthRange[0], V.props.limits.lineWidthRange[1], wline_hw_on());
            break;
        }
        case OP_PUSH_CONST: {
            const p_push_const *b = (const p_push_const *)a;
            int g = b->compute ? 1 : 0;
            if ((size_t)b->offset + b->size <= sizeof S.push[0]) memcpy(S.push[g] + b->offset, b->data, b->size);
            for (int st = 0; st < 6; st++) if ((st == 5) == g) g_bind_gen[st]++;
            break;
        }
        default: {
            static uint64_t unk_lo, unk_hi;
            int fresh = h.op < 64 ? !((unk_lo >> h.op) & 1) : (h.op < 128 ? !((unk_hi >> (h.op - 64)) & 1) : 1);
            if (fresh) {
                if (h.op < 64) unk_lo |= 1ull << h.op; else if (h.op < 128) unk_hi |= 1ull << (h.op - 64);
                VKLOG("[RED] unknown record op %u", h.op);
            }
            break;
        }
        }
        p += h.size;
    }
}
