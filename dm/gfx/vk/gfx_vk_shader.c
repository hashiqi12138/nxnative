// Android port, Vulkan backend: the game's shaders (see gfx_vk.h).
// The bundle (dm/android/tools/shader_vk.py) is mapped read-only: entries sorted by key, each the SPIR-V of one Switch shader and its binary reflection.
// The translator numbers every stage's bindings from 0 in set 0; at module creation each stage's bindings move to a set of its own (vertex 0, fragment 1,
// geometry 2, tessellation 3 / 4; compute 0) by rewriting the DescriptorSet decorations, so a program's stages never collide.
#include "gfx_vk.h"
#if defined(DM_OHOS)
#include "spv_lower_int64.h"
#endif
#include "nvn_hmap.h"
#include <CommonCrypto/CommonDigest.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef struct __attribute__((packed)) { uint64_t key; uint32_t stage, spv_off, spv_len, refl_off, refl_len, pad; } bent;
static const uint8_t *g_bundle; static uint32_t g_nent; static const bent *g_ent;
static const uint8_t *g_overlay; static uint32_t g_ov_nent; static const bent *g_ov_ent;
static void overlay_open_once(void) {
    const char *p = getenv("DM_VK_SHADERS_OVERLAY"); char buf[1024];
    if (!p) { const char *r = getenv("DM_ROOT"); snprintf(buf, sizeof buf, "%s/captured_shaders/shaders_overlay.dmsv", r ? r : "."); p = buf; }
    int fd = open(p, O_RDONLY | O_CLOEXEC); struct stat st;
    if (fd < 0 || fstat(fd, &st) || st.st_size < 12) { if (fd >= 0) close(fd); return; }
    g_overlay = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0); close(fd);
    if (g_overlay == MAP_FAILED || memcmp(g_overlay, "DMSV", 4)) { g_overlay = NULL; return; }
    memcpy(&g_ov_nent, g_overlay + 8, 4); g_ov_ent = (const bent *)(g_overlay + 12);
    VKLOG("shader overlay %s: %u shaders, %.1f MB", p, g_ov_nent, st.st_size / 1048576.0);
}
void vk_shaders_open(const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC); struct stat st;
    if (fd < 0 || fstat(fd, &st)) { VKLOG("[RED] no shader bundle at %s: nothing will be drawn", path); if (fd >= 0) close(fd); return; }
    g_bundle = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0); close(fd);
    if (g_bundle == MAP_FAILED || memcmp(g_bundle, "DMSV", 4)) { VKLOG("[RED] %s is not a shader bundle", path); g_bundle = NULL; return; }
    memcpy(&g_nent, g_bundle + 8, 4); g_ent = (const bent *)(g_bundle + 12);
    VKLOG("shader bundle %s: %u shaders, %.1f MB", path, g_nent, st.st_size / 1048576.0);
}
static void bundle_open_once(void) {
    const char *p = getenv("DM_VK_SHADERS"); char buf[1024];
    if (!p) { const char *r = getenv("DM_ROOT"); snprintf(buf, sizeof buf, "%s/shaders.dmsv", r ? r : "."); p = buf; }
    vk_shaders_open(p);
    overlay_open_once();
}
// once, and every caller waits until it is open: the replay and the prewarm threads both look shaders up at start, and a lookup that ran before the bundle
// was open cached its shader as missing for good (every draw skipped as "no program" in some runs)
static void bundle_auto(void) { static pthread_once_t once = PTHREAD_ONCE_INIT; pthread_once(&once, bundle_open_once); }
int vk_shader_keys(uint32_t stage, uint64_t *out, int max) {   // the bundle's shaders of one stage (gfx_vk_exec.c compute_warm)
    bundle_auto(); int n = 0;
    for (uint32_t i = 0; i < g_nent && n < max; i++) { uint32_t st; memcpy(&st, &g_ent[i].stage, 4); if (st == stage) memcpy(&out[n++], &g_ent[i].key, 8); }
    return n;
}
static void cov_note(uint64_t key, int hit);   // defined below with the counters
static const bent *find_in(const bent *ent, uint32_t nent, uint64_t key, int record_cov) {
    uint32_t lo = 0, hi = nent;
    while (lo < hi) { uint32_t m = (lo + hi) / 2; uint64_t k; memcpy(&k, &ent[m].key, 8); if (k < key) lo = m + 1; else hi = m; }
    if (lo < nent) { uint64_t k; memcpy(&k, &ent[lo].key, 8); if (k == key) { if (record_cov) cov_note(key, 1); return &ent[lo]; } }
    return NULL;
}
static const bent *find(uint64_t key, const uint8_t **base_out) {
    const bent *e = g_bundle ? find_in(g_ent, g_nent, key, 1) : NULL;
    if (e) { if (base_out) *base_out = g_bundle; return e; }
    e = g_overlay ? find_in(g_ov_ent, g_ov_nent, key, 1) : NULL;
    if (e && base_out) *base_out = g_overlay;
    return e;
}
int vk_shader_stage(uint64_t key) { bundle_auto(); const bent *e = find(key, NULL); return e ? (int)e->stage : -1; }   // the NVN stage the bundle has this shader as

// Run-time capture: a shader a draw needs that the bundle does not have is saved as DM_ROOT/captured_shaders/<key>.bin ("DMSC", u32 control length, u32 code length, the control
// section as its key hashed it, the code area), and the porter translates the folder into the bundle at the next port (porter/pipeline.py, shader_vk.py --capture).
// Xenoblade Chronicles 3 sets hundreds of programs whose code is in no game file (GLSLC outputs of its Firehawk effects, and vertex / pixel shaders of models: a machine near
// the camera in Everlight Plain drew as a black silhouette, its depth pre-pass drawn and its G-buffer draw skipped); 51 of them in the opening and the first field.
// The game may free a control section once SetShaders returns, so SetShaders keeps a copy of each one the bundle lacks (shader_set); the file is written only when a draw misses
// the key (vk_shader_missing) and the code area then still hashes to it
typedef struct { uint64_t key, data; uint32_t nctl, ncode; uint8_t *ctl; } pend_t;
enum { NPEND = 4096 };
static pend_t g_pend[NPEND]; static unsigned g_npend; static pthread_mutex_t g_pend_mu = PTHREAD_MUTEX_INITIALIZER;
static void shader_set(const uint8_t k[8], const void *control, uint64_t data, uint32_t ncode) {
    uint64_t key = 0; for (int i = 0; i < 8; i++) key = key << 8 | k[i];
    if (!key || !control || !data || !ncode || ncode >= (1u << 24) || vk_shader_stage(key) >= 0) return;
    uint32_t nctl = 0x880, own; memcpy(&own, (const uint8_t *)control + 0x20, 4); if (own >= 0x760 && own < 0x880) nctl = own;   // as hle_nvn.c keys_hash
    uint8_t *c = malloc(nctl); if (!c) return; memcpy(c, control, nctl);
    pthread_mutex_lock(&g_pend_mu);
    pend_t *p = &g_pend[g_npend++ % NPEND]; free(p->ctl); *p = (pend_t){key, data, nctl, ncode, c};   // the oldest goes: a draw needs a program soon after it is set
    pthread_mutex_unlock(&g_pend_mu);
}
__attribute__((constructor)) static void shader_set_on(void) { extern void (*g_nvn_on_shader)(const uint8_t *, const void *, uint64_t, uint32_t); g_nvn_on_shader = shader_set; }
// How complete the bundle is for the run that just happened. A [RED] line names one shader that was
// missing; without a denominator there is no way to say whether that was 1 of 3 or 1 of 3000, which is
// the difference between "this port's bundle is nearly whole" and "this game is not covered". Counted
// per distinct key, so a shader a frame asks for every frame does not drown the number.
#define COV_SLOTS 8192u   // power-of-2 open-addressed hash table (replaces O(N) 4096-entry linear scan on every shader lookup)
static _Atomic uint64_t g_cov_hit[COV_SLOTS], g_cov_miss[COV_SLOTS];
static _Atomic int g_cov_nhit, g_cov_nmiss;
static void cov_note(uint64_t key, int hit) {
    if (!key) return;
    _Atomic uint64_t *tab = hit ? g_cov_hit : g_cov_miss;
    _Atomic int *n = hit ? &g_cov_nhit : &g_cov_nmiss;
    uint32_t idx = (uint32_t)((key * 11400714819323198485ull) >> 51) & (COV_SLOTS - 1u);
    for (uint32_t probe = 0; probe < COV_SLOTS; probe++) {
        uint32_t slot = (idx + probe) & (COV_SLOTS - 1u);
        uint64_t cur = atomic_load_explicit(&tab[slot], memory_order_relaxed);
        if (cur == key) return;
        if (cur == 0) {
            uint64_t expected = 0;
            if (atomic_compare_exchange_strong_explicit(&tab[slot], &expected, key,
                                                        memory_order_relaxed, memory_order_relaxed)) {
                atomic_fetch_add_explicit(n, 1, memory_order_relaxed);
                return;
            }
            if (expected == key) return;
        }
    }
}
void vk_shader_coverage(int *hit, int *miss) {
    *hit = atomic_load(&g_cov_nhit); *miss = atomic_load(&g_cov_nmiss);
}
void vk_shader_coverage_report(void) {
    int h = atomic_load(&g_cov_nhit), m = atomic_load(&g_cov_nmiss);
    if (!h && !m) return;
    // The line a person reads after a run: how much of what the game asked for this bundle had.
    VKLOG("shader coverage: %d of %d requested programs in the bundle (%.1f%%), %d missing",
          h, h + m, h + m ? 100.0 * h / (h + m) : 0.0, m);
}
// Printed on the way out, so every run ends with the number whether it played for a minute or an
// hour. A crash skips this (the process does not return), which is why `nxctl crash` reads the log
// for the last coverage line rather than expecting one in the report.
__attribute__((destructor)) static void shader_cov_atexit(void) { vk_shader_coverage_report(); }
// A run that crashes never reaches that destructor either. Missing shaders are rare after warm-up, so
// this is cheap: report the running coverage about once a minute while the run is still alive.
static _Atomic long long g_cov_last_report_ns;
static void cov_report_periodic(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    long long now = (long long)ts.tv_sec * 1000000000ll + ts.tv_nsec;
    long long last = atomic_load(&g_cov_last_report_ns);
    if (!last) { atomic_store(&g_cov_last_report_ns, now); return; }   // first miss: start the clock
    if (now - last < 60000000000ll) return;
    if (!atomic_compare_exchange_strong(&g_cov_last_report_ns, &last, now)) return;
    vk_shader_coverage_report();
}
void vk_shader_missing(uint64_t key) {
    cov_note(key, 0);
    cov_report_periodic();
    pend_t p = {0};
    pthread_mutex_lock(&g_pend_mu);
    for (unsigned i = 0; i < NPEND && i < g_npend; i++) if (g_pend[i].key == key && g_pend[i].ctl) { p = g_pend[i]; p.ctl = malloc(p.nctl); if (p.ctl) memcpy(p.ctl, g_pend[i].ctl, p.nctl); break; }
    pthread_mutex_unlock(&g_pend_mu);
    if (!p.ctl) { VKLOG("[RED] shader %016llx is not in the bundle (and was not set while the capture could see it)", (unsigned long long)key); return; }
    uint8_t md[CC_SHA256_DIGEST_LENGTH]; CC_SHA256_CTX hc; CC_SHA256_Init(&hc); CC_SHA256_Update(&hc, p.ctl, p.nctl); CC_SHA256_Update(&hc, (const void *)(uintptr_t)p.data, p.ncode); CC_SHA256_Final(md, &hc);
    uint64_t now = 0; for (int i = 0; i < 8; i++) now = now << 8 | md[i];
    if (now != key) { VKLOG("[RED] shader %016llx is not in the bundle; its code area changed since SetShaders, not saved", (unsigned long long)key); free(p.ctl); return; }
    const char *r = getenv("DM_ROOT"); char dir[1024], path[1100], tmp[1110]; snprintf(dir, sizeof dir, "%s/captured_shaders", r ? r : "."); mkdir(dir, 0755);
    snprintf(path, sizeof path, "%s/%016llx.bin", dir, (unsigned long long)key); snprintf(tmp, sizeof tmp, "%s.part", path);
    struct stat st; if (!stat(path, &st)) { VKLOG("[RED] shader %016llx is not in the bundle: captured in %s by an earlier run, the next port translates it", (unsigned long long)key, path); free(p.ctl); return; }
    FILE *f = fopen(tmp, "wb"); uint32_t hdr[3] = {0x43534d44, p.nctl, p.ncode};   // "DMSC"
    int ok = f && fwrite(hdr, 1, 12, f) == 12 && fwrite(p.ctl, 1, p.nctl, f) == p.nctl && fwrite((const void *)(uintptr_t)p.data, 1, p.ncode, f) == p.ncode;
    if (f && fclose(f)) ok = 0;
    if (!ok || rename(tmp, path)) { VKLOG("[RED] shader %016llx is not in the bundle, and %s could not be written", (unsigned long long)key, path); unlink(tmp); }
    else VKLOG("[RED] shader %016llx is not in the bundle: saved to %s, the next port translates it", (unsigned long long)key, path);
    free(p.ctl);
}
static VkShaderStageFlags stage_flag(int st) {
    switch (st) { case 0: return VK_SHADER_STAGE_VERTEX_BIT; case 1: return VK_SHADER_STAGE_FRAGMENT_BIT; case 2: return VK_SHADER_STAGE_GEOMETRY_BIT;
                  case 3: return VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT; case 4: return VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT; default: return VK_SHADER_STAGE_COMPUTE_BIT; }
}
static int set_of(int st) { return st == 5 ? 0 : st == 0 ? 0 : st == 1 ? 1 : st == 2 ? 2 : st; }
static VkDescriptorType desc_type(int d) {
    switch (d) { case RD_UBO: return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER; case RD_SSBO: return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; case RD_SAMPLED: return VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                 case RD_STORAGE: return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; case RD_TBUF: return VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER; case RD_STORAGE_TBUF: return VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
                 case RD_IMAGE: return VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE; default: return VK_DESCRIPTOR_TYPE_SAMPLER; }
}
// Stage interfaces. Vulkan requires every input location of a stage to be declared as an output of the stage before it (VUID-RuntimeSpirv-OpEntryPoint-08743);
// the translator writes each stage apart, so a stage may read locations the one before never declares. Xenoblade Chronicles 3's passthrough geometry shaders
// (written out as ordinary ones, forwarding all 16 attributes) follow vertex shaders with two outputs, and Adreno refused those pipelines (VK_ERROR_UNKNOWN).
// The earlier stage then gets a variant that declares the missing vec4 outputs and leaves them unwritten; a vertex shader's variant then stores (0, 0, 0, 1) to them
// as to its own outputs (spv_vs_init), the values Maxwell gives unwritten outputs, where Vulkan leaves them undefined.
static int spv_is_vec4(const uint32_t *w, uint32_t fn, uint32_t t) {   // a vec4 of 32-bit floats, or an array of them (per-vertex inputs)
    for (int depth = 0; depth < 3; depth++) { uint32_t i = 5, found = 0;
        while (i < fn) { uint32_t n = w[i] >> 16; if (!n) return 0; if (w[i + 1] == t && ((w[i] & 0xffff) == 23 || (w[i] & 0xffff) == 28 || (w[i] & 0xffff) == 32)) { found = i; break; } i += n; }
        if (!found) return 0; uint32_t op = w[found] & 0xffff;
        if (op == 32) { t = w[found + 3]; continue; }   // OpTypePointer
        if (op == 28) { t = w[found + 2]; continue; }   // OpTypeArray
        if (w[found + 3] != 4) return 0; for (i = 5; i < fn;) { if ((w[i] & 0xffff) == 22 && w[i + 1] == w[found + 2]) return w[i + 2] == 32; i += w[i] >> 16; } return 0; }
    return 0;
}
static void spv_io_locs(const uint32_t *w, uint32_t nw, uint32_t *in, uint32_t *out) {
    *in = *out = 0; uint32_t fn = nw;
    for (uint32_t i = 5; i < nw;) { uint32_t n = w[i] >> 16; if (!n) return; if ((w[i] & 0xffff) == 54) { fn = i; break; } i += n; }
    for (uint32_t i = 5; i < fn;) { uint32_t n = w[i] >> 16;
        if ((w[i] & 0xffff) == 71 && n == 4 && w[i + 2] == 30 && w[i + 3] < 32) {   // OpDecorate Location
            uint32_t v = w[i + 1];
            for (uint32_t j = 5; j < fn;) { uint32_t m = w[j] >> 16; if ((w[j] & 0xffff) == 59 && w[j + 2] == v) {
                    if (spv_is_vec4(w, fn, w[j + 1])) { if (w[j + 3] == 1) *in |= 1u << w[i + 3]; else if (w[j + 3] == 3) *out |= 1u << w[i + 3]; }
                    else if (w[j + 3] == 3) *out |= 1u << w[i + 3];   // an output of another type still takes its location
                    break; }
                j += m; } }
        i += n; }
}
// A vertex shader's outputs start as (0, 0, 0, 1), as on Maxwell: the translator stores only the components the shader writes and Vulkan leaves the rest
// undefined (dmsh_build.py vs_init does the same for the Apple chain, found on Link's Awakening's lighting). Pokémon Legends: Arceus's deferred lighting draws
// with vertex shader 1327af7c2b78070e, which writes out0.xy only, and its pixel shaders divide by in0.w: every lit pixel was wrong (a washed-out picture,
// dark hair and cloth turned white). Each vec4 output with a Location gets that value stored at the entry point's start. NULL when the module is not as expected
static uint32_t *spv_vs_init(const uint32_t *w, uint32_t nw, uint32_t *onw) {
    uint32_t bound = w[3], fn = 0, ep = 0, f32 = 0, v4 = 0, c0 = 0, c1 = 0; uint8_t *ptr = calloc(bound, 1), *loc = calloc(bound, 1); uint32_t vars[32], nv = 0;
    for (uint32_t i = 5; i < nw;) { uint32_t n = w[i] >> 16, op = w[i] & 0xffff; if (!n || i + n > nw) goto fail;
        if (op == 54) { fn = i; break; }
        if (op == 15 && n >= 3 && w[i + 1] == 0) ep = w[i + 2];   // OpEntryPoint Vertex
        if (op == 22 && n == 3 && w[i + 2] == 32) f32 = w[i + 1];
        if (op == 23 && n == 4 && w[i + 2] == f32 && w[i + 3] == 4 && f32) v4 = w[i + 1];
        if (op == 32 && n == 4 && w[i + 2] == 3 && v4 && w[i + 3] == v4 && w[i + 1] < bound) ptr[w[i + 1]] = 1;   // OpTypePointer Output vec4
        if (op == 43 && n == 4 && w[i + 1] == f32 && f32) { if (w[i + 3] == 0) c0 = w[i + 2]; else if (w[i + 3] == 0x3f800000) c1 = w[i + 2]; }
        if (op == 71 && n == 4 && w[i + 2] == 30 && w[i + 1] < bound) loc[w[i + 1]] = 1;   // Location
        i += n; }
    if (!fn || !ep || !v4) goto fail;
    for (uint32_t i = 5; i < fn;) { uint32_t n = w[i] >> 16; if ((w[i] & 0xffff) == 59 && n >= 4 && w[i + 3] == 3 && w[i + 1] < bound && ptr[w[i + 1]] && w[i + 2] < bound && loc[w[i + 2]] && nv < 32) vars[nv++] = w[i + 2]; i += n; }
    if (!nv) goto fail;
    uint32_t at = 0;   // the entry point's first block, after its OpVariables
    for (uint32_t i = fn; i < nw;) { uint32_t n = w[i] >> 16, op = w[i] & 0xffff; if (!n) goto fail;
        if (op == 54 && w[i + 2] == ep) { uint32_t j = i + n; while (j < nw && (w[j] & 0xffff) != 248) j += w[j] >> 16; j += 2;
            while (j < nw && ((w[j] & 0xffff) == 59 || (w[j] & 0xffff) == 8 || (w[j] & 0xffff) == 317)) j += w[j] >> 16; at = j; break; }
        i += n; }
    if (!at || at >= nw) goto fail;
    uint32_t dec[16], nd = 0, id = bound;
    if (!c0) { c0 = id++; dec[nd++] = 4u << 16 | 43; dec[nd++] = f32; dec[nd++] = c0; dec[nd++] = 0; }
    if (!c1) { c1 = id++; dec[nd++] = 4u << 16 | 43; dec[nd++] = f32; dec[nd++] = c1; dec[nd++] = 0x3f800000; }
    uint32_t cv = id++; dec[nd++] = 7u << 16 | 44; dec[nd++] = v4; dec[nd++] = cv; dec[nd++] = c0; dec[nd++] = c0; dec[nd++] = c0; dec[nd++] = c1;   // OpConstantComposite
    uint32_t *o = malloc(((size_t)nw + nd + 3 * nv) * 4), no = 0;
    memcpy(o, w, (size_t)fn * 4); no = fn; o[3] = id;
    memcpy(&o[no], dec, nd * 4); no += nd;
    memcpy(&o[no], &w[fn], (size_t)(at - fn) * 4); no += at - fn;
    for (uint32_t k = 0; k < nv; k++) { o[no++] = 3u << 16 | 62; o[no++] = vars[k]; o[no++] = cv; }   // OpStore
    memcpy(&o[no], &w[at], (size_t)(nw - at) * 4); no += nw - at;
    free(ptr); free(loc); *onw = no; return o;
fail:
    free(ptr); free(loc); return NULL;
}
static uint32_t *spv_add_outputs(const uint32_t *w, uint32_t nw, uint32_t mask, uint32_t *onw) {
    uint32_t fn = nw, ep = 0, lastdec = 0, bound = w[3], f32 = 0, v4 = 0, pv4 = 0;
    for (uint32_t i = 5; i < nw;) { uint32_t n = w[i] >> 16, op = w[i] & 0xffff; if (!n) return NULL; if (op == 54) { fn = i; break; }
        if (op == 15 && !ep) ep = i; if (op == 71 || op == 72) lastdec = i + n;
        if (op == 22 && w[i + 2] == 32) f32 = w[i + 1];
        i += n; }
    if (!ep || !lastdec || !f32) return NULL;
    for (uint32_t i = 5; i < fn;) { if ((w[i] & 0xffff) == 23 && w[i + 2] == f32 && w[i + 3] == 4) v4 = w[i + 1]; i += w[i] >> 16; }
    if (v4) for (uint32_t i = 5; i < fn;) { if ((w[i] & 0xffff) == 32 && w[i + 2] == 3 && w[i + 3] == v4) pv4 = w[i + 1]; i += w[i] >> 16; }
    int k = __builtin_popcount(mask); uint32_t ids[32], nid = 0;
    uint32_t *o = malloc(((size_t)nw + 16 * k + 16) * 4), no = 5; memcpy(o, w, 20);
    for (int l = 0; l < 32; l++) if (mask >> l & 1) ids[nid++] = bound++;
    uint32_t tv4 = v4 ? v4 : bound++, tpv4 = pv4 ? pv4 : bound++;
    for (uint32_t i = 5; i < fn;) { uint32_t n = w[i] >> 16;
        if (i == ep) { o[no++] = (n + nid) << 16 | 15; memcpy(&o[no], &w[i + 1], (n - 1) * 4); no += n - 1; memcpy(&o[no], ids, nid * 4); no += nid; }   // the entry point lists them
        else { memcpy(&o[no], &w[i], n * 4); no += n; }
        i += n;
        if (i == lastdec) { uint32_t q = 0; for (int l = 0; l < 32; l++) if (mask >> l & 1) { o[no++] = 4u << 16 | 71; o[no++] = ids[q++]; o[no++] = 30; o[no++] = (uint32_t)l; } }   // Location
    }
    if (!v4) { o[no++] = 4u << 16 | 23; o[no++] = tv4; o[no++] = f32; o[no++] = 4; }
    if (!pv4) { o[no++] = 4u << 16 | 32; o[no++] = tpv4; o[no++] = 3; o[no++] = tv4; }
    for (uint32_t q = 0; q < nid; q++) { o[no++] = 4u << 16 | 59; o[no++] = tpv4; o[no++] = ids[q]; o[no++] = 3; }   // OpVariable Output
    memcpy(&o[no], &w[fn], (nw - fn) * 4); no += nw - fn;
    o[3] = bound; *onw = no; return o;
}
static nvn_hmap g_shaders = {.klen = 16};   // {key, stage} → vkshader_t*
static pthread_mutex_t g_sh_mu = PTHREAD_MUTEX_INITIALIZER;
// Shared layouts keep pipeline layouts and descriptor bindings reusable across shaders; g_sh_mu protects this cache too.
uint32_t vk_pool_cap(int kind, uint32_t max_count) {
    uint32_t cap = 32;
    if (kind == RK_TEX_POOL || kind == RK_IMG_POOL) {
        uint32_t lim = kind == RK_IMG_POOL ? V.props.limits.maxPerStageDescriptorStorageImages
                                           : V.props.limits.maxPerStageDescriptorSampledImages;
#if defined(DM_OHOS)
        // Maleoon 910 supports Vulkan 1.2 NonUniform descriptor indexing up to 500,000 sampled images/samplers.
        // With NonUniform injected in spv_shrink_pool_arrays(), large bindless arrays compile without IR unrolling OOM
        // and cover Switch 2 games whose NVN texture IDs span thousands of slots (e.g. OoT: tid 258..4383, sid 256..424).
        // Without NonUniform support, fall back to a small cap to avoid compiler OOM.
        if (kind == RK_TEX_POOL && V.has_desc_idx) {
            static int ohos_tex_cap = -1;
            if (ohos_tex_cap < 0) { const char *e = getenv("DM_VK_POOL_CAP"); ohos_tex_cap = e && atoi(e) > 0 ? atoi(e) : 8192; }
            cap = (uint32_t)ohos_tex_cap;
            if (cap > lim) cap = lim;
            return cap;
        }
        if (kind == RK_IMG_POOL && V.has_desc_idx_img) {
            static int ohos_img_cap = -1;
            if (ohos_img_cap < 0) { const char *e = getenv("DM_VK_IMG_POOL_CAP"); ohos_img_cap = e && atoi(e) > 0 ? atoi(e) : 4096; }
            cap = (uint32_t)ohos_img_cap;
            if (cap > lim) cap = lim;
            return cap;
        }
        static int ohos_cap = -1;
        if (ohos_cap < 0) { const char *e = getenv("DM_VK_POOL_CAP"); ohos_cap = e && atoi(e) > 0 ? atoi(e) : 64; }
        cap = lim >= 256 ? (uint32_t)ohos_cap : 16;
#else
        cap = lim >= 4096 ? 1024 : lim >= 1024 ? 256 : lim >= 256 ? 64 : 16;
#endif
    } else if (kind == RK_SAMP_POOL) {
        uint32_t lim = V.props.limits.maxPerStageDescriptorSamplers;
#if defined(DM_OHOS)
        if (V.has_desc_idx) {
            static int ohos_samp_cap = -1;
            if (ohos_samp_cap < 0) { const char *e = getenv("DM_VK_SAMP_POOL_CAP"); ohos_samp_cap = e && atoi(e) > 0 ? atoi(e) : 1024; }
            cap = (uint32_t)ohos_samp_cap;
            if (cap > lim) cap = lim;
            return cap;
        }
        cap = lim >= 128 ? 16 : 8;
#else
        cap = lim >= 512 ? 256 : lim >= 128 ? 64 : 16;
#endif
    }
    return max_count && cap > max_count ? max_count : cap;
}
static void spv_hoist_array_len_consts(uint32_t *w, uint32_t nw) {
    // SPIR-V requires an OpTypeArray's length OpConstant to precede OpTypeArray.
    // Some translated bindless shaders append pool-length OpConstants at the end of the type section;
    // Maleoon's libbishenggpucompiler dereferences NULL (sig=11) when OpTypeArray forward-references an OpConstant.
    uint32_t fn = nw, first_arr = nw;
    uint32_t arr_pos[64], arr_len[64]; int narr = 0;
    uint32_t h_pos[64], h_id[64]; int nh = 0;
    for (uint32_t i = 5; i < nw;) {
        uint32_t n = w[i] >> 16, op = w[i] & 0xffff;
        if (!n || i + n > nw) return;
        if (op == 54) { fn = i; break; }
        if (op == 28 && n == 4 && narr < 64) { arr_pos[narr] = i; arr_len[narr++] = w[i + 3]; }
        i += n;
    }
    if (!narr) return;
    for (uint32_t i = 5; i < fn;) {
        uint32_t n = w[i] >> 16, op = w[i] & 0xffff;
        if (op == 43 && n == 4) {
            uint32_t cid = w[i + 2], earliest = nw;
            for (int a = 0; a < narr; a++) if (arr_len[a] == cid && arr_pos[a] < i && arr_pos[a] < earliest) earliest = arr_pos[a];
            if (earliest < i && nh < 64) {
                int dup = 0; for (int k = 0; k < nh; k++) if (h_id[k] == cid) dup = 1;
                if (!dup) { h_pos[nh] = i; h_id[nh++] = cid; if (earliest < first_arr) first_arr = earliest; }
            }
        }
        i += n;
    }
    if (!nh || first_arr >= fn) return;
    uint32_t span = fn - first_arr;
    uint32_t *tmp = malloc((size_t)span * 4);
    if (!tmp) return;
    uint32_t o = 0;
    for (int k = 0; k < nh; k++) { memcpy(&tmp[o], &w[h_pos[k]], 16); o += 4; }
    for (uint32_t i = first_arr; i < fn;) {
        uint32_t n = w[i] >> 16;
        int skip = 0;
        for (int k = 0; k < nh; k++) if (h_pos[k] == i) { skip = 1; break; }
        if (!skip) { memcpy(&tmp[o], &w[i], (size_t)n * 4); o += n; }
        i += n;
    }
    if (o == span) memcpy(&w[first_arr], tmp, (size_t)span * 4);
    free(tmp);
}
static void spv_shrink_pool_arrays(uint32_t **pw, uint32_t *pnw, const dmsv_bind *binds, int nbind, int stage, uint32_t set_num, uint16_t *seen_binding_out, uint8_t *has_seen_out) {
    uint32_t *w = *pw, nw = *pnw;
    uint32_t caps[64], cb[64], ckinds[64], vids[64] = {0}, arr_pos[64] = {0}; int ncap = 0;
    int want_nu = 0, need_nu_samp = 0, need_nu_img = 0;
    uint32_t max_b = 0;
    for (int i = 0; i < nbind; i++) if (binds[i].binding > max_b) max_b = binds[i].binding;
    for (int i = 0; i < nbind && ncap < 64; i++) {
        const dmsv_bind *b = &binds[i];
        if (b->kind != RK_TEX_POOL && b->kind != RK_IMG_POOL && b->kind != RK_SAMP_POOL) continue;
        uint32_t c = vk_pool_cap(b->kind, b->count);
#if defined(DM_OHOS)
        int use_nu = (b->kind == RK_IMG_POOL) ? V.has_desc_idx_img : V.has_desc_idx;
        if (use_nu) {
            want_nu = 1;
            if (b->kind == RK_IMG_POOL) need_nu_img = 1; else need_nu_samp = 1;
        }
        if (c && (c != b->count || use_nu)) { cb[ncap] = b->binding; ckinds[ncap] = (uint32_t)b->kind; caps[ncap++] = c; }
#else
        if (b->count && c < b->count) { cb[ncap] = b->binding; ckinds[ncap] = (uint32_t)b->kind; caps[ncap++] = c; }
#endif
    }
    (void)stage; (void)set_num; (void)seen_binding_out; (void)has_seen_out; (void)max_b;
    if (!ncap) return;
    uint32_t fn = nw, u32_ty = 0, u32_after = 0, bool_ty = 0;
    uint32_t cap_after = 5, ext_after = 5, dec_after = 5, ep_pos = 0, ep_id = 0, em_after = 0;
    int has_cap_nu = 0, has_cap_samp = 0, has_cap_img = 0, has_ext_di = 0;
    int has_early_z = 0, has_frag_depth = 0, has_kill = 0;
    for (uint32_t i = 5; i < nw;) {
        uint32_t n = w[i] >> 16, op = w[i] & 0xffff; if (!n || i + n > nw) break;
        if (op == 54) { fn = i; break; }
        if (op == 15 && !ep_pos) { ep_pos = i; if (n >= 3) ep_id = w[i + 2]; em_after = i + n; }
        if (op == 16 || op == 331) {
            em_after = i + n;
            if (op == 16 && n >= 3 && w[i + 2] == 9) has_early_z = 1;   // EarlyFragmentTests
        }
        if (op == 17) {
            cap_after = i + n;
            if (n == 2 && w[i + 1] == 5301) has_cap_nu = 1;
            if (n == 2 && w[i + 1] == 5307) has_cap_samp = 1;
            if (n == 2 && w[i + 1] == 5309) has_cap_img = 1;
        } else if (op == 10) {
            ext_after = i + n;
            if (n >= 8 && !memcmp(&w[i + 1], "SPV_EXT_descriptor_indexing", 28)) has_ext_di = 1;
        } else if (op == 71 || op == 72) {
            dec_after = i + n;
            if (op == 71 && n >= 4 && w[i + 2] == 11 && w[i + 3] == 22) has_frag_depth = 1;       // BuiltIn FragDepth
            if (op == 72 && n >= 5 && w[i + 3] == 11 && w[i + 4] == 22) has_frag_depth = 1;
        } else if (op == 20 && n == 2 && !bool_ty) {
            bool_ty = w[i + 1];
        } else if (op == 21 && n == 4 && w[i + 2] == 32 && w[i + 3] == 0 && !u32_ty) {
            u32_ty = w[i + 1]; u32_after = i + n;
        }
        i += n;
    }
    if (ext_after < cap_after) ext_after = cap_after;
    if (em_after < ext_after) em_after = ext_after;
    if (dec_after < em_after) dec_after = em_after;
    if (!u32_ty || !u32_after || fn >= nw) return;

    int nmatched = 0;
    for (int ci = 0; ci < ncap; ci++) {
        uint32_t vid = 0, pt = 0, arr = 0;
        for (uint32_t i = 5; i < fn;) {
            uint32_t n = w[i] >> 16, op = w[i] & 0xffff; if (!n || i + n > fn) break;
            if (op == 71 && n >= 4 && w[i + 2] == 33 && w[i + 3] == cb[ci]) vid = w[i + 1];
            else if (op == 59 && n >= 4 && w[i + 2] == vid) pt = w[i + 1];
            i += n;
        }
        vids[ci] = vid;
        if (!pt) continue;
        for (uint32_t i = 5; i < fn;) {
            uint32_t n = w[i] >> 16, op = w[i] & 0xffff; if (!n || i + n > fn) break;
            if (op == 32 && n >= 4 && w[i + 1] == pt) arr = w[i + 3];
            i += n;
        }
        if (!arr) continue;
        for (uint32_t i = 5; i < fn;) {
            uint32_t n = w[i] >> 16, op = w[i] & 0xffff; if (!n || i + n > fn) break;
            if (op == 28 && n >= 4 && w[i + 1] == arr) { arr_pos[ci] = i; nmatched++; break; }
            i += n;
        }
    }
    if (!nmatched) return;

    // Collect IDs to decorate with NonUniform (5300) when Vulkan 1.2 descriptor indexing is active.
    uint32_t orig_bound = w[3], bound = orig_bound;
    uint32_t *nu_ids = NULL; uint32_t nnu = 0, cap_nu = 0;
    uint8_t *fn_def = NULL, *nu_mark = NULL, *is_u32 = NULL;
    uint32_t n_seen_sites = 0;
#if defined(DM_OHOS)
    int want_seen = 0;
    {
        const char *no_sp = getenv("DM_VK_NO_SEEN_POOL");
        int stage_ok = (stage == 5) || (stage == 1 && V.has_frag_atomics) || (stage != 1 && stage != 5 && V.has_vert_atomics);
        if (want_nu && stage_ok && nbind < 95 && !(no_sp && atoi(no_sp))) {
            for (int ci = 0; ci < ncap; ci++)
                if (arr_pos[ci] && (ckinds[ci] == RK_TEX_POOL || ckinds[ci] == RK_IMG_POOL)) { want_seen = 1; break; }
        }
    }
    if (want_seen) {
        is_u32 = calloc(orig_bound, 1);
        for (uint32_t i = 5; i < nw;) {
            uint32_t n = w[i] >> 16, op = w[i] & 0xffff; if (!n || i + n > nw) break;
            if (is_u32 && n >= 3 && w[i + 1] == u32_ty && w[i + 2] < orig_bound &&
                (op == 43 || op == 44 || op == 55 || op == 61 || op == 12 || op == 81 || op == 124 || op == 169 || op == 245 || (op >= 126 && op <= 207)))
                is_u32[w[i + 2]] = 1;
            if (i >= fn && (op == 252 || op == 238 || op == 4416)) has_kill = 1;   // OpKill / OpDemoteToHelperInvocation / OpTerminateInvocation
            if (i >= fn && (op == 65 || op == 66) && n == 5) {
                uint32_t base = w[i + 3];
                for (int ci = 0; ci < ncap; ci++)
                    if (arr_pos[ci] && vids[ci] == base && (ckinds[ci] == RK_TEX_POOL || ckinds[ci] == RK_IMG_POOL)) { n_seen_sites++; break; }
            }
            i += n;
        }
        if (!n_seen_sites) { want_seen = 0; free(is_u32); is_u32 = NULL; }
    }
#endif
    if (want_nu) {
        fn_def = calloc(orig_bound, 1);
        nu_mark = calloc(orig_bound, 1);
        if (fn_def && nu_mark) {
            for (uint32_t i = fn; i < nw;) {
                uint32_t n = w[i] >> 16, op = w[i] & 0xffff; if (!n || i + n > nw) break;
                // Mark result IDs defined inside functions (so we never decorate OpConstants with NonUniform).
                if (op == 61 || op == 65 || op == 66 || op == 86 || op == 124 || op == 12 || op == 199 || op == 196 || op == 200 || op == 245 || op == 81 || op == 80 || op == 128 || op == 126 || op == 132 || op == 169) {
                    if (n >= 3 && w[i + 2] < orig_bound) fn_def[w[i + 2]] = 1;
                }
                i += n;
            }
            for (uint32_t i = fn; i < nw;) {
                uint32_t n = w[i] >> 16, op = w[i] & 0xffff; if (!n || i + n > nw) break;
                if ((op == 65 || op == 66) && n == 5) {   // OpAccessChain / OpInBoundsAccessChain %ty %res %base %idx
                    uint32_t res = w[i + 2], base = w[i + 3], idx = w[i + 4];
                    int is_pool = 0;
                    for (int ci = 0; ci < ncap; ci++) if (vids[ci] == base && arr_pos[ci]) { is_pool = 1; break; }
                    if (is_pool && idx < orig_bound && fn_def[idx]) {
                        if (!nu_mark[idx]) { nu_mark[idx] = 1; if (nnu == cap_nu) { cap_nu = cap_nu ? cap_nu * 2 : 64; nu_ids = realloc(nu_ids, cap_nu * sizeof *nu_ids); } nu_ids[nnu++] = idx; }
                        if (res < orig_bound && !nu_mark[res]) { nu_mark[res] = 1; if (nnu == cap_nu) { cap_nu = cap_nu ? cap_nu * 2 : 64; nu_ids = realloc(nu_ids, cap_nu * sizeof *nu_ids); } nu_ids[nnu++] = res; }
                    }
                } else if (op == 61 && n >= 4) {   // OpLoad %ty %res %ptr
                    uint32_t res = w[i + 2], ptr = w[i + 3];
                    if (ptr < orig_bound && nu_mark[ptr] && res < orig_bound && !nu_mark[res]) {
                        nu_mark[res] = 1; if (nnu == cap_nu) { cap_nu = cap_nu ? cap_nu * 2 : 64; nu_ids = realloc(nu_ids, cap_nu * sizeof *nu_ids); } nu_ids[nnu++] = res;
                    }
                } else if (op == 86 && n == 5) {   // OpSampledImage %ty %res %img %samp
                    uint32_t res = w[i + 2], im = w[i + 3], sm = w[i + 4];
                    if (((im < orig_bound && nu_mark[im]) || (sm < orig_bound && nu_mark[sm])) && res < orig_bound && !nu_mark[res]) {
                        nu_mark[res] = 1; if (nnu == cap_nu) { cap_nu = cap_nu ? cap_nu * 2 : 64; nu_ids = realloc(nu_ids, cap_nu * sizeof *nu_ids); } nu_ids[nnu++] = res;
                    }
                }
                i += n;
            }
        }
        free(fn_def); free(nu_mark);
    }

    // Build inserted words for capabilities, extension, NonUniform decorations, seen SSBO, and fresh array-len + clamp OpConstants.
    uint32_t add_cap[8], nadd_cap = 0;
    if (want_nu && nnu > 0) {
        if (!has_cap_nu) { add_cap[nadd_cap++] = (2u << 16) | 17; add_cap[nadd_cap++] = 5301; }
        if (need_nu_samp && !has_cap_samp) { add_cap[nadd_cap++] = (2u << 16) | 17; add_cap[nadd_cap++] = 5307; }
        if (need_nu_img && !has_cap_img) { add_cap[nadd_cap++] = (2u << 16) | 17; add_cap[nadd_cap++] = 5309; }
    }
    uint32_t add_ext[8], nadd_ext = 0;
    if (want_nu && nnu > 0 && !has_ext_di && w[1] < 0x00010500u) {
        static const char ext_nm[28] = "SPV_EXT_descriptor_indexing";
        add_ext[0] = (8u << 16) | 10;
        memcpy(&add_ext[1], ext_nm, 28);
        nadd_ext = 8;
    }
    uint32_t len_id[64] = {0}, clamp_id[64] = {0};
    uint32_t add_const[64 * 8 + 48], nadd_const = 0;
    for (int ci = 0; ci < ncap; ci++) {
        if (!arr_pos[ci] || !caps[ci]) continue;
        len_id[ci] = bound++;
        add_const[nadd_const++] = (4u << 16) | 43;
        add_const[nadd_const++] = u32_ty;
        add_const[nadd_const++] = len_id[ci];
        add_const[nadd_const++] = caps[ci];
        clamp_id[ci] = bound++;
        add_const[nadd_const++] = (4u << 16) | 43;
        add_const[nadd_const++] = u32_ty;
        add_const[nadd_const++] = clamp_id[ci];
        add_const[nadd_const++] = caps[ci] - 1;
    }
    uint32_t add_sdec[32], nadd_sdec = 0;
    uint32_t s_c0 = 0, s_c1 = 0, s_cmask = 0, s_ptr_u = 0, s_var = 0;
    uint32_t seen_binding = max_b + 1;
    int add_ep_var = 0;
#if defined(DM_OHOS)
    if (want_seen) {
        int spv13 = w[1] >= 0x00010300u;
        uint32_t sc = spv13 ? 12u : 2u;       // StorageBuffer (12) vs Uniform (2)
        uint32_t blk_dec = spv13 ? 2u : 3u;   // Block (2) vs BufferBlock (3)
        s_c0 = bound++; s_c1 = bound++; s_cmask = bound++;
        uint32_t s_rarr = bound++, s_str = bound++, s_ptr_s = bound++;
        s_ptr_u = bound++; s_var = bound++;
        add_sdec[nadd_sdec++] = (4u << 16) | 71; add_sdec[nadd_sdec++] = s_rarr; add_sdec[nadd_sdec++] = 6; add_sdec[nadd_sdec++] = 4;       // ArrayStride 4
        add_sdec[nadd_sdec++] = (3u << 16) | 71; add_sdec[nadd_sdec++] = s_str; add_sdec[nadd_sdec++] = blk_dec;                             // Block / BufferBlock
        add_sdec[nadd_sdec++] = (5u << 16) | 72; add_sdec[nadd_sdec++] = s_str; add_sdec[nadd_sdec++] = 0; add_sdec[nadd_sdec++] = 35; add_sdec[nadd_sdec++] = 0;   // Member 0 Offset 0
        add_sdec[nadd_sdec++] = (4u << 16) | 71; add_sdec[nadd_sdec++] = s_var; add_sdec[nadd_sdec++] = 34; add_sdec[nadd_sdec++] = set_num; // DescriptorSet
        add_sdec[nadd_sdec++] = (4u << 16) | 71; add_sdec[nadd_sdec++] = s_var; add_sdec[nadd_sdec++] = 33; add_sdec[nadd_sdec++] = seen_binding; // Binding
        if (!bool_ty) { bool_ty = bound++; add_const[nadd_const++] = (2u << 16) | 20; add_const[nadd_const++] = bool_ty; }
        add_const[nadd_const++] = (4u << 16) | 43; add_const[nadd_const++] = u32_ty; add_const[nadd_const++] = s_c0; add_const[nadd_const++] = 0;
        add_const[nadd_const++] = (4u << 16) | 43; add_const[nadd_const++] = u32_ty; add_const[nadd_const++] = s_c1; add_const[nadd_const++] = 1;
        add_const[nadd_const++] = (4u << 16) | 43; add_const[nadd_const++] = u32_ty; add_const[nadd_const++] = s_cmask; add_const[nadd_const++] = VK_SEEN_CAP - 1;
        add_const[nadd_const++] = (3u << 16) | 29; add_const[nadd_const++] = s_rarr; add_const[nadd_const++] = u32_ty;
        add_const[nadd_const++] = (3u << 16) | 30; add_const[nadd_const++] = s_str; add_const[nadd_const++] = s_rarr;
        add_const[nadd_const++] = (4u << 16) | 32; add_const[nadd_const++] = s_ptr_s; add_const[nadd_const++] = sc; add_const[nadd_const++] = s_str;
        add_const[nadd_const++] = (4u << 16) | 32; add_const[nadd_const++] = s_ptr_u; add_const[nadd_const++] = sc; add_const[nadd_const++] = u32_ty;
        add_const[nadd_const++] = (4u << 16) | 59; add_const[nadd_const++] = s_ptr_s; add_const[nadd_const++] = s_var; add_const[nadd_const++] = sc;
        if (w[1] >= 0x00010400u && ep_pos) add_ep_var = 1;
    }
#endif
    uint32_t add_em[4], nadd_em = 0;
#if defined(DM_OHOS)
    // Restoring EarlyFragmentTests on opaque bindless fragment shaders prevents the injected pool_seen SSBO store
    // from forcing late-Z and disabling Maleoon 910's TBDR hidden-surface removal (5-10x fragment overdraw).
    if (want_seen && stage == 1 && ep_id && !has_early_z && !has_frag_depth && !has_kill) {
        add_em[0] = (3u << 16) | 16;   // OpExecutionMode
        add_em[1] = ep_id;
        add_em[2] = 9;                 // EarlyFragmentTests
        nadd_em = 3;
    }
#endif
    uint32_t nadd_dec = (want_nu && nnu > 0) ? nnu * 3 : 0;
    uint32_t *nw_buf = malloc((size_t)(nw + nadd_cap + nadd_ext + nadd_em + nadd_dec + nadd_sdec + nadd_const + (uint32_t)add_ep_var) * 4);
    if (!nw_buf) { free(nu_ids); free(is_u32); return; }

    // Patch OpTypeArray length operands to our freshly-emitted OpConstant IDs before copying.
    for (int ci = 0; ci < ncap; ci++) if (arr_pos[ci] && len_id[ci]) w[arr_pos[ci] + 3] = len_id[ci];

    // Copy original stream while inserting at valid SPIR-V section boundaries:
    //   cap_after <= ext_after <= (ep_pos) <= em_after <= dec_after <= u32_after <= fn
    uint32_t o = 0, src = 0;
    memcpy(nw_buf + o, w + src, (size_t)(cap_after - src) * 4); o += cap_after - src; src = cap_after;
    if (nadd_cap) { memcpy(nw_buf + o, add_cap, (size_t)nadd_cap * 4); o += nadd_cap; }
    memcpy(nw_buf + o, w + src, (size_t)(ext_after - src) * 4); o += ext_after - src; src = ext_after;
    if (nadd_ext) { memcpy(nw_buf + o, add_ext, (size_t)nadd_ext * 4); o += nadd_ext; }
    if (add_ep_var && ep_pos >= src && ep_pos < em_after) {
        uint32_t ep_n = w[ep_pos] >> 16;
        memcpy(nw_buf + o, w + src, (size_t)(ep_pos - src) * 4); o += ep_pos - src; src = ep_pos;
        nw_buf[o++] = ((ep_n + 1) << 16) | 15;
        memcpy(nw_buf + o, w + src + 1, (size_t)(ep_n - 1) * 4); o += ep_n - 1; src += ep_n;
        nw_buf[o++] = s_var;
    }
    memcpy(nw_buf + o, w + src, (size_t)(em_after - src) * 4); o += em_after - src; src = em_after;
    if (nadd_em) { memcpy(nw_buf + o, add_em, (size_t)nadd_em * 4); o += nadd_em; }
    memcpy(nw_buf + o, w + src, (size_t)(dec_after - src) * 4); o += dec_after - src; src = dec_after;
    if (nadd_dec) {
        for (uint32_t k = 0; k < nnu; k++) { nw_buf[o++] = (3u << 16) | 71; nw_buf[o++] = nu_ids[k]; nw_buf[o++] = 5300; }
    }
    if (nadd_sdec) { memcpy(nw_buf + o, add_sdec, (size_t)nadd_sdec * 4); o += nadd_sdec; }
    memcpy(nw_buf + o, w + src, (size_t)(u32_after - src) * 4); o += u32_after - src; src = u32_after;
    if (nadd_const) { memcpy(nw_buf + o, add_const, (size_t)nadd_const * 4); o += nadd_const; }
    uint32_t fn_new = o + (fn - src);
    memcpy(nw_buf + o, w + src, (size_t)(nw - src) * 4); o += nw - src;
    nw_buf[3] = bound;
    free(nu_ids);
    free(w);
    *pw = w = nw_buf;
    *pnw = nw = o;

    // Patch UMin(38) feeding OpAccessChain on each pool variable to (caps[ci] - 1).
    struct { uint32_t pos, op, res, src; } hist[8] = {{0}};
    int hcur = 0;
    for (uint32_t i = fn_new; i < nw;) {
        uint32_t n = w[i] >> 16, op = w[i] & 0xffff; if (!n || i + n > nw) break;
        if ((op == 65 || op == 66) && n == 5) {
            uint32_t base = w[i + 3], idx = w[i + 4];
            for (int ci = 0; ci < ncap; ci++) {
                if (!clamp_id[ci] || vids[ci] != base) continue;
                uint32_t cur = idx;
                for (int k = 1; k <= 8; k++) {
                    int hi = (hcur - k) & 7;
                    if (hist[hi].op == 124 && hist[hi].res == cur) cur = hist[hi].src;   // unwrap OpBitcast
                    else if (hist[hi].op == 12 && hist[hi].res == cur) { w[hist[hi].pos + 6] = clamp_id[ci]; break; }   // patch UMin(38) bound
                }
                break;
            }
        }
        uint32_t res = 0, src_id = 0;
        if (op == 124 && n == 4) { res = w[i + 2]; src_id = w[i + 3]; }
        else if (op == 12 && n == 7 && w[i + 4] == 38) { res = w[i + 2]; src_id = w[i + 6]; }   // GLSL.std.450 UMin
        hist[hcur & 7] = (__typeof__(hist[0])){i, op, res, src_id};
        hcur++;
        i += n;
    }

#if defined(DM_OHOS)
    if (want_seen && n_seen_sites > 0) {
        // Pre-scan which blocks are loop headers (contain OpLoopMerge 246): splitting a loop header
        // would displace OpLoopMerge out of the back-edge target, so loop headers keep direct OpStore,
        // while all other blocks emit `if (seen[sidx] == 0) seen[sidx] = 1;` to eliminate ~20M/frame
        // coherent global store contention on Maleoon 910.
        uint8_t *is_lhdr = calloc(orig_bound, 1);
        uint32_t *end_lbl = calloc(orig_bound, sizeof(uint32_t));
        uint32_t cur_lbl = 0;
        for (uint32_t i = fn_new; i < nw;) {
            uint32_t n = w[i] >> 16, op = w[i] & 0xffff; if (!n || i + n > nw) break;
            if (op == 248 && n == 2) cur_lbl = w[i + 1];
            else if (op == 246 && cur_lbl < orig_bound && is_lhdr) is_lhdr[cur_lbl] = 1;
            i += n;
        }
        // Keep CFG-splitting read-before-write guard off by default (opt-in via DM_VK_SEEN_GUARD_MAX):
        // Maleoon's libbishenggpucompiler spikes anon RSS on split blocks in shaders with 1000+ Function locals,
        // triggering HarmonyOS RSS_THRESHOLD_KILLER. EarlyFragmentTests above avoids the overdraw cost with 0 CFG bloat.
        int guard_max = 0;
        { const char *eg = getenv("DM_VK_SEEN_GUARD_MAX"); if (eg) guard_max = atoi(eg); }
        int use_guard = (bool_ty && end_lbl && (int)n_seen_sites <= guard_max);
        uint32_t *out = malloc((size_t)(nw + n_seen_sites * (use_guard ? 48 : 20)) * 4);
        if (out) {
            memcpy(out, w, (size_t)fn_new * 4);
            uint32_t oo = fn_new;
            cur_lbl = 0;
            for (uint32_t i = fn_new; i < nw;) {
                uint32_t n = w[i] >> 16, op = w[i] & 0xffff; if (!n || i + n > nw) { while (i < nw) out[oo++] = w[i++]; break; }
                if (op == 248 && n == 2) cur_lbl = w[i + 1];
                for (uint32_t k = 0; k < n; k++) out[oo++] = w[i + k];
                if ((op == 65 || op == 66) && n == 5) {
                    uint32_t base = w[i + 3], idx = w[i + 4];
                    int record = 0;
                    for (int ci = 0; ci < ncap; ci++)
                        if (arr_pos[ci] && vids[ci] == base && (ckinds[ci] == RK_TEX_POOL || ckinds[ci] == RK_IMG_POOL)) { record = 1; break; }
                    if (record) {
                        uint32_t uidx = idx;
                        if (!is_u32 || idx >= orig_bound || !is_u32[idx]) {
                            uidx = bound++;
                            out[oo++] = (4u << 16) | 124; out[oo++] = u32_ty; out[oo++] = uidx; out[oo++] = idx;
                        }
                        uint32_t sidx = bound++, sptr = bound++;
                        out[oo++] = (5u << 16) | 199; out[oo++] = u32_ty; out[oo++] = sidx; out[oo++] = uidx; out[oo++] = s_cmask;
                        out[oo++] = (6u << 16) | 65;  out[oo++] = s_ptr_u; out[oo++] = sptr; out[oo++] = s_var; out[oo++] = s_c0; out[oo++] = sidx;
                        if (use_guard && (!is_lhdr || cur_lbl >= orig_bound || !is_lhdr[cur_lbl])) {
                            uint32_t sval = bound++, sis0 = bound++, lbl_wr = bound++, lbl_done = bound++;
                            out[oo++] = (4u << 16) | 61;  out[oo++] = u32_ty;  out[oo++] = sval; out[oo++] = sptr;
                            out[oo++] = (5u << 16) | 170; out[oo++] = bool_ty; out[oo++] = sis0; out[oo++] = sval; out[oo++] = s_c0;
                            out[oo++] = (3u << 16) | 247; out[oo++] = lbl_done; out[oo++] = 0;
                            out[oo++] = (4u << 16) | 250; out[oo++] = sis0; out[oo++] = lbl_wr; out[oo++] = lbl_done;
                            out[oo++] = (2u << 16) | 248; out[oo++] = lbl_wr;
                            out[oo++] = (3u << 16) | 62;  out[oo++] = sptr; out[oo++] = s_c1;
                            out[oo++] = (2u << 16) | 249; out[oo++] = lbl_done;
                            out[oo++] = (2u << 16) | 248; out[oo++] = lbl_done;
                            if (cur_lbl && cur_lbl < orig_bound) end_lbl[cur_lbl] = lbl_done;
                        } else {
                            out[oo++] = (3u << 16) | 62;  out[oo++] = sptr; out[oo++] = s_c1;
                        }
                    }
                }
                i += n;
            }
            if (end_lbl) {
                for (uint32_t i = fn_new; i < oo;) {
                    uint32_t n = out[i] >> 16, op = out[i] & 0xffff; if (!n || i + n > oo) break;
                    if (op == 245 && n >= 5) {   // OpPhi: remap split predecessor block labels
                        for (uint32_t k = 4; k < n; k += 2) {
                            uint32_t p = out[i + k];
                            if (p < orig_bound && end_lbl[p]) out[i + k] = end_lbl[p];
                        }
                    }
                    i += n;
                }
            }
            out[3] = bound;
            free(w);
            *pw = out;
            *pnw = oo;
            if (seen_binding_out) *seen_binding_out = (uint16_t)seen_binding;
            if (has_seen_out) *has_seen_out = 1;
        }
        free(is_lhdr);
        free(end_lbl);
    }
#endif
    free(is_u32);
}
static VkDescriptorSetLayout shader_layout(const VkDescriptorSetLayoutBinding *b, uint32_t n) {
    struct { uint32_t n, b[96][4]; } k = {.n = n};
    static nvn_hmap cache = {.klen = sizeof k};
    for (uint32_t i = 0; i < n; i++) {
        uint32_t j = i;
        while (j && k.b[j - 1][0] > b[i].binding) { memcpy(k.b[j], k.b[j - 1], sizeof k.b[j]); j--; }
        k.b[j][0] = b[i].binding; k.b[j][1] = b[i].descriptorType; k.b[j][2] = b[i].descriptorCount; k.b[j][3] = b[i].stageFlags;
    }
    VkDescriptorSetLayout layout = nvn_hm_get(&cache, &k);
    if (!layout) {
        VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, n, b};
        VKCHK(vkCreateDescriptorSetLayout(V.dev, &li, NULL, &layout));
        void vk_dsl_register(VkDescriptorSetLayout l, const VkDescriptorSetLayoutBinding *b, uint32_t n); vk_dsl_register(layout, b, n);
        nvn_hm_put(&cache, &k, layout);
    }
    return layout;
}
#if defined(DM_OHOS)
// Maleoon 910 (libbishenggpucompiler) segfaults in vkCreateGraphicsPipelines on SPIR-V modules using
// PhysicalStorageBuffer64. In Switch 2 shaders translated by shader_vk.py, PhysicalStorageBuffer64 is only
// used by the dead sparse-storage fallback helpers (dmsh_sparse_storage_load / dmsh_sparse_storage_store),
// which dm/gfx/vk never populates and which always return their fallback value / no-op.
// When no OpConvertUToPtr/OpConvertPtrToU exists outside those helpers, stub them out and switch the
// module back to Logical addressing so Maleoon compiles them cleanly.
#if defined(DM_OHOS)
// Strip SPV_EXT_shader_viewport_index_layer when the device lacks shaderOutputViewportIndex/Layer
// (Maleoon 910 Vulkan 1.2): redirect BuiltIn Layer/ViewportIndex outputs to Private variables.
static void spv_strip_viewport_layer(uint32_t **pw, uint32_t *pnw) {
    uint32_t *w = *pw, nw = *pnw;
    if (nw < 5) return;
    int has_cap = 0;
    uint32_t vps[16], elem[16]; int nv = 0;
    for (uint32_t i = 5; i < nw;) {
        uint32_t n = w[i] >> 16, op = w[i] & 0xffff;
        if (!n || i + n > nw) return;
        if (op == 17 && n == 2 && w[i + 1] == 5254) has_cap = 1;
        else if (op == 71 && n >= 4 && w[i + 2] == 11 && (w[i + 3] == 9 || w[i + 3] == 10)) {
            if (nv < 16) { vps[nv] = w[i + 1]; elem[nv] = 0; nv++; }
        }
        i += n;
    }
    if (!has_cap && !nv) return;
    for (uint32_t i = 5; i < nw;) {
        uint32_t n = w[i] >> 16, op = w[i] & 0xffff;
        if (!n || i + n > nw) break;
        if (op == 59 && n >= 4 && w[i + 3] == 3) {
            for (int k = 0; k < nv; k++) if (vps[k] == w[i + 2]) {
                uint32_t pt = w[i + 1];
                for (uint32_t j = 5; j < nw;) {
                    uint32_t m = w[j] >> 16, sop = w[j] & 0xffff;
                    if (!m || j + m > nw) break;
                    if (sop == 32 && m == 4 && w[j + 1] == pt && w[j + 2] == 3) { elem[k] = w[j + 3]; break; }
                    j += m;
                }
            }
        }
        i += n;
    }
    uint32_t *out = malloc(((size_t)nw + (size_t)nv * 4) * 4);
    if (!out) return;
    memcpy(out, w, 5 * 4);
    uint32_t o = 5, bound = out[3];
    for (uint32_t i = 5; i < nw;) {
        uint32_t n = w[i] >> 16, op = w[i] & 0xffff;
        if (!n || i + n > nw) { while (i < nw) out[o++] = w[i++]; break; }
        if (op == 17 && n == 2 && w[i + 1] == 5254) { i += n; continue; }
        if (op == 10 && n >= 10 && !memcmp(&w[i + 1], "SPV_EXT_shader_viewport_index_layer", 36)) { i += n; continue; }
        if (op == 71 && n >= 4 && w[i + 2] == 11 && (w[i + 3] == 9 || w[i + 3] == 10)) {
            int drop = 0; for (int k = 0; k < nv; k++) if (vps[k] == w[i + 1]) { drop = 1; break; }
            if (drop) { i += n; continue; }
        }
        if (op == 15 && n >= 4 && nv) {
            uint32_t j = 3;
            while (j < n && (w[i + j] & 0xff) && (w[i + j] & 0xff00) && (w[i + j] & 0xff0000) && (w[i + j] & 0xff000000u)) j++;
            if (j < n) j++;
            uint32_t base_o = o;
            for (uint32_t k = 0; k < j && k < n; k++) out[o++] = w[i + k];
            for (uint32_t k = j; k < n; k++) {
                int drop = 0; for (int m = 0; m < nv; m++) if (vps[m] == w[i + k]) { drop = 1; break; }
                if (!drop) out[o++] = w[i + k];
            }
            out[base_o] = ((o - base_o) << 16) | op;
            i += n; continue;
        }
        if (op == 59 && n >= 4 && w[i + 3] == 3) {
            uint32_t el = 0; for (int k = 0; k < nv; k++) if (vps[k] == w[i + 2]) { el = elem[k]; break; }
            if (el) {
                uint32_t nptr = bound++;
                out[o++] = (4u << 16) | 32; out[o++] = nptr; out[o++] = 6; out[o++] = el;
                out[o++] = (4u << 16) | 59; out[o++] = nptr; out[o++] = w[i + 2]; out[o++] = 6;
                i += n; continue;
            }
        }
        for (uint32_t k = 0; k < n; k++) out[o++] = w[i + k];
        i += n;
    }
    out[3] = bound;
    free(w); *pw = out; *pnw = o;
}
#endif

static uint32_t spv_strip_sparse_psb(uint32_t *w, uint32_t nw) {
    int has_psb = 0;
    uint32_t fn_load = 0, fn_store = 0, cur_fn = 0;
    for (uint32_t i = 5; i < nw;) {
        uint32_t n = w[i] >> 16, op = w[i] & 0xffff;
        if (!n || i + n > nw) return nw;
        if (op == 14 && n == 3 && w[i + 1] == 5348) has_psb = 1;   // OpMemoryModel PhysicalStorageBuffer64
        else if (op == 5 && n >= 3) {   // OpName
            const char *nm = (const char *)&w[i + 2];
            size_t max_len = (size_t)(n - 2) * 4;
            if (max_len >= 25 && !strncmp(nm, "dmsh_sparse_storage_load", max_len)) fn_load = w[i + 1];
            else if (max_len >= 26 && !strncmp(nm, "dmsh_sparse_storage_store", max_len)) fn_store = w[i + 1];
        } else if (op == 54 && n >= 3) cur_fn = w[i + 2];
        else if (op == 56) cur_fn = 0;
        else if ((op == 120 || op == 117) && cur_fn != fn_load && cur_fn != fn_store) return nw;   // OpConvertUToPtr / OpConvertPtrToU used elsewhere
        i += n;
    }
    if (!has_psb || (!fn_load && !fn_store)) return nw;
    uint32_t o = 5, pidx = 0, p4 = 0;
    int stub_emitted = 0;
    cur_fn = 0;
    for (uint32_t i = 5; i < nw;) {
        uint32_t n = w[i] >> 16, op = w[i] & 0xffff;
        if (!n || i + n > nw) { while (i < nw) w[o++] = w[i++]; break; }
        if (op == 17 && n == 2 && w[i + 1] == 5347) { i += n; continue; }   // OpCapability PhysicalStorageBufferAddresses
        if (op == 10 && n >= 9 && !memcmp(&w[i + 1], "SPV_KHR_physical_storage_buffer", 31)) { i += n; continue; }
        if (op == 14 && n == 3 && w[i + 1] == 5348) { w[o++] = w[i]; w[o++] = 0; w[o++] = w[i + 2]; i += n; continue; }   // -> Logical
        if (op == 32 && n == 4 && w[i + 2] == 5349) { i += n; continue; }   // OpTypePointer PhysicalStorageBuffer
        if (op == 54 && n >= 3) { cur_fn = w[i + 2]; pidx = 0; p4 = 0; stub_emitted = 0; }
        if (cur_fn && (cur_fn == fn_load || cur_fn == fn_store)) {
            if (op == 54 || op == 55) {
                if (op == 55 && cur_fn == fn_load && n >= 3 && ++pidx == 4) p4 = w[i + 2];
                for (uint32_t k = 0; k < n; k++) w[o++] = w[i++];
                continue;
            }
            if (op == 248 && !stub_emitted && n == 2) {   // first OpLabel
                w[o++] = w[i]; w[o++] = w[i + 1];
                if (cur_fn == fn_load && p4) { w[o++] = (2u << 16) | 254; w[o++] = p4; }   // OpReturnValue p4
                else w[o++] = (1u << 16) | 253;   // OpReturn
                stub_emitted = 1;
                i += n;
                continue;
            }
            if (op == 56) {   // OpFunctionEnd
                w[o++] = w[i];
                cur_fn = 0; stub_emitted = 0; pidx = 0; p4 = 0;
                i += n;
                continue;
            }
            if (stub_emitted) { i += n; continue; }
        }
        for (uint32_t k = 0; k < n; k++) w[o++] = w[i++];
    }
    return o;
}
// NVIDIA Switch FMNMX returns the non-NaN operand when one input is NaN (used by shaders to sanitize NaN
// via clamp(x, 0.0, max) / max(0.0, x)), whereas GLSL.std.450 FMin/FMax/FClamp leave NaN results undefined
// and Maleoon propagates NaN (turning OoT Switch 2's volumetric fog froxel buffer and Pass 3 black).
// Upgrade FMin(37)/FMax(40)/FClamp(43) to IEEE-754 NMin(79)/NMax(80)/NClamp(81) in-place.
static void spv_nminmax(uint32_t *w, uint32_t nw) {
    uint32_t glsl_id = 0;
    for (uint32_t i = 5; i < nw;) {
        uint32_t n = w[i] >> 16, op = w[i] & 0xffff;
        if (!n || i + n > nw) break;
        if (op == 11 && n >= 5 && !memcmp(&w[i + 2], "GLSL.std.450", 13)) glsl_id = w[i + 1];
        else if (op == 12 && n >= 5 && glsl_id && w[i + 3] == glsl_id) {
            if (w[i + 4] == 37) w[i + 4] = 79;        // FMin -> NMin
            else if (w[i + 4] == 40) w[i + 4] = 80;   // FMax -> NMax
            else if (w[i + 4] == 43) w[i + 4] = 81;   // FClamp -> NClamp
        }
        i += n;
    }
}
// Maleoon 910 caps maxComputeWorkGroupInvocations at 512, while OoT Switch 2's SH ambient producer
// (21d9f83e6027c565) declares LocalSize 32x32x1 = 1024 with zero Workgroup shared memory and zero barriers.
// Halve LocalSize.y -> ly/2 and remap WorkgroupId.y -> wg_y >> 1, LocalInvocationId.y -> ((wg_y & 1) * (ly/2)) + loc_y
// while multiplying vkCmdDispatch's y count by 2 (preserving cp_c0's original g_dispatch[1]).
static void spv_halve_cs_local_y(uint32_t **pw, uint32_t *pnw, uint32_t local[3], uint8_t *y_mul_out, uint64_t key) {
    uint32_t max_inv = V.props.limits.maxComputeWorkGroupInvocations;
    if (!max_inv) max_inv = 512;
    if ((uint64_t)local[0] * local[1] * local[2] <= max_inv) return;
    if (local[1] < 2 || (local[1] & 1) || (uint64_t)local[0] * (local[1] / 2) * local[2] > max_inv) return;
    uint32_t *w = *pw; uint32_t nw = *pnw;
    if (nw < 5) return;
    uint32_t u32_ty = 0, i32_ty = 0, ptr_in_u32 = 0, wg_var = 0, loc_var = 0, ls_off = 0, first_fn = 0;
    uint32_t ones[16]; int nones = 0;
    uint32_t wg_y_ptrs[16], loc_y_ptrs[16]; int nwg_p = 0, nloc_p = 0;
    for (uint32_t i = 5; i < nw;) {
        uint32_t n = w[i] >> 16, op = w[i] & 0xffff;
        if (!n || i + n > nw) return;
        if (op == 16 && n == 6 && w[i + 2] == 17) ls_off = i;   // OpExecutionMode LocalSize
        else if (op == 21 && n == 4 && w[i + 2] == 32) { if (w[i + 3] == 0) u32_ty = w[i + 1]; else i32_ty = w[i + 1]; }
        else if (op == 32 && n == 4 && w[i + 2] == 1 && u32_ty && w[i + 3] == u32_ty) ptr_in_u32 = w[i + 1];
        else if (op == 43 && n == 4 && (w[i + 1] == u32_ty || w[i + 1] == i32_ty) && w[i + 3] == 1) { if (nones < 16) ones[nones++] = w[i + 2]; }
        else if (op == 71 && n >= 4 && w[i + 2] == 11) {   // BuiltIn
            if (w[i + 3] == 26) wg_var = w[i + 1];
            else if (w[i + 3] == 27) loc_var = w[i + 1];
            else if (w[i + 3] == 24 || w[i + 3] == 29) return;   // NumWorkgroups / LocalInvocationIndex unsupported
        } else if (op == 59 && n >= 4 && w[i + 3] == 4) return;   // Workgroup shared memory
        else if (op == 224 || op == 225) return;                  // OpControlBarrier / OpMemoryBarrier
        else if (op == 54 && !first_fn) first_fn = i;
        else if (op == 65 && n == 5) {   // OpAccessChain base idx
            int is1 = 0; for (int k = 0; k < nones; k++) if (w[i + 4] == ones[k]) { is1 = 1; break; }
            if (is1) {
                if (wg_var && w[i + 3] == wg_var && nwg_p < 16) wg_y_ptrs[nwg_p++] = w[i + 2];
                else if (loc_var && w[i + 3] == loc_var && nloc_p < 16) loc_y_ptrs[nloc_p++] = w[i + 2];
            }
        } else if (op == 61 && n >= 4 && (w[i + 3] == wg_var || w[i + 3] == loc_var)) return;   // whole-vector BuiltIn load
        i += n;
    }
    if (!ls_off || !u32_ty || !first_fn || !wg_var) return;
    if (w[ls_off + 3] != local[0] || w[ls_off + 4] != local[1] || w[ls_off + 5] != local[2]) return;
    uint32_t half_y = local[1] / 2;
    uint32_t bound = w[3];
    uint32_t cap = nw + 64 + (uint32_t)(nwg_p + nloc_p) * 32;
    uint32_t *out = malloc((size_t)cap * 4);
    if (!out) return;
    memcpy(out, w, 20);
    uint32_t oo = 5;
    int need_ptr = !ptr_in_u32;
    if (need_ptr) ptr_in_u32 = bound++;
    uint32_t c_1 = bound++, c_half = bound++;
    for (uint32_t i = 5; i < nw;) {
        uint32_t n = w[i] >> 16, op = w[i] & 0xffff;
        if (i == first_fn) {
            if (need_ptr) { out[oo++] = (4u << 16) | 32; out[oo++] = ptr_in_u32; out[oo++] = 1; out[oo++] = u32_ty; }
            out[oo++] = (4u << 16) | 43; out[oo++] = u32_ty; out[oo++] = c_1; out[oo++] = 1;
            out[oo++] = (4u << 16) | 43; out[oo++] = u32_ty; out[oo++] = c_half; out[oo++] = half_y;
        }
        if (i == ls_off) {
            for (uint32_t k = 0; k < n; k++) out[oo++] = w[i + k];
            out[oo - 2] = half_y;
            i += n; continue;
        }
        if (op == 61 && n >= 4 && w[i + 1] == u32_ty) {
            int is_wgy = 0, is_locy = 0;
            for (int k = 0; k < nwg_p; k++) if (w[i + 3] == wg_y_ptrs[k]) { is_wgy = 1; break; }
            for (int k = 0; k < nloc_p; k++) if (w[i + 3] == loc_y_ptrs[k]) { is_locy = 1; break; }
            if (is_wgy) {
                uint32_t res = w[i + 2], raw = bound++;
                if (oo + n + 8 > cap) { cap = (oo + n + 64) * 2; out = realloc(out, (size_t)cap * 4); }
                out[oo++] = w[i]; out[oo++] = u32_ty; out[oo++] = raw;
                for (uint32_t k = 3; k < n; k++) out[oo++] = w[i + k];
                out[oo++] = (5u << 16) | 194; out[oo++] = u32_ty; out[oo++] = res; out[oo++] = raw; out[oo++] = c_1;   // raw >> 1
                i += n; continue;
            }
            if (is_locy) {
                uint32_t res = w[i + 2], raw_l = bound++, p_w = bound++, raw_w = bound++, odd = bound++, hi = bound++;
                if (oo + n + 32 > cap) { cap = (oo + n + 64) * 2; out = realloc(out, (size_t)cap * 4); }
                out[oo++] = w[i]; out[oo++] = u32_ty; out[oo++] = raw_l;
                for (uint32_t k = 3; k < n; k++) out[oo++] = w[i + k];
                out[oo++] = (5u << 16) | 65;  out[oo++] = ptr_in_u32; out[oo++] = p_w; out[oo++] = wg_var; out[oo++] = c_1;
                out[oo++] = (4u << 16) | 61;  out[oo++] = u32_ty; out[oo++] = raw_w; out[oo++] = p_w;
                out[oo++] = (5u << 16) | 199; out[oo++] = u32_ty; out[oo++] = odd; out[oo++] = raw_w; out[oo++] = c_1;
                out[oo++] = (5u << 16) | 132; out[oo++] = u32_ty; out[oo++] = hi; out[oo++] = odd; out[oo++] = c_half;
                out[oo++] = (5u << 16) | 128; out[oo++] = u32_ty; out[oo++] = res; out[oo++] = raw_l; out[oo++] = hi;
                i += n; continue;
            }
        }
        if (oo + n > cap) { cap = (oo + n + 64) * 2; out = realloc(out, (size_t)cap * 4); }
        for (uint32_t k = 0; k < n; k++) out[oo++] = w[i + k];
        i += n;
    }
    out[3] = bound;
    free(w);
    *pw = out; *pnw = oo;
    local[1] = half_y;
    if (y_mul_out) *y_mul_out = 2;
    VKLOG("cs local-size halved: %016llx (%ux%ux%u -> %ux%ux%u, dispatch y*2)",
          (unsigned long long)key, local[0], half_y * 2, local[2], local[0], half_y, local[2]);
}
// shader_vk.py's spv_single_lane stubs gl_SubgroupInvocationID to OpCopyObject %uint %uint_0.
// In reduction+CAS compute shaders (e.g. OoT exposure 1bba09ec4bc8ff67 and SH ambient 21d9f83e6027c565),
// the 5-step butterfly already multiplies each lane's value by 32, and a single leader gate in main
// ("if (lane_id != 0) return;") selects 1 of 32 threads to execute the atomic-CAS spin-loops.
// With lane_id == 0 for every thread, all 24,576 threads contend on 4 words (306 ms!) and inflate the sum 32x.
// Restore lane_id = flat_local_id & 31 at main's leader-gate site(s) (1..4 sites; skips 196-site inlined shuffles).
static void spv_fix_single_lane_cas(uint32_t **pw, uint32_t *pnw, const uint32_t local[3], uint64_t key) {
    if ((uint64_t)local[0] * local[1] * local[2] < 32) return;
    uint32_t *w = *pw; uint32_t nw = *pnw;
    if (nw < 5) return;
    uint32_t ep = 0, u32_ty = 0, ptr_in_u32 = 0, loc_var = 0, first_fn = 0, cur_fn = 0;
    uint32_t zeros[16]; int nzeros = 0;
    int has_cas = 0, main_copies = 0;
    for (uint32_t i = 5; i < nw;) {
        uint32_t n = w[i] >> 16, op = w[i] & 0xffff;
        if (!n || i + n > nw) return;
        if (op == 15 && n >= 3 && w[i + 1] == 5) ep = w[i + 2];
        else if (op == 21 && n == 4 && w[i + 2] == 32 && w[i + 3] == 0) u32_ty = w[i + 1];
        else if (op == 32 && n == 4 && w[i + 2] == 1 && u32_ty && w[i + 3] == u32_ty) ptr_in_u32 = w[i + 1];
        else if (op == 43 && n == 4 && u32_ty && w[i + 1] == u32_ty && w[i + 3] == 0) { if (nzeros < 16) zeros[nzeros++] = w[i + 2]; }
        else if (op == 46 && n == 3 && u32_ty && w[i + 1] == u32_ty) { if (nzeros < 16) zeros[nzeros++] = w[i + 2]; }
        else if (op == 71 && n >= 4 && w[i + 2] == 11 && w[i + 3] == 27) loc_var = w[i + 1];
        else if (op == 54 && n >= 3) { if (!first_fn) first_fn = i; cur_fn = w[i + 2]; }
        else if (op == 56) cur_fn = 0;
        else if (op == 230) has_cas = 1;
        else if (op == 83 && n == 4 && cur_fn == ep && u32_ty && w[i + 1] == u32_ty) {
            for (int k = 0; k < nzeros; k++) if (w[i + 3] == zeros[k]) { main_copies++; break; }
        }
        i += n;
    }
    if (!ep || !u32_ty || !loc_var || !first_fn || !has_cas || main_copies < 1 || main_copies > 4) return;
    uint32_t bound = w[3];
    uint32_t cap = nw + 128 + (uint32_t)main_copies * 64;
    uint32_t *out = malloc((size_t)cap * 4);
    if (!out) return;
    memcpy(out, w, 20);
    uint32_t oo = 5;
    int need_ptr = !ptr_in_u32;
    if (need_ptr) ptr_in_u32 = bound++;
    int need_y = (local[0] & 31) != 0;
    int need_z = need_y && (((local[0] * local[1]) & 31) != 0);
    uint32_t c_0 = bound++, c_31 = bound++;
    uint32_t c_1 = need_y ? bound++ : 0, c_lx = need_y ? bound++ : 0;
    uint32_t c_2 = need_z ? bound++ : 0, c_lxy = need_z ? bound++ : 0;
    cur_fn = 0;
    for (uint32_t i = 5; i < nw;) {
        uint32_t n = w[i] >> 16, op = w[i] & 0xffff;
        if (i == first_fn) {
            if (need_ptr) { out[oo++] = (4u << 16) | 32; out[oo++] = ptr_in_u32; out[oo++] = 1; out[oo++] = u32_ty; }
            out[oo++] = (4u << 16) | 43; out[oo++] = u32_ty; out[oo++] = c_0; out[oo++] = 0;
            out[oo++] = (4u << 16) | 43; out[oo++] = u32_ty; out[oo++] = c_31; out[oo++] = 31;
            if (need_y) {
                out[oo++] = (4u << 16) | 43; out[oo++] = u32_ty; out[oo++] = c_1; out[oo++] = 1;
                out[oo++] = (4u << 16) | 43; out[oo++] = u32_ty; out[oo++] = c_lx; out[oo++] = local[0];
            }
            if (need_z) {
                out[oo++] = (4u << 16) | 43; out[oo++] = u32_ty; out[oo++] = c_2; out[oo++] = 2;
                out[oo++] = (4u << 16) | 43; out[oo++] = u32_ty; out[oo++] = c_lxy; out[oo++] = local[0] * local[1];
            }
        }
        if (op == 54 && n >= 3) cur_fn = w[i + 2];
        else if (op == 56) cur_fn = 0;
        if (op == 83 && n == 4 && cur_fn == ep && w[i + 1] == u32_ty) {
            int isz = 0;
            for (int k = 0; k < nzeros; k++) if (w[i + 3] == zeros[k]) { isz = 1; break; }
            if (isz) {
                uint32_t res = w[i + 2];
                if (oo + 64 > cap) { cap = (oo + 128) * 2; out = realloc(out, (size_t)cap * 4); }
                uint32_t p_lx = bound++, v_acc = bound++;
                out[oo++] = (5u << 16) | 65; out[oo++] = ptr_in_u32; out[oo++] = p_lx; out[oo++] = loc_var; out[oo++] = c_0;
                out[oo++] = (4u << 16) | 61; out[oo++] = u32_ty; out[oo++] = v_acc; out[oo++] = p_lx;
                if (need_y) {
                    uint32_t p_ly = bound++, v_ly = bound++, m_ly = bound++, s_xy = bound++;
                    out[oo++] = (5u << 16) | 65;  out[oo++] = ptr_in_u32; out[oo++] = p_ly; out[oo++] = loc_var; out[oo++] = c_1;
                    out[oo++] = (4u << 16) | 61;  out[oo++] = u32_ty; out[oo++] = v_ly; out[oo++] = p_ly;
                    out[oo++] = (5u << 16) | 132; out[oo++] = u32_ty; out[oo++] = m_ly; out[oo++] = v_ly; out[oo++] = c_lx;
                    out[oo++] = (5u << 16) | 128; out[oo++] = u32_ty; out[oo++] = s_xy; out[oo++] = v_acc; out[oo++] = m_ly;
                    v_acc = s_xy;
                }
                if (need_z) {
                    uint32_t p_lz = bound++, v_lz = bound++, m_lz = bound++, s_xyz = bound++;
                    out[oo++] = (5u << 16) | 65;  out[oo++] = ptr_in_u32; out[oo++] = p_lz; out[oo++] = loc_var; out[oo++] = c_2;
                    out[oo++] = (4u << 16) | 61;  out[oo++] = u32_ty; out[oo++] = v_lz; out[oo++] = p_lz;
                    out[oo++] = (5u << 16) | 132; out[oo++] = u32_ty; out[oo++] = m_lz; out[oo++] = v_lz; out[oo++] = c_lxy;
                    out[oo++] = (5u << 16) | 128; out[oo++] = u32_ty; out[oo++] = s_xyz; out[oo++] = v_acc; out[oo++] = m_lz;
                    v_acc = s_xyz;
                }
                out[oo++] = (5u << 16) | 199; out[oo++] = u32_ty; out[oo++] = res; out[oo++] = v_acc; out[oo++] = c_31;
                i += n; continue;
            }
        }
        if (oo + n > cap) { cap = (oo + n + 64) * 2; out = realloc(out, (size_t)cap * 4); }
        for (uint32_t k = 0; k < n; k++) out[oo++] = w[i + k];
        i += n;
    }
    out[3] = bound;
    free(w);
    *pw = out; *pnw = oo;
    VKLOG("cs single-lane CAS gate fixed: %016llx (%ux%ux%u, %d site(s))",
          (unsigned long long)key, local[0], local[1], local[2], main_copies);
}
// dmsh_xlate (Program.cs) does not implement QueryHostStorageBufferOffsetAlignment, so translated SPIR-V
// indexes bounded SSBOs from byte 0 of the bound descriptor. On Maleoon 910 (minStorageBufferOffsetAlignment = 256),
// storage buffers whose pool offset is not 256-byte aligned must be bound at `off - off % 256`, with the word lead
// `before = (off % 256) >> 2` passed in bank 27 (cp_c27). The translator already computes `sum = idx_u + before`
// right before `ok = sum < total; sel = ok ? idx : 0; ptr = &sbuf[sel]`. Redirect `sel` to `ok ? int(sum) : 0`
// so every read, write, and atomic CAS lands on the exact guest address `a + idx*4` with zero scratch copies.
static void spv_sbuf_lead_offset(uint32_t **pw, uint32_t *pnw, const dmsv_bind *binds, int nbind) {
    uint32_t sb_binds[64]; int nsb = 0;
    for (int i = 0; i < nbind && nsb < 64; i++) {
        const dmsv_bind *b = &binds[i];
        if (b->kind == RK_SBUF || b->kind == RK_UBO_PTR || (b->kind == RK_SBUF_UBO && b->reg != 252))
            sb_binds[nsb++] = b->binding;
    }
    if (!nsb) return;
    uint32_t *w = *pw; uint32_t nw = *pnw;
    if (nw < 5) return;
    uint32_t u32_ty = 0, i32_ty = 0, sbuf_vars[64]; int nsv = 0;
    for (uint32_t i = 5; i < nw;) {
        uint32_t n = w[i] >> 16, op = w[i] & 0xffff;
        if (!n || i + n > nw) return;
        if (op == 21 && n == 4 && w[i + 2] == 32) { if (w[i + 3] == 0) u32_ty = w[i + 1]; else i32_ty = w[i + 1]; }
        else if (op == 71 && n >= 4 && w[i + 2] == 33) {   // OpDecorate %var Binding %num
            for (int k = 0; k < nsb; k++) if (w[i + 3] == sb_binds[k]) { if (nsv < 64) sbuf_vars[nsv++] = w[i + 1]; break; }
        }
        i += n;
    }
    if (!u32_ty || !i32_ty || !nsv) return;
    uint32_t sites = 0, prev2 = 0, prev1 = 0;
    for (uint32_t i = 5; i < nw;) {
        uint32_t n = w[i] >> 16, op = w[i] & 0xffff;
        if (!n || i + n > nw) return;
        if (op == 169 && n == 6 && w[i + 1] == i32_ty && prev1 && prev2 && i + n < nw) {
            uint32_t nxt = i + n, nn = w[nxt] >> 16, nop = w[nxt] & 0xffff;
            if (nop == 65 && nn == 6 && w[nxt + 5] == w[i + 2]) {
                int match_v = 0; for (int k = 0; k < nsv; k++) if (w[nxt + 3] == sbuf_vars[k]) { match_v = 1; break; }
                if (match_v && (w[prev1] & 0xffff) == 176 && (w[prev1] >> 16) == 5 && w[prev1 + 2] == w[i + 3] &&
                    (w[prev2] & 0xffff) == 128 && (w[prev2] >> 16) == 5 && w[prev2 + 1] == u32_ty && w[prev2 + 2] == w[prev1 + 3])
                    sites++;
            }
        }
        prev2 = prev1; prev1 = i; i += n;
    }
    if (!sites) return;
    uint32_t bound = w[3], cap = nw + sites * 4 + 16;
    uint32_t *out = malloc((size_t)cap * 4);
    if (!out) return;
    memcpy(out, w, 20);
    uint32_t oo = 5; prev2 = 0; prev1 = 0;
    for (uint32_t i = 5; i < nw;) {
        uint32_t n = w[i] >> 16, op = w[i] & 0xffff;
        if (op == 169 && n == 6 && w[i + 1] == i32_ty && prev1 && prev2 && i + n < nw) {
            uint32_t nxt = i + n, nn = w[nxt] >> 16, nop = w[nxt] & 0xffff;
            if (nop == 65 && nn == 6 && w[nxt + 5] == w[i + 2]) {
                int match_v = 0; for (int k = 0; k < nsv; k++) if (w[nxt + 3] == sbuf_vars[k]) { match_v = 1; break; }
                if (match_v && (w[prev1] & 0xffff) == 176 && (w[prev1] >> 16) == 5 && w[prev1 + 2] == w[i + 3] &&
                    (w[prev2] & 0xffff) == 128 && (w[prev2] >> 16) == 5 && w[prev2 + 1] == u32_ty && w[prev2 + 2] == w[prev1 + 3]) {
                    uint32_t sum_u = w[prev2 + 2], sum_i = bound++;
                    out[oo++] = (4u << 16) | 124; out[oo++] = i32_ty; out[oo++] = sum_i; out[oo++] = sum_u;   // OpBitcast %int %sum
                    out[oo++] = w[i]; out[oo++] = i32_ty; out[oo++] = w[i + 2]; out[oo++] = w[i + 3]; out[oo++] = sum_i; out[oo++] = w[i + 5];
                    prev2 = prev1; prev1 = i; i += n; continue;
                }
            }
        }
        for (uint32_t k = 0; k < n; k++) out[oo++] = w[i + k];
        prev2 = prev1; prev1 = i; i += n;
    }
    out[3] = bound;
    free(w);
    *pw = out; *pnw = oo;
}
// Compute exact bitmask of SSBO binding indices (0..63) actually written by OpStore / OpAtomic* in SPIR-V.
// Avoids false vk_gpu_wrote copy-back of read-only compute SSBOs (also repairs bundles built with shader_vk.py's old flags&2 bug).
static uint64_t spv_sbuf_write_mask(const uint32_t *w, uint32_t nw, const dmsv_bind *binds, int nbind) {
    if (nw < 5 || !binds || !nbind) return 0;
    uint32_t bound = w[3];
    if (!bound || bound > (1u << 22)) return ~0ull;
    int8_t *owner = malloc(bound);
    if (!owner) return ~0ull;
    memset(owner, -1, bound);
    int nsb = 0;
    for (uint32_t i = 5; i < nw;) {
        uint32_t n = w[i] >> 16, op = w[i] & 0xffff;
        if (!n || i + n > nw) break;
        if (op == 54) break;
        if (op == 71 && n >= 4 && w[i + 2] == 33 && w[i + 1] < bound) {   // OpDecorate %var Binding %num
            uint32_t vid = w[i + 1], bnum = w[i + 3];
            for (int k = 0; k < nbind && k < 64; k++) {
                const dmsv_bind *b = &binds[k];
                if (b->binding == bnum && (b->kind == RK_SBUF || b->kind == RK_UBO_PTR || b->kind == RK_SBUF_UBO)) {
                    owner[vid] = (int8_t)k; nsb++; break;
                }
            }
        }
        i += n;
    }
    if (!nsb) { free(owner); return 0; }
    uint64_t mask = 0;
    for (int pass = 0; pass < 2; pass++) {
        for (uint32_t i = 5; i < nw;) {
            uint32_t n = w[i] >> 16, op = w[i] & 0xffff;
            if (!n || i + n > nw) break;
            if ((op == 65 || op == 66 || op == 83 || op == 124) && n >= 4) {   // AccessChain / InBoundsAccessChain / CopyObject / Bitcast
                uint32_t res = w[i + 2], src = w[i + 3];
                if (src < bound && owner[src] >= 0 && res < bound) owner[res] = owner[src];
            } else if ((op == 62 || op == 228) && n >= 2) {   // OpStore / OpAtomicStore: w[i+1] = Pointer
                uint32_t ptr = w[i + 1];
                if (ptr < bound && owner[ptr] >= 0) mask |= 1ull << (unsigned)owner[ptr];
            } else if (((op >= 229 && op <= 242) || (op >= 6035 && op <= 6037)) && n >= 4) {   // OpAtomic* with result: w[i+3] = Pointer
                uint32_t ptr = w[i + 3];
                if (ptr < bound && owner[ptr] >= 0) mask |= 1ull << (unsigned)owner[ptr];
            } else if (op == 57 && n > 4) {   // OpFunctionCall: conservatively mark any SSBO pointer arg
                for (uint32_t a = 4; a < n; a++) {
                    uint32_t aid = w[i + a];
                    if (aid < bound && owner[aid] >= 0) mask |= 1ull << (unsigned)owner[aid];
                }
            }
            i += n;
        }
    }
    free(owner);
    return mask;
}
#endif
vkshader_t *vk_shader_cached(uint64_t key, int stage) {
    struct { uint64_t key; uint64_t stage; } hk = {key, (uint64_t)stage};
    pthread_mutex_lock(&g_sh_mu);
    vkshader_t *s = nvn_hm_get(&g_shaders, &hk);
    pthread_mutex_unlock(&g_sh_mu);
    return (s && s != (void *)1) ? s : NULL;
}
vkshader_t *vk_shader(uint64_t key, int stage) {
    bundle_auto();
    struct { uint64_t key; uint64_t stage; } hk = {key, (uint64_t)stage};
    pthread_mutex_lock(&g_sh_mu);
    vkshader_t *s = nvn_hm_get(&g_shaders, &hk);
    if (s) { pthread_mutex_unlock(&g_sh_mu); return s == (void *)1 ? NULL : s; }
    const uint8_t *base = NULL;
    const bent *e = find(key, &base);
    if (!e) { nvn_hm_put(&g_shaders, &hk, (void *)1); pthread_mutex_unlock(&g_sh_mu);
              static int n; if (n++ < 16) VKLOG("[RED] shader %016llx (stage %d) is not in the bundle", (unsigned long long)key, stage); return NULL; }
    s = calloc(1, sizeof *s); s->key = key; s->stage = stage; s->set = set_of(stage);
#if defined(DM_OHOS)
    s->pool_set = -1;
#endif
    // reflection
    const uint8_t *r = base + e->refl_off; uint32_t hdr[5]; memcpy(hdr, r, 20);
    s->nbind = (int)hdr[0]; s->c1_len = hdr[1]; memcpy(s->local, hdr + 2, 12);
    s->b = (const dmsv_bind *)(r + 20); s->c1 = r + 20 + 20 * s->nbind;
#if defined(DM_OHOS)
    // Move bindless descriptor arrays (RK_TEX_POOL / RK_IMG_POOL / RK_SAMP_POOL) + seen_binding into a dedicated
    // per-stage descriptor set (3=VS, 4=FS, 1=CS) so per-draw UBO/SSBO/RK_TEX changes never re-write 17,408 pool
    // descriptors in vkUpdateDescriptorSets (~708 ms/frame saved on Maleoon 910 in OoT Kokiri Forest).
    static int split_pool_on = -1;
    if (split_pool_on < 0) { const char *ep = getenv("DM_VK_SPLIT_POOL"); split_pool_on = !(ep && !atoi(ep)); }
    if (split_pool_on && V.has_desc_idx && V.props.limits.maxBoundDescriptorSets >= 5) {
        int has_pb = 0;
        for (int i = 0; i < s->nbind; i++) {
            uint8_t k = s->b[i].kind;
            if (k == RK_TEX_POOL || k == RK_IMG_POOL || k == RK_SAMP_POOL) { has_pb = 1; break; }
        }
        if (has_pb) {
            if (stage == 5) s->pool_set = 1;
            else if (stage == 0) s->pool_set = 3;
            else if (stage == 1) s->pool_set = 4;
        }
    }
#endif
    // SPIR-V with the stage's set
    uint32_t nw = e->spv_len / 4; uint32_t *w = malloc(e->spv_len); memcpy(w, base + e->spv_off, e->spv_len);
    int f64_used = 0; uint32_t xb = 4;
    for (uint32_t i = 5; i < nw;) { uint32_t n = w[i] >> 16, op = w[i] & 0xffff; if (!n) break; if (op == 71 && n >= 4 && w[i + 2] == 34) w[i + 3] = (uint32_t)s->set;   // OpDecorate DescriptorSet
        if (op == 22 && n == 3 && w[i + 2] == 64) f64_used = 1;   // OpTypeFloat 64
        if (op == 16 && n >= 3 && w[i + 2] == 11) s->xfb = 1;     // OpExecutionMode Xfb: a vertex shader that captures transform feedback (shader_vk.py xfb_layout)
        if (op == 16 && n >= 3 && (w[i + 2] == 12 || w[i + 2] == 14 || w[i + 2] == 15)) s->depth_repl = 1;   // OpExecutionMode DepthReplacing / DepthGreater / DepthLess
        // each buffer's stride: the translator decorates an output XfbBuffer b, then XfbStride s (OpDecorate, or OpMemberDecorate for gl_Position's block)
        { uint32_t d = op == 71 && n >= 4 ? w[i + 2] : op == 72 && n >= 5 ? w[i + 3] : 0, v = op == 71 ? w[i + 3] : op == 72 && n >= 5 ? w[i + 4] : 0;
          if (d == 36) xb = v; else if (d == 37 && xb < 4) s->xfb_stride[xb] = v; }
        i += n; }
    // without VK_EXT_transform_feedback the capture declarations would make the module invalid: they are dropped (the capture's draws then write nothing, as before)
    if (s->xfb && !V.has_xfb) { uint32_t o = 5;
        for (uint32_t i = 5; i < nw;) { uint32_t n = w[i] >> 16, op = w[i] & 0xffff; if (!n || i + n > nw) { while (i < nw) w[o++] = w[i++]; break; }
            int drop = (op == 17 && n == 2 && w[i + 1] == 53) || (op == 16 && n >= 3 && w[i + 2] == 11) ||   // OpCapability TransformFeedback, OpExecutionMode Xfb
                       (op == 71 && n >= 3 && (w[i + 2] == 36 || w[i + 2] == 37)) || (op == 72 && n >= 4 && (w[i + 3] == 36 || w[i + 3] == 37));   // XfbBuffer / XfbStride
            if (drop) i += n; else for (uint32_t k = 0; k < n; k++) w[o++] = w[i++]; }
        nw = o; s->xfb = 0; VKRED_ONCE(90, "the device has no transform feedback: shaders that capture it run without"); }
    // the translator declares Float64 in every shader; the device has shaderFloat64 off (Adreno has none), which makes the declaration invalid: when the
    // shader has no 64-bit float type it becomes a second Shader declaration
    if (!f64_used) for (uint32_t i = 5; i < nw;) { uint32_t n = w[i] >> 16, op = w[i] & 0xffff; if (!n || op != 17) break; if (n == 2 && w[i + 1] == 10) w[i + 1] = 1; i += n; }
    // the translator declares fragment shader interlock in every pixel shader; the device has no VK_EXT_fragment_shader_interlock: when the shader uses no
    // interlock instruction, its OpCapability and OpExtension are dropped
    { int used = 0; for (uint32_t i = 5; i < nw;) { uint32_t n = w[i] >> 16, op = w[i] & 0xffff; if (!n) break; if (op == 5364 || op == 5365) used = 1; i += n; }   // OpBegin/EndInvocationInterlockEXT
      if (!used) { uint32_t o = 5;
        for (uint32_t i = 5; i < nw;) { uint32_t n = w[i] >> 16, op = w[i] & 0xffff; if (!n || i + n > nw) { while (i < nw) w[o++] = w[i++]; break; }
            int drop = (op == 17 && n == 2 && (w[i + 1] == 5378 || w[i + 1] == 5363 || w[i + 1] == 5372)) ||   // FragmentShader{Pixel,Sample,ShadingRate}InterlockEXT
                       (op == 10 && !memcmp(&w[i + 1], "SPV_EXT_fragment_shader_interlock", 33));
            if (drop) i += n; else for (uint32_t k = 0; k < n; k++) w[o++] = w[i++]; }
        nw = o; } }
#if defined(DM_OHOS)
    nw = spv_strip_sparse_psb(w, nw);
    if (!V.has_int64) spv_lower_int64(&w, &nw);
    if (!V.has_viewport_index && stage != 1 && stage != 5) spv_strip_viewport_layer(&w, &nw);
    spv_nminmax(w, nw);
    if (stage == 5) {
        spv_halve_cs_local_y(&w, &nw, s->local, &s->y_mul, key);
        spv_fix_single_lane_cas(&w, &nw, s->local, key);
    }
    spv_sbuf_lead_offset(&w, &nw, s->b, s->nbind);
    s->sb_rw_mask = spv_sbuf_write_mask(w, nw, s->b, s->nbind);
#endif
    if (stage == 0) { uint32_t n2 = 0, *w2 = spv_vs_init(w, nw, &n2); if (w2) { free(w); w = w2; nw = n2; } }
    spv_hoist_array_len_consts(w, nw);
#if defined(DM_OHOS)
    if (s->pool_set >= 0) {
        uint32_t pvids[64]; int npv = 0;
        for (uint32_t i = 5; i < nw;) {
            uint32_t n = w[i] >> 16, op = w[i] & 0xffff; if (!n || op == 54) break;
            if (op == 71 && n >= 4 && w[i + 2] == 33) {
                uint32_t bnum = w[i + 3];
                for (int j = 0; j < s->nbind; j++) {
                    uint8_t k = s->b[j].kind;
                    if (s->b[j].binding == bnum && (k == RK_TEX_POOL || k == RK_IMG_POOL || k == RK_SAMP_POOL)) {
                        if (npv < 64) pvids[npv++] = w[i + 1];
                        break;
                    }
                }
            }
            i += n;
        }
        for (uint32_t i = 5; i < nw;) {
            uint32_t n = w[i] >> 16, op = w[i] & 0xffff; if (!n || op == 54) break;
            if (op == 71 && n >= 4 && w[i + 2] == 34) {
                for (int j = 0; j < npv; j++) if (pvids[j] == w[i + 1]) { w[i + 3] = (uint32_t)s->pool_set; break; }
            }
            i += n;
        }
    }
    spv_shrink_pool_arrays(&w, &nw, s->b, s->nbind, stage, (uint32_t)(s->pool_set >= 0 ? s->pool_set : s->set), &s->seen_binding, &s->has_seen);
#else
    spv_shrink_pool_arrays(&w, &nw, s->b, s->nbind, stage, (uint32_t)s->set, NULL, NULL);
#endif
    spv_io_locs(w, nw, &s->in_locs, &s->out_locs);
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, (size_t)nw * 4, w};
    VkResult vr = vkCreateShaderModule(V.dev, &ci, NULL, &s->mod); s->spv = w; s->nspv = nw;
    if (vr) { VKLOG("[RED] shader %016llx: vkCreateShaderModule %d", (unsigned long long)key, vr); free(w); free(s); nvn_hm_put(&g_shaders, &hk, (void *)1); pthread_mutex_unlock(&g_sh_mu); return NULL; }
    // descriptor set layout: one entry per binding
    // The game's constant buffers and the driver segment are dynamic uniform buffers: their offset is given when the set is bound, so a set matches any draw's
    // with the same buffers (Unity updates a constant buffer before nearly every draw, and each update is a shadow at a new offset: NEO made a new set for
    // 94% of its draws, 5 ms a frame). Up to half the device's limit per stage, as the vertex and fragment sets share a pipeline layout. DM_VK_DYN_UBO=0: none.
    static int dyn_on = -1; if (dyn_on < 0) { const char *e = getenv("DM_VK_DYN_UBO"); dyn_on = !(e && !atoi(e)); }
    uint32_t dynmax = dyn_on ? V.props.limits.maxDescriptorSetUniformBuffersDynamic / 2 : 0;
#if defined(DM_OHOS)
    static int dyn_sb_on = -1; if (dyn_sb_on < 0) { const char *e = getenv("DM_VK_DYN_SSBO"); dyn_sb_on = !(e && !atoi(e)); }
    uint32_t dyn_sb_max = (dyn_on && dyn_sb_on) ? V.props.limits.maxDescriptorSetStorageBuffersDynamic / 2 : 0;
    uint32_t ndyn_ubo = 0, ndyn_sb = 0;
    VkDescriptorSetLayoutBinding plb[64]; uint32_t pnl = 0;
#endif
    VkDescriptorSetLayoutBinding lb[96]; uint32_t nl = 0;
    for (int i = 0; i < s->nbind && nl < 96; i++) {
        const dmsv_bind *b = &s->b[i];
        int is_pool = (b->kind == RK_TEX_POOL || b->kind == RK_IMG_POOL || b->kind == RK_SAMP_POOL);
        uint32_t cnt = is_pool ? vk_pool_cap(b->kind, b->count) : (b->count ? b->count : 32);
#if defined(DM_OHOS)
        if (s->pool_set >= 0 && is_pool) {
            if (pnl < 64) plb[pnl++] = (VkDescriptorSetLayoutBinding){b->binding, desc_type(b->desc), cnt, stage_flag(stage), NULL};
            continue;
        }
        int dyn = 0;
        if (b->desc == RD_UBO && (b->kind == RK_CBUF || b->kind == RK_DRV) && b->count == 1 && ndyn_ubo < dynmax) {
            dyn = 1; ndyn_ubo++;
        } else if (b->desc == RD_SSBO && (b->kind == RK_SBUF || b->kind == RK_UBO_PTR) && b->count == 1 && ndyn_sb < dyn_sb_max) {
            dyn = 2; ndyn_sb++;
        }
        s->dyn[i] = (uint8_t)dyn; if (dyn) s->ndyn++;
        VkDescriptorType dt = dyn == 1 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC :
                              dyn == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC : desc_type(b->desc);
        lb[nl++] = (VkDescriptorSetLayoutBinding){b->binding, dt, cnt, stage_flag(stage), NULL};
#else
        int dyn = b->desc == RD_UBO && (b->kind == RK_CBUF || b->kind == RK_DRV) && b->count == 1 && (uint32_t)s->ndyn < dynmax;
        s->dyn[i] = (uint8_t)dyn; s->ndyn += dyn;
        lb[nl++] = (VkDescriptorSetLayoutBinding){b->binding, dyn ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC : desc_type(b->desc), cnt, stage_flag(stage), NULL};
#endif
    }
#if defined(DM_OHOS)
    if (s->has_seen) {
        if (s->pool_set >= 0) {
            if (pnl < 64) plb[pnl++] = (VkDescriptorSetLayoutBinding){s->seen_binding, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, stage_flag(stage), NULL};
        } else if (nl < 96) {
            lb[nl++] = (VkDescriptorSetLayoutBinding){s->seen_binding, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, stage_flag(stage), NULL};
        }
    }
    if (s->pool_set >= 0) {
        s->pool_dsl = shader_layout(plb, pnl);
        uint64_t ps = 0xcbf29ce484222325ull;
        ps = (ps ^ (uint64_t)(uintptr_t)s->pool_dsl) * 1099511628211ull;
        ps = (ps ^ ((uint64_t)s->has_seen << 16 | s->seen_binding)) * 1099511628211ull;
        for (int i = 0; i < s->nbind; i++) {
            const dmsv_bind *b = &s->b[i];
            if (b->kind != RK_TEX_POOL && b->kind != RK_IMG_POOL && b->kind != RK_SAMP_POOL) continue;
            uint64_t v = ((uint64_t)b->binding << 32) | ((uint64_t)b->kind << 24) | ((uint64_t)b->dim << 16) | ((uint64_t)b->flags << 8) | (uint64_t)(b->count & 0xff);
            ps = (ps ^ v) * 1099511628211ull;
        }
        s->pool_sig = ps ? ps : 1;
    }
#endif
    s->dsl = shader_layout(lb, nl);
    nvn_hm_put(&g_shaders, &hk, s);
    pthread_mutex_unlock(&g_sh_mu);
    return s;
}
// Integer texels. Maxwell's texture instructions return the texel's 32-bit words as they are, and the shader decides what they mean; the translator declares
// every sampled image as float, which matches only float views. A view of an integer format, or the stencil of a depth-stencil texture (DepthStencilMode
// STENCIL), must be read through a uint / int image in Vulkan, and Adreno converts the value otherwise. Xenoblade Chronicles 3 tags each pixel's material
// for its lighting from the stencil's bit 3 (shader 094f4afb9c876459 tests the raw word & 8): read as float, every tag was 0 and the lit scene was black.
// A variant of the module retypes those bindings' images to uint / int and bitcasts each texel read back to float, which gives the shader the raw words.
typedef struct { const uint32_t *w; uint32_t fn, bound, *at, *nt, nnt; struct { uint32_t old, kind, id; } map[64]; int nmap; } spvi;
static uint32_t spvi_find(const uint32_t *a, uint32_t lo, uint32_t hi, uint32_t op, const uint32_t *ops, uint32_t nops) {   // a declaration op with these operands (after the result id)
    for (uint32_t j = lo; j < hi;) { uint32_t m = a[j] >> 16; if (!m) break; if ((a[j] & 0xffff) == op && m == nops + 2 && !memcmp(&a[j + 2], ops, nops * 4)) return a[j + 1]; j += m; }
    return 0;
}
static uint32_t spvi_decl(spvi *c, uint32_t op, const uint32_t *ops, uint32_t nops, int reuse) {   // an existing declaration, or a new one
    uint32_t id = reuse ? spvi_find(c->w, 5, c->fn, op, ops, nops) : 0; if (!id && reuse) id = spvi_find(c->nt, 0, c->nnt, op, ops, nops);
    if (id || c->nnt + nops + 2 > 4096) return id;
    id = c->bound++; c->nt[c->nnt++] = (nops + 2) << 16 | op; c->nt[c->nnt++] = id; memcpy(&c->nt[c->nnt], ops, nops * 4); c->nnt += nops; return id;
}
static uint32_t spvi_scalar(spvi *c, uint32_t k) { uint32_t o[2] = {32, k - 1}; return spvi_decl(c, 21, o, 2, 1); }   // OpTypeInt 32, unsigned (kind 1) / signed (2)
static uint32_t spvi_const(spvi *c, uint32_t type, uint32_t literal) {   // OpConstant has result type, result id, literal (unlike OpType*)
    for (uint32_t i = 5; i < c->fn;) { uint32_t n = c->w[i] >> 16; if (!n) break; if ((c->w[i] & 0xffff) == 43 && n == 4 && c->w[i + 1] == type && c->w[i + 3] == literal) return c->w[i + 2]; i += n; }
    for (uint32_t i = 0; i < c->nnt;) { uint32_t n = c->nt[i] >> 16; if ((c->nt[i] & 0xffff) == 43 && n == 4 && c->nt[i + 1] == type && c->nt[i + 3] == literal) return c->nt[i + 2]; i += n; }
    if (c->nnt + 4 > 4096) return 0; uint32_t id = c->bound++;
    c->nt[c->nnt++] = 4u << 16 | 43; c->nt[c->nnt++] = type; c->nt[c->nnt++] = id; c->nt[c->nnt++] = literal; return id;
}
static uint32_t spvi_vec4(spvi *c, uint32_t k) { uint32_t o[2] = {spvi_scalar(c, k), 4}; return spvi_decl(c, 23, o, 2, 1); }
// the type for old with its image's sampled type made uint / int: images, sampled images, arrays of them, pointers to those
static uint32_t spvi_type(spvi *c, uint32_t old, uint32_t k) {
    for (int j = 0; j < c->nmap; j++) if (c->map[j].old == old && c->map[j].kind == k) return c->map[j].id;
    uint32_t i = old < c->bound ? c->at[old] : 0; if (!i) return 0;
    uint32_t n = c->w[i] >> 16, op = c->w[i] & 0xffff, d[12]; if (n > 12 || n < 3) return 0; memcpy(d, &c->w[i + 2], (n - 2) * 4);
    if (op == 25) d[0] = spvi_scalar(c, k);                                                                          // OpTypeImage: the sampled type
    else if (op == 27 || op == 28 || op == 29) { if (!(d[0] = spvi_type(c, d[0], k))) return 0; }                  // OpTypeSampledImage, OpTypeArray, OpTypeRuntimeArray
    else if (op == 32 && n == 4) { if (!(d[1] = spvi_type(c, d[1], k))) return 0; }                                // OpTypePointer
    else return 0;
    uint32_t id = spvi_decl(c, op, d, n - 2, op != 28 && op != 29); if (!id) return 0;
    if (c->nmap < 64) c->map[c->nmap++] = (typeof(c->map[0])){old, k, id};
    return id;
}
static uint32_t *spv_int_images(const uint32_t *w, uint32_t nw, const uint16_t *bind, const uint8_t *kind, int nb, uint32_t *onw) {
    spvi c = {.w = w, .fn = nw, .bound = w[3]};
    for (uint32_t i = 5; i < nw;) { uint32_t n = w[i] >> 16; if (!n) return NULL; if ((w[i] & 0xffff) == 54) { c.fn = i; break; } i += n; }   // the first OpFunction
    uint32_t base = c.bound; c.at = calloc(base, sizeof *c.at); c.nt = malloc(4096 * 4);
    uint8_t *taint = calloc(base, 1);   // ids that are (pointers to) the retyped images: their kind
    for (uint32_t i = 5; i < c.fn;) { uint32_t n = w[i] >> 16, op = w[i] & 0xffff;
        if (op >= 19 && op <= 39 && w[i + 1] < base) c.at[w[i + 1]] = i;   // OpType*
        if (op == 71 && n >= 4 && w[i + 2] == 33) for (int k = 0; k < nb; k++) if (w[i + 3] == bind[k] && w[i + 1] < base) taint[w[i + 1]] = kind[k];   // OpDecorate Binding
        i += n; }
    // the functions, rewritten apart: every new type they need is known before the declarations are written
    uint32_t *fb = malloc(((size_t)(nw - c.fn) * 2 + 16) * 4), nf = 0, *mv = malloc(1024 * 4), nmv = 0; int ok = 1;
    for (uint32_t i = 5; i < c.fn && ok;) { uint32_t n = w[i] >> 16;   // the retyped variables, with their new pointer types
        if ((w[i] & 0xffff) == 59 && w[i + 2] < base && taint[w[i + 2]]) { uint32_t t = spvi_type(&c, w[i + 1], taint[w[i + 2]]); if (!t || nmv + n > 1024) ok = 0; else { memcpy(&mv[nmv], &w[i], n * 4); mv[nmv + 1] = t; nmv += n; } }
        i += n; }
    for (uint32_t i = c.fn; i < nw && ok;) { uint32_t n = w[i] >> 16, op = w[i] & 0xffff; if (!n) { ok = 0; break; }
        uint32_t *x = &fb[nf]; memcpy(x, &w[i], n * 4); nf += n;
        uint32_t src = n >= 4 ? w[i + 3] : 0, k = src && src < base ? taint[src] : 0;
        if (k && (op == 61 || op == 65 || op == 66 || op == 83 || op == 100 || op == 86)) {   // Load, AccessChain, InBoundsAccessChain, CopyObject, Image, SampledImage
            uint32_t t = spvi_type(&c, x[1], k); if (!t) { ok = 0; break; } x[1] = t; if (x[2] < base) taint[x[2]] = (uint8_t)k;
        } else if (k && (op == 87 || op == 88 || op == 91 || op == 92 || op == 95 || op == 96)) {   // Sample{Implicit,Explicit}Lod, SampleProj*, Fetch, Gather: a vec4 of the integer type, bitcast back
            uint32_t ft = x[1], r = x[2], r2 = c.bound++; x[1] = spvi_vec4(&c, k); x[2] = r2;
            fb[nf++] = 4u << 16 | 124; fb[nf++] = ft; fb[nf++] = r; fb[nf++] = r2;   // OpBitcast
        }
        i += n; }
    uint32_t *o = NULL, no = 5;
    if (ok && c.nnt < 4096) {
        o = malloc(((size_t)c.fn + c.nnt + nmv + nf + 8) * 4); memcpy(o, w, 20); o[3] = c.bound;
        for (uint32_t i = 5; i < c.fn;) { uint32_t n = w[i] >> 16; if (!((w[i] & 0xffff) == 59 && w[i + 2] < base && taint[w[i + 2]])) { memcpy(&o[no], &w[i], n * 4); no += n; } i += n; }
        memcpy(&o[no], c.nt, c.nnt * 4); no += c.nnt; memcpy(&o[no], mv, nmv * 4); no += nmv; memcpy(&o[no], fb, nf * 4); no += nf;
        *onw = no;
    }
    free(c.at); free(c.nt); free(taint); free(fb); free(mv);
    return o;
}
// A variant of a fragment shader that writes gl_FragDepth = gl_FragCoord.z before each return of its entry point (DepthReplacing): the same depth, tested after the
// shader instead of by Adreno's early culling (gfx_vk_exec.c fdz says when). NULL when the shader writes its depth already or the module is not as expected
static uint32_t *spv_frag_depth(const uint32_t *w, uint32_t nw, int quant16, uint32_t *onw) {
    spvi c = {.w = w, .fn = nw, .bound = w[3]};
    uint32_t ep = 0, epfn = 0, firsttype = 0, firstvar = 0, coord = 0, c2 = 0;
    for (uint32_t i = 5; i < nw;) { uint32_t n = w[i] >> 16, op = w[i] & 0xffff; if (!n || i + n > nw) return NULL;
        if (op == 15) { if (ep || n < 3 || w[i + 1] != 4) return NULL; ep = i; epfn = w[i + 2]; }   // one entry point, a Fragment one
        if (op == 71 && n >= 4 && w[i + 2] == 11 && w[i + 3] == 22) return NULL;   // BuiltIn FragDepth: written already
        if (op == 71 && n >= 4 && w[i + 2] == 11 && w[i + 3] == 15) coord = w[i + 1];   // BuiltIn FragCoord
        if (!firsttype && ((op >= 19 && op <= 39) || (op >= 41 && op <= 52) || op == 59)) firsttype = i;   // the first type, constant or variable: the annotations end here
        if (!firstvar && op == 59) firstvar = i;
        if (op == 54) { c.fn = i; break; }   // the first OpFunction
        i += n; }
    if (!ep || !firsttype || c.fn == nw) return NULL;
    c.nt = malloc(4096 * 4);
    uint32_t o32[1] = {32}; uint32_t f32 = spvi_decl(&c, 22, o32, 1, 1), i32 = spvi_scalar(&c, 2);
    uint32_t ov4[2] = {f32, 4}; uint32_t v4 = spvi_decl(&c, 23, ov4, 2, 1);
    uint32_t op1[2] = {1, v4}, op2[2] = {1, f32}, op3[2] = {3, f32}; uint32_t pin4 = spvi_decl(&c, 32, op1, 2, 1), pinf = spvi_decl(&c, 32, op2, 2, 1), poutf = spvi_decl(&c, 32, op3, 2, 1);
    if (!f32 || !i32 || !v4 || !pin4 || !pinf || !poutf || c.nnt + 16 > 4096) { free(c.nt); return NULL; }
    for (uint32_t i = 5; i < c.fn;) { uint32_t n = w[i] >> 16; if ((w[i] & 0xffff) == 43 && n == 4 && w[i + 1] == i32 && w[i + 3] == 2) c2 = w[i + 2]; i += n; }   // OpConstant int 2
    if (!c2) { c2 = c.bound++; c.nt[c.nnt++] = 4u << 16 | 43; c.nt[c.nnt++] = i32; c.nt[c.nnt++] = c2; c.nt[c.nnt++] = 2; }
    uint32_t scale = quant16 ? spvi_const(&c, f32, 0x477fff00u) : 0;
    uint32_t half = quant16 ? spvi_const(&c, f32, 0x3f000000u) : 0;
    uint32_t inv = quant16 ? spvi_const(&c, f32, 0x37800080u) : 0;
    uint32_t ndecl = c.nnt;
    int newcoord = !coord; if (newcoord) { coord = c.bound++; c.nt[c.nnt++] = 4u << 16 | 59; c.nt[c.nnt++] = pin4; c.nt[c.nnt++] = coord; c.nt[c.nnt++] = 1; }   // OpVariable Input
    uint32_t dv = c.bound++; c.nt[c.nnt++] = 4u << 16 | 59; c.nt[c.nnt++] = poutf; c.nt[c.nnt++] = dv; c.nt[c.nnt++] = 3;   // OpVariable Output
    uint32_t nret = 0; for (uint32_t i = c.fn; i < nw;) { uint32_t n = w[i] >> 16; if (!n) { free(c.nt); return NULL; } nret += (w[i] & 0xffff) == 253; i += n; }
    uint32_t *o = malloc(((size_t)nw + c.nnt + 16 + (quant16 ? 35 : 12) * nret) * 4), no = 5; memcpy(o, w, 20);
    for (uint32_t i = 5; i < c.fn;) { uint32_t n = w[i] >> 16;
        if (i == firstvar) { memcpy(&o[no], c.nt, ndecl * 4); no += ndecl; }
        if (i == firsttype) { uint32_t d[8] = {4u << 16 | 71, dv, 11, 22, 4u << 16 | 71, coord, 11, 15}; memcpy(&o[no], d, (newcoord ? 8 : 4) * 4); no += newcoord ? 8 : 4; }   // BuiltIn FragDepth (FragCoord)
        if (i == ep) { o[no++] = (n + 1 + newcoord) << 16 | 15; memcpy(&o[no], &w[i + 1], (n - 1) * 4); no += n - 1; o[no++] = dv; if (newcoord) o[no++] = coord;   // the entry point lists them
                       o[no++] = 3u << 16 | 16; o[no++] = epfn; o[no++] = 12; }   // OpExecutionMode DepthReplacing
        else { memcpy(&o[no], &w[i], n * 4); no += n; }
        i += n; }
    if (!firstvar) { memcpy(&o[no], c.nt, ndecl * 4); no += ndecl; }
    memcpy(&o[no], c.nt + ndecl, (c.nnt - ndecl) * 4); no += c.nnt - ndecl;
    int in_ep = 0;
    for (uint32_t i = c.fn; i < nw;) { uint32_t n = w[i] >> 16, op = w[i] & 0xffff;
        if (op == 54) in_ep = w[i + 2] == epfn; else if (op == 56) in_ep = 0;   // OpFunction / OpFunctionEnd
        if (op == 253 && in_ep) { uint32_t a = c.bound++, b = c.bound++, x[9] = {5u << 16 | 65, pinf, a, coord, c2, 4u << 16 | 61, f32, b, a};
            memcpy(&o[no], x, sizeof x); no += 9;
            if (quant16) {   // 仅诊断：将窗口深度显式量化到 D16 格点，仍使用原比较函数。
                uint32_t mul = c.bound++, add = c.bound++, qi = c.bound++, qf = c.bound++, z = c.bound++;
                uint32_t q[23] = {5u << 16 | 133, f32, mul, b, scale, 5u << 16 | 129, f32, add, mul, half,
                    4u << 16 | 110, i32, qi, add, 4u << 16 | 111, f32, qf, qi, 5u << 16 | 133, f32, z, qf, inv};
                memcpy(&o[no], q, sizeof q); no += 23; b = z;
            }
            o[no++] = 3u << 16 | 62; o[no++] = dv; o[no++] = b;
        }
        memcpy(&o[no], &w[i], n * 4); no += n; i += n; }
    o[3] = c.bound; *onw = no; free(c.nt); return o;
}
// Vulkan without VK_EXT_depth_clip_control clips to 0..w, while NVN's near=-w mode gives the shader -w..w. Map only the final position
// output: before each return of a vertex entry point, and around every geometry EmitVertex (helpers included). The geometry shader's own z is
// restored after the emit so its next vertex still sees the value it wrote, not an already-mapped one.
static uint32_t *spv_clip_depth(const uint32_t *w, uint32_t nw, int stage, uint32_t *onw) {
    uint32_t model = stage == 0 ? 0 : stage == 2 ? 3 : UINT32_MAX;   // ExecutionModel Vertex / Geometry
    if (model == UINT32_MAX) return NULL;
    uint32_t fn = nw, firstvar = nw, epfn = 0, ps = 0, member0 = 0, pstruct = 0, pos = 0, f32 = 0, v4 = 0;
    for (uint32_t i = 5; i < nw;) {
        uint32_t n = w[i] >> 16, op = w[i] & 0xffff; if (!n || i + n > nw) return NULL;
        if (op == 54) { fn = i; break; }
        if (op == 15 && n >= 3 && w[i + 1] == model) { if (epfn) return NULL; epfn = w[i + 2]; }   // one entry point of this stage
        if (op == 72 && n == 5 && w[i + 2] == 0 && w[i + 3] == 11 && w[i + 4] == 0) {   // Member 0, BuiltIn Position
            if (ps && ps != w[i + 1]) return NULL; ps = w[i + 1];
        }
        if (op == 30 && n >= 3 && w[i + 1] == ps) member0 = w[i + 2];   // OpTypeStruct's first member
        if (op == 32 && n == 4 && w[i + 2] == 3 && w[i + 3] == ps) pstruct = w[i + 1];   // Pointer Output to that struct only, never gl_in
        if (op == 59 && firstvar == nw) firstvar = i;   // new types/constants belong before every global variable
        if (op == 59 && n >= 4 && w[i + 3] == 3 && w[i + 1] == pstruct) { if (pos) return NULL; pos = w[i + 2]; }
        if (op == 22 && n == 3 && w[i + 2] == 32) f32 = w[i + 1];
        if (op == 23 && n == 4 && f32 && w[i + 2] == f32 && w[i + 3] == 4) v4 = w[i + 1];
        i += n;
    }
    if (!epfn || fn == nw || !ps || member0 != v4 || !pstruct || !pos) return NULL;
    spvi c = {.w = w, .fn = fn, .bound = w[3]}; c.nt = malloc(4096 * 4);
    uint32_t i32 = spvi_scalar(&c, 2), po[2] = {3, f32}, poutf = spvi_decl(&c, 32, po, 2, 1);
    uint32_t c0 = spvi_const(&c, i32, 0), c2 = spvi_const(&c, i32, 2);
    uint32_t c3 = spvi_const(&c, i32, 3), half = spvi_const(&c, f32, 0x3f000000);
    if (!i32 || !poutf || !c0 || !c2 || !c3 || !half) { free(c.nt); return NULL; }
    uint32_t nsite = 0; int in_ep = 0;
    for (uint32_t i = fn; i < nw;) {
        uint32_t n = w[i] >> 16, op = w[i] & 0xffff; if (!n || i + n > nw) { free(c.nt); return NULL; }
        if (op == 54) in_ep = w[i + 2] == epfn; else if (op == 56) in_ep = 0;
        nsite += (stage == 0 && in_ep && op == 253) || (stage == 2 && (op == 218 || op == 220));   // Return / EmitVertex / EmitStreamVertex
        i += n;
    }
    if (!nsite) { uint32_t *o = malloc((size_t)nw * 4); memcpy(o, w, (size_t)nw * 4); *onw = nw; free(c.nt); return o; }
    uint32_t *o = malloc(((size_t)nw + c.nnt + 41 * nsite) * 4), no = firstvar; memcpy(o, w, (size_t)firstvar * 4);
    memcpy(&o[no], c.nt, c.nnt * 4); no += c.nnt;
    memcpy(&o[no], &w[firstvar], (size_t)(fn - firstvar) * 4); no += fn - firstvar; in_ep = 0;
    for (uint32_t i = fn; i < nw;) {
        uint32_t n = w[i] >> 16, op = w[i] & 0xffff;
        if (op == 54) in_ep = w[i + 2] == epfn; else if (op == 56) in_ep = 0;
        int site = (stage == 0 && in_ep && op == 253) || (stage == 2 && (op == 218 || op == 220));
        uint32_t restore_p = 0, restore_z = 0;
        if (site) {
            uint32_t pz = c.bound++, pw = c.bound++, z = c.bound++, vw = c.bound++, zh = c.bound++, wh = c.bound++, zr = c.bound++;
            uint32_t x[38] = {6u << 16 | 65, poutf, pz, pos, c0, c2, 6u << 16 | 65, poutf, pw, pos, c0, c3,
                              4u << 16 | 61, f32, z, pz, 4u << 16 | 61, f32, vw, pw,
                              5u << 16 | 133, f32, zh, z, half, 5u << 16 | 133, f32, wh, vw, half,
                              5u << 16 | 129, f32, zr, zh, wh, 3u << 16 | 62, pz, zr};   // z' = z * .5 + w * .5
            memcpy(&o[no], x, sizeof x); no += 38; restore_p = pz; restore_z = z;
        }
        memcpy(&o[no], &w[i], n * 4); no += n;
        if (site && stage == 2) { o[no++] = 3u << 16 | 62; o[no++] = restore_p; o[no++] = restore_z; }
        i += n;
    }
    o[3] = c.bound; *onw = no; free(c.nt); return o;
}
// DM_VK_SPV_DIR=<dir> with DM_VK_SPV_ALT=1 (live, debugging): pipelines made while it is on use <dir>/<key>.spv in place of the bundle's code where the file
// exists (same bindings). DM_VK_SPV_KEY=<hex key> restricts replacement to one shader. Required normal variants take precedence.
// Alternatives (including misses) are cached for the process lifetime: restart after changing the key, directory or file.
static VkShaderModule alt_module(vkshader_t *s) {
    const char *only = getenv("DM_VK_SPV_KEY");
    if (only) { char *end; uint64_t key = strtoull(only, &end, 16); if (end == only || *end || s->key != key) return VK_NULL_HANDLE; }
    const char *dir = getenv("DM_VK_SPV_DIR"); char path[512]; if (!dir) return VK_NULL_HANDLE;
    int pn = snprintf(path, sizeof path, "%s/%016llx.spv", dir, (unsigned long long)s->key);
    if (pn < 0 || pn >= (int)sizeof path) return VK_NULL_HANDLE;
    FILE *f = fopen(path, "rb");
    if (!f) { const char *seed = getenv("DM_VK_SPV_SEED"); if (seed && s->key == strtoull(seed, NULL, 16)) { f = fopen(path, "wb"); if (f) { fclose(f); VKLOG("shader %016llx: made an alternative-code placeholder at %s", (unsigned long long)s->key, path); } } return VK_NULL_HANDLE; }
    if (fseek(f, 0, SEEK_END)) { fclose(f); return VK_NULL_HANDLE; }
    long n = ftell(f); if (fseek(f, 0, SEEK_SET)) { fclose(f); return VK_NULL_HANDLE; }
    uint32_t *w = n > 20 && n <= 64 * 1024 * 1024 && !(n & 3) ? malloc((size_t)n) : NULL; VkShaderModule m = VK_NULL_HANDLE;
    if (w && fread(w, 1, (size_t)n, f) == (size_t)n && w[0] == 0x07230203u) {
        int valid = 1;
        for (uint32_t i = 5, nw = (uint32_t)(n / 4); i < nw;) { uint32_t k = w[i] >> 16; if (!k || k > nw - i) { valid = 0; break; } if ((w[i] & 0xffff) == 71 && k >= 4 && w[i + 2] == 34) w[i + 3] = (uint32_t)s->set; i += k; }
        VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, (size_t)n, w};
        if (valid && vkCreateShaderModule(V.dev, &ci, NULL, &m) == VK_SUCCESS) VKLOG("shader %016llx: alternative code from %s", (unsigned long long)s->key, path);
        else m = VK_NULL_HANDLE;
    }
    free(w); fclose(f); return m;
}
// A fragment shader's dual-source variant (gfx_vk_exec.c pkey dual): its output at location 1 becomes location 0, index 1, the second source of target 0's blend.
// NULL when it has no output at location 1, or outputs past it (one dual-source attachment at most: maxFragmentDualSrcAttachments)
static uint32_t *spv_dual(const uint32_t *w, uint32_t nw, uint32_t *onw) {
    uint32_t bound = w[3], fn = nw, at = 0, v1 = 0; uint8_t *out = calloc(bound, 1); int past = 0;
    for (uint32_t i = 5; i < nw;) { uint32_t n = w[i] >> 16, op = w[i] & 0xffff; if (!n || i + n > nw) { free(out); return NULL; }
        if (op == 54) { fn = i; break; }
        if (op == 59 && n >= 4 && w[i + 3] == 3 && w[i + 2] < bound) out[w[i + 2]] = 1;   // OpVariable ... Output
        i += n; }
    for (uint32_t i = 5; i < fn;) { uint32_t n = w[i] >> 16, op = w[i] & 0xffff;
        if (op == 71 && n == 4 && w[i + 2] == 30 && w[i + 1] < bound && out[w[i + 1]]) { if (w[i + 3] == 1) { at = i; v1 = w[i + 1]; } else if (w[i + 3] > 1) past = 1; }   // Location
        if (op == 71 && n == 4 && w[i + 2] == 32) past = 1;   // an Index already: not a shader this is for
        i += n; }
    free(out);
    if (!at || past) return NULL;
    uint32_t *o = malloc(((size_t)nw + 4) * 4); memcpy(o, w, (size_t)(at + 4) * 4); o[at + 3] = 0;   // Location 1 → 0
    o[at + 4] = 4u << 16 | 71; o[at + 5] = v1; o[at + 6] = 32; o[at + 7] = 1;   // OpDecorate ... Index 1
    memcpy(&o[at + 8], &w[at + 4], (size_t)(nw - at - 4) * 4); *onw = nw + 4;
    return o;
}
static VkShaderModule vk_shader_module_(vkshader_t *s, uint64_t um, uint64_t im, uint32_t xo, int fd);
VkShaderModule vk_shader_module(vkshader_t *s, uint64_t um, uint64_t im, uint32_t xo, int fd) { extern int g_prof_on; extern uint64_t g_prof_ns[8]; struct timespec a, b; if (g_prof_on) clock_gettime(CLOCK_MONOTONIC, &a);
    VkShaderModule m = vk_shader_module_(s, um, im, xo, fd); if (g_prof_on) { clock_gettime(CLOCK_MONOTONIC, &b); g_prof_ns[3] += (uint64_t)((b.tv_sec - a.tv_sec) * 1000000000ll + (b.tv_nsec - a.tv_nsec)); } return m; }
static VkShaderModule vk_shader_module_(vkshader_t *s, uint64_t um, uint64_t im, uint32_t xo, int fd) {
    int dual = fd >> 1 & 1, clip = fd >> 2 & 1, quant16 = fd >> 3 & 1; fd &= 1;   // fd bit 1: dual source; bit 2: NVN near=-w mapped to Vulkan 0..w
    if (fd && (s->stage != 1 || s->depth_repl)) fd = 0;
    if (dual && s->stage != 1) dual = 0;
    if (clip && s->stage != 0 && s->stage != 2) clip = 0;
    int vflags = fd | dual << 1 | clip << 2 | (fd && quant16) << 3;
    if (!(um | im | xo | (uint32_t)vflags) || !s->spv) return s->mod;
    if (xo == 1u << 31 && !vflags && !(um | im)) {   // ALT cannot bypass required depth, clip or dual-source rewrites.
        pthread_mutex_lock(&g_sh_mu);
        VkShaderModule m = VK_NULL_HANDLE; int found = 0;
        for (int i = 0; i < s->nvar; i++) if (s->var[i].um == 0 && s->var[i].im == 0 && s->var[i].xo == xo && s->var[i].fd == 0) { m = s->var[i].mod; found = 1; break; }
        if (!found) { m = alt_module(s); if (s->nvar < 8) s->var[s->nvar++] = (typeof(s->var[0])){0, 0, xo, 0, m}; }
        pthread_mutex_unlock(&g_sh_mu);
        if (m) return m;   // Missing/invalid alternatives continue through the normal variant path.
    }
    xo &= ~(1u << 31);
    if (!(um | im | xo | (uint32_t)vflags)) return s->mod;
    pthread_mutex_lock(&g_sh_mu);
    for (int i = 0; i < s->nvar; i++) if (s->var[i].um == um && s->var[i].im == im && s->var[i].xo == xo && s->var[i].fd == vflags) { VkShaderModule m = s->var[i].mod; pthread_mutex_unlock(&g_sh_mu); return m; }
    uint16_t bind[64]; uint8_t kind[64]; int nb = 0;
    for (int i = 0; i < s->nbind && i < 64; i++) if ((um | im) >> i & 1) { bind[nb] = s->b[i].binding; kind[nb++] = um >> i & 1 ? 1 : 2; }
    uint32_t nw = s->nspv, *w = nb ? spv_int_images(s->spv, s->nspv, bind, kind, nb, &nw) : NULL; VkShaderModule m = s->mod;
    if (xo && (w || !nb)) { uint32_t n2 = 0, *w2 = spv_add_outputs(w ? w : s->spv, nw, xo, &n2); free(w); w = w2; nw = n2;
        if (w && s->stage == 0) { uint32_t n3 = 0, *w3 = spv_vs_init(w, nw, &n3); if (w3) { free(w); w = w3; nw = n3; } } }   // the added outputs start as (0, 0, 0, 1) too
    if (fd && (w || !(nb || xo))) { uint32_t n2 = 0, *w2 = spv_frag_depth(w ? w : s->spv, nw, quant16, &n2); free(w); w = w2; nw = n2; }
    if (dual && (w || !(nb || xo || fd))) { uint32_t n2 = 0, *w2 = spv_dual(w ? w : s->spv, nw, &n2); free(w); w = w2; nw = n2; }
    if (clip && (w || !(nb || xo || fd || dual))) { uint32_t n2 = 0, *w2 = spv_clip_depth(w ? w : s->spv, nw, s->stage, &n2); free(w); w = w2; nw = n2; }
    if (w) {
        const char *dd = getenv("DM_VK_SPV_DUMP");   // diagnostics: the exact bytes given to the driver, including every variant rewrite
        if (dd) { char path[512]; int pn = snprintf(path, sizeof path, "%s/%016llx_%016llx_%016llx_%x_%x.spv", dd, (unsigned long long)s->key, (unsigned long long)um, (unsigned long long)im, xo, vflags);
            if (pn < 0 || pn >= (int)sizeof path) VKLOG("[RED] shader %016llx: variant dump path is too long", (unsigned long long)s->key);
            else { FILE *f = fopen(path, "wb"); size_t written = f ? fwrite(w, 4, nw, f) : 0; int close_rc = f ? fclose(f) : -1;
                if (!f || written != nw || close_rc) VKLOG("[RED] shader %016llx: could not dump variant to %s", (unsigned long long)s->key, path);
                else VKLOG("shader %016llx: dumped variant to %s", (unsigned long long)s->key, path); } }
        VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, (size_t)nw * 4, w};
        if (vkCreateShaderModule(V.dev, &ci, NULL, &m)) { m = s->mod; VKLOG("[RED] shader %016llx: its variant was refused (bindings %#llx / %#llx, outputs %#x, fragment depth %d, dual source %d, clip depth %d)", (unsigned long long)s->key, (unsigned long long)um, (unsigned long long)im, xo, fd, dual, clip); }
        else VKLOG("shader %016llx: variant for bindings %#llx (uint texels) %#llx (int texels), outputs added %#x, fragment depth written %d, dual source %d, clip depth %d", (unsigned long long)s->key, (unsigned long long)um, (unsigned long long)im, xo, fd, dual, clip);
        free(w); }
    else VKLOG("[RED] shader %016llx: no variant could be made (bindings %#llx / %#llx, outputs %#x, fragment depth %d, dual source %d, clip depth %d)", (unsigned long long)s->key, (unsigned long long)um, (unsigned long long)im, xo, fd, dual, clip);
    if (clip && m == s->mod) m = VK_NULL_HANDLE;   // an unmapped shader is not a valid fallback in near=-w mode; the pipeline builder skips it
    if (s->nvar < 8) s->var[s->nvar++] = (typeof(s->var[0])){um, im, xo, vflags, m};
    pthread_mutex_unlock(&g_sh_mu);
    return m;
}
// static buffers: Ryujinx's support buffer (render scales 1.0, nothing else set: as nvn_mtl.m support_buf) and 64 KB of zeros (unbound uniform slots, driver segments nobody reads)
static VkBuffer static_buf(int which) {
    static VkBuffer b[2]; static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    { VkBuffer r = __atomic_load_n(&b[which], __ATOMIC_ACQUIRE); if (r) return r; }   // made already: no lock (every draw binds them)
    pthread_mutex_lock(&mu);
    if (!b[which]) {
        VkBuffer nb; VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 65536, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, VK_SHARING_MODE_EXCLUSIVE};
        VKCHK(vkCreateBuffer(V.dev, &bi, NULL, &nb)); VkMemoryRequirements req; vkGetBufferMemoryRequirements(V.dev, nb, &req);
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size,
            vk_mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT)};
        VkDeviceMemory m; VKCHK(vkAllocateMemory(V.dev, &ai, NULL, &m)); VKCHK(vkBindBufferMemory(V.dev, nb, m, 0));
        void *p; VKCHK(vkMapMemory(V.dev, m, 0, VK_WHOLE_SIZE, 0, &p)); memset(p, 0, 65536);
        if (which == 0) for (int i = 0; i < 73; i++) *(float *)((uint8_t *)p + 192 + 16 * i) = 1.0f;   // render_scale[i].x (SupportBuffer.cs layout)
        __atomic_store_n(&b[which], nb, __ATOMIC_RELEASE);   // published once filled
    }
    pthread_mutex_unlock(&mu);
    return b[which];
}
VkBuffer vk_support_buffer(void) { return static_buf(0); }
VkBuffer vk_zero_buffer(void) { return static_buf(1); }
#if defined(DM_OHOS)
static VkBuffer g_seen_buf;
static VkDeviceMemory g_seen_mem;
static uint8_t g_seen_coherent = 1;
static uint32_t *g_seen_map;
static uint8_t g_seen_done[VK_SEEN_CAP];
static pthread_mutex_t g_seen_mu = PTHREAD_MUTEX_INITIALIZER;
VkBuffer vk_seen_buffer(void) {
    VkBuffer r = __atomic_load_n(&g_seen_buf, __ATOMIC_ACQUIRE);
    if (r) return r;
    pthread_mutex_lock(&g_seen_mu);
    if (!g_seen_buf) {
        VkBuffer nb; VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, (VkDeviceSize)VK_SEEN_CAP * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_SHARING_MODE_EXCLUSIVE};
        VKCHK(vkCreateBuffer(V.dev, &bi, NULL, &nb)); VkMemoryRequirements req; vkGetBufferMemoryRequirements(V.dev, nb, &req);
        uint32_t mt = vk_mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0); { const char *e = getenv("DM_VK_SEEN_COH"); if (e && atoi(e)) mt = UINT32_MAX; }
        if (mt == UINT32_MAX)
            mt = vk_mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
        uint8_t coh = (V.mem.memoryTypes[mt].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size, mt};
        VkDeviceMemory m; VKCHK(vkAllocateMemory(V.dev, &ai, NULL, &m)); VKCHK(vkBindBufferMemory(V.dev, nb, m, 0));
        void *p = NULL; VKCHK(vkMapMemory(V.dev, m, 0, VK_WHOLE_SIZE, 0, &p)); memset(p, 0, (size_t)VK_SEEN_CAP * 4);
        if (!coh) {
            VkMappedMemoryRange mr = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, NULL, m, 0, VK_WHOLE_SIZE};
            vkFlushMappedMemoryRanges(V.dev, 1, &mr);
        }
        g_seen_mem = m;
        g_seen_coherent = coh;
        g_seen_map = (uint32_t *)p;
        __atomic_store_n(&g_seen_buf, nb, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_seen_mu);
    return g_seen_buf;
}
uint32_t vk_seen_poll(void) {
    uint32_t *m = __atomic_load_n(&g_seen_map, __ATOMIC_ACQUIRE);
    if (!m) return 0;
    extern uint64_t g_tex_frame;
    static uint64_t last_frame = UINT64_MAX;
    uint64_t f = __atomic_load_n(&g_tex_frame, __ATOMIC_RELAXED);
    if (f == last_frame) return 0;
    last_frame = f;
    if (!g_seen_coherent) {
        VkMappedMemoryRange mr = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, NULL, g_seen_mem, 0, VK_WHOLE_SIZE};
        vkInvalidateMappedMemoryRanges(V.dev, 1, &mr);
    }
    uint32_t newly = 0, total = 0;
    const uint64_t *m64 = (const uint64_t *)m;
    for (uint32_t q = 0; q < VK_SEEN_CAP / 2; q++) {
        uint64_t v = m64[q];
        if (!v) continue;
        uint32_t i0 = q * 2, i1 = i0 + 1;
        if (i0 >= 1 && (uint32_t)v && !g_seen_done[i0]) { g_seen_done[i0] = 1; newly++; }
        if (i1 >= 1 && (uint32_t)(v >> 32) && !g_seen_done[i1]) { g_seen_done[i1] = 1; newly++; }
    }
    if (newly) {
        for (uint32_t i = 1; i < VK_SEEN_CAP; i++) if (g_seen_done[i]) total++;
        extern uint64_t g_tex_gen;
        g_tex_gen++;
        static int slog;
        if (slog++ < 24) VKLOG("[pool-seen] +%u newly referenced textures (total %u)", newly, total);
    }
    return newly;
}
int vk_seen_is_set(uint32_t tid) { return tid < VK_SEEN_CAP && g_seen_done[tid] != 0; }
void vk_seen_clear(uint32_t tid) {
    if (tid >= VK_SEEN_CAP) return;
    g_seen_done[tid] = 0;
    uint32_t *m = __atomic_load_n(&g_seen_map, __ATOMIC_ACQUIRE);
    if (m) {
        __atomic_store_n(&m[tid], 0, __ATOMIC_RELAXED);
        if (!g_seen_coherent) {
            VkDeviceSize atom = V.props.limits.nonCoherentAtomSize; if (!atom) atom = 64;
            VkDeviceSize off = ((VkDeviceSize)tid * 4) & ~(atom - 1);
            VkMappedMemoryRange mr = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, NULL, g_seen_mem, off, atom};
            vkFlushMappedMemoryRanges(V.dev, 1, &mr);
        }
    }
}
#endif
// a shader's c1 constants: copied once into a buffer of their own (the bundle bytes do not change)
void vk_shader_c1(vkshader_t *s, VkBuffer *buf, VkDeviceSize *off, VkDeviceSize *len) {
    if (!s->c1_len) { *buf = vk_zero_buffer(); *off = 0; *len = V.props.limits.maxUniformBufferRange < 65536 ? V.props.limits.maxUniformBufferRange : 65536; return; }
    if (!s->c1_buf) {
        VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, (s->c1_len + 255) & ~255u, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VK_SHARING_MODE_EXCLUSIVE};
        VKCHK(vkCreateBuffer(V.dev, &bi, NULL, &s->c1_buf)); VkMemoryRequirements req; vkGetBufferMemoryRequirements(V.dev, s->c1_buf, &req);
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size,
            vk_mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT)};
        VkDeviceMemory m; VKCHK(vkAllocateMemory(V.dev, &ai, NULL, &m)); VKCHK(vkBindBufferMemory(V.dev, s->c1_buf, m, 0));
        void *p; VKCHK(vkMapMemory(V.dev, m, 0, VK_WHOLE_SIZE, 0, &p)); memset(p, 0, bi.size); memcpy(p, s->c1, s->c1_len);
    }
    *buf = s->c1_buf; *off = 0; *len = (s->c1_len + 255) & ~255u; if (*len > V.props.limits.maxUniformBufferRange) *len = V.props.limits.maxUniformBufferRange;
}
// pipeline layouts by the set layouts of their stages (an empty layout fills the sets of absent stages)
VkPipelineLayout vk_pipeline_layout(VkDescriptorSetLayout sets[5], int nsets) {
    static VkDescriptorSetLayout empty; static nvn_hmap cache = {.klen = 5 * sizeof(VkDescriptorSetLayout)}; static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mu);
    if (!empty) { VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO}; VKCHK(vkCreateDescriptorSetLayout(V.dev, &li, NULL, &empty)); }
    VkDescriptorSetLayout k[5]; for (int i = 0; i < 5; i++) { k[i] = i < nsets && sets[i] ? sets[i] : (i < nsets ? empty : VK_NULL_HANDLE); if (i < nsets) sets[i] = k[i]; }   // absent stages get the empty layout (the caller allocates their sets from it)
    VkPipelineLayout pl = nvn_hm_get(&cache, k);
    if (!pl) {
        VkPipelineLayoutCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, (uint32_t)nsets, k};
        VKCHK(vkCreatePipelineLayout(V.dev, &ci, NULL, &pl)); nvn_hm_put(&cache, k, pl);
    }
    pthread_mutex_unlock(&mu);
    return pl;
}
