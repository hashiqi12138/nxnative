// Android port: what both graphics backends (gfx_null.c, gfx_vk_*.c) report for the host's statistics and diagnostic hooks of the Metal backend
// (nvn_mtl.m) that have no counterpart yet: zeros.
#include "dm.h"
#include "nvn_obj.h"
#include "nvn_mtl.h"
#include <string.h>

// ---------------- statistics and diagnostics: nothing to report ----------------
void mtl_vbuf_stats(uint64_t *a, uint64_t *b, uint64_t *c, uint64_t *d, uint64_t *e, uint64_t *f) { *a = *b = *c = *d = *e = *f = 0; }
void mtl_res_counts(uint32_t tick, const char *why) { (void)tick; (void)why; }
void mtl_res_snapshot(mtl_res_count *out) { memset(out, 0, sizeof *out); }
void mtl_alloc_stats(uint64_t *w, uint64_t *g, int *n) { *w = *g = 0; *n = 0; }
void mtl_args_stats(uint64_t *e, uint64_t *r, uint64_t *p) { *e = *r = *p = 0; }
void mtl_barrier_stats(uint64_t *s, uint64_t *f) { *s = *f = 0; }
uint64_t mtl_blit_splits(void) { return 0; }
void mtl_bw(uint64_t *l, uint64_t *s, uint64_t *f) { *l = *s = *f = 0; }
uint64_t mtl_copy_cut_count(void) { return 0; }
uint64_t mtl_cut_count(void) { return 0; }
void mtl_create_ns(uint64_t *l, uint64_t *p) { *l = *p = 0; }
void mtl_create_stats(uint64_t *l, uint64_t *p) { *l = *p = 0; }
uint64_t mtl_drawable_ns_take(void) { return 0; }
uint64_t mtl_ds_omit(void) { return 0; }
__attribute__((weak)) double mtl_gpu_ms(uint64_t f) { (void)f; return 0; }   // gfx_vk_core.c has the real one
int mtl_gpu_span(uint64_t f, uint64_t *t0, uint64_t *t1) { (void)f; *t0 = *t1 = 0; return 0; }
void mtl_lc_stats(uint64_t *t, uint64_t *l) { *t = *l = 0; }
void mtl_mem_stat(unsigned long long frame, unsigned long long rss_mb) { (void)frame; (void)rss_mb; }
int mtl_pkg_miss(uint64_t *missed) { if (missed) *missed = 0; return 0; }
int mtl_link_silent(void) { return 0; }
__attribute__((weak)) int mtl_present_wait_timeout(uint64_t ticket, uint64_t timeout_ns) { (void)timeout_ns; mtl_present_wait(ticket); return 1; }
void mtl_pkg_stats(uint64_t *u, uint64_t *r) { *u = *r = 0; }
void mtl_res_stats(char *out, size_t n) { if (n) out[0] = 0; }
void mtl_stats(uint64_t *p, uint64_t *d) { *p = *d = 0; }
void mtl_ub_present(double iv) { (void)iv; }
void mtl_ubd_stats(uint64_t *d, uint64_t *c) { *d = *c = 0; }
void mtl_ubp_stats(uint64_t *m, uint64_t *r, uint64_t *f) { *m = *r = *f = 0; }
void mtl_ubp_why(uint64_t w[5]) { memset(w, 0, 5 * sizeof *w); }
uint64_t mtl_udc_saved_bytes(void) { return 0; }
uint64_t mtl_upload_bytes(void) { return 0; }
uint64_t mtl_upload_gpu_ns_take(void) { return 0; }
uint64_t mtl_upload_ns_take(void) { return 0; }
void mtl_use_stats(uint64_t *c, uint64_t *s) { *c = *s = 0; }
void mtl_wt_stats(uint64_t *blits, uint64_t *bytes) { *blits = *bytes = 0; }
__attribute__((weak)) int mtl_tex_write_subregion(const tex_t *t, unsigned level, unsigned layer0, const NVNcopyRegion *r, const uint8_t *src, size_t row, size_t img, int bw, int bh, int bpb) {
    (void)t; (void)level; (void)layer0; (void)r; (void)src; (void)row; (void)img; (void)bw; (void)bh; (void)bpb;
    return 0;
}
__attribute__((weak)) void mtl_tex_storage_cpu_written(const tex_t *t) { (void)t; }   // gfx_vk_tex.c has the real one (clears a storage's GPU-written ownership)
int mtl_sb_snap_on(void) { return 0; }
uint32_t mtl_cs_ro_mask(uint64_t serial) { (void)serial; return 0; }
mtl_sbq *mtl_sbq_begin(void) { return NULL; }
void mtl_sbq_take(mtl_sbq *t, uint64_t addr, uint64_t size) { (void)t; (void)addr; (void)size; }
void mtl_sbq_seal(mtl_sbq *t) { (void)t; }
void mtl_sbq_set(mtl_sbq *t) { (void)t; }
void mtl_sbq_release(mtl_sbq *t, uint64_t fence) { (void)t; (void)fence; }
__attribute__((weak)) void mtl_pool_unaddress(const void *mem, uint64_t size) { (void)mem; (void)size; }
__attribute__((weak)) void mtl_vbuf_add(const void *buf_obj, const void *pool, const void *mem, uint64_t size) { (void)buf_obj; (void)pool; (void)mem; (void)size; }
__attribute__((weak)) void mtl_vbuf_del(const void *buf_obj) { (void)buf_obj; }
__attribute__((weak)) void mtl_vbuf_drop_pool(const void *pool) { (void)pool; }
__attribute__((weak)) void mtl_vbuf_drop_range(const void *mem, uint64_t size) { (void)mem; (void)size; }
void mtl_vtex_drop_pool(const void *pool) { (void)pool; }
__attribute__((weak)) void mtl_vtouch_add(const void *mem, uint64_t size) { (void)mem; (void)size; }
void dm_gfx_passdump_next(long n) { (void)n; }
void dm_gfx_shot_at(long k, const char *path) { (void)k; (void)path; }
void dm_gfx_texdump_next(const char *path) { (void)path; }
void dm_gfx_texlist(int target) { (void)target; }
void dm_gfx_texraw(uint64_t serial, const char *path) { (void)serial; (void)path; }
