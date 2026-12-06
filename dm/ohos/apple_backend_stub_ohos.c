// The Apple backends this port does not build, as no-ops: TLS over SecTrust, the Metal upload/pacing queues,
// and the H.264 picture handoff. Each has a real implementation in a file OHOS does not compile
// (hle_ssl_apple.m, nvn_mtl.m, hle_movie_avc.c), so the linker needs the names; what each returns says whether
// the feature simply does not happen here or whether its absence is visible to a game.
//
// TLS: every entry point answers DM_SSL_FAIL. hle_ssl.c already keeps the offline answers unless
// DM_NETWORK=online, and a game under online mode that reaches for TLS gets the same failure it would get
// from a network that cannot complete the handshake - not a silent success that leaves a connection object
// with no socket behind it.
//
// Metal queues: no-ops. They exist to batch uploads and back-to-texture copies for a Metal command buffer;
// the Vulkan replay backend (dm/gfx/vk) does that work its own way and never calls them. mtl_pool_add_flags is
// the one that matters on this port - it is how a pool's NVN flags reach the backend - and the Vulkan pool
// code reads them from vk_pool_set_flags instead (gfx_vk_core.c), so dropping the call loses nothing.
//
// The H.264 handoff: mavc_take_picture is the decoder's "give me the decoded picture" step, and
// movie_avc_ohos.c has no decoder yet (M3.5), so there is no picture to hand over.

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "hle.h"
#include "ssl_backend.h"
#include "dm_lan_peers.h"          // dm_lan_hooks_t, the table dm_lan_hooks() returns
#include "../gfx/nvn/nvn_mtl.h"   // the mtl_ubq / mtl_b2tq handle types the no-ops below take

// ---- nn::ssl client backend (hle_ssl_apple.m) ----

uint32_t dm_ssl_finalize(void) { return DM_SSL_OK; }
uint32_t dm_ssl_context_create(void *object, unsigned version) { (void)object; (void)version; return DM_SSL_FAIL; }
uint32_t dm_ssl_context_destroy(void *object) { (void)object; return DM_SSL_OK; }
uint32_t dm_ssl_context_id(void *object, uint64_t *out) { (void)object; if (out) *out = 0; return DM_SSL_FAIL; }
uint32_t dm_ssl_import_server(void *object, uint64_t *id, const void *bytes, unsigned size, int format) {
    (void)object; (void)bytes; (void)size; (void)format; if (id) *id = 0; return DM_SSL_FAIL;
}
uint32_t dm_ssl_import_client(void *object, uint64_t *id, const void *bytes, unsigned size,
                              const char *password, unsigned password_size) {
    (void)object; (void)bytes; (void)size; (void)password; (void)password_size;
    if (id) *id = 0; return DM_SSL_FAIL;      // no client-certificate store on this port, as with the Apple backend absent
}
uint32_t dm_ssl_remove_pki(void *object, uint64_t id) { (void)object; (void)id; return DM_SSL_FAIL; }
uint32_t dm_ssl_connection_create(void *object, void *context) { (void)object; (void)context; return DM_SSL_FAIL; }
uint32_t dm_ssl_connection_destroy(void *object) { (void)object; return DM_SSL_OK; }
uint32_t dm_ssl_connection_id(void *object, uint64_t *out, bool context) { (void)object; (void)context; if (out) *out = 0; return DM_SSL_FAIL; }
uint32_t dm_ssl_set_socket(void *object, int socket) { (void)object; (void)socket; return DM_SSL_FAIL; }
uint32_t dm_ssl_get_socket(void *object, int *out) { (void)object; if (out) *out = -1; return DM_SSL_FAIL; }
uint32_t dm_ssl_set_hostname(void *object, const char *name, unsigned size) { (void)object; (void)name; (void)size; return DM_SSL_FAIL; }
uint32_t dm_ssl_get_hostname(void *object, char *out, unsigned *size, unsigned capacity) {
    (void)object; (void)out; (void)capacity; if (size) *size = 0; return DM_SSL_FAIL;
}
uint32_t dm_ssl_set_value(void *object, int property, unsigned value) { (void)object; (void)property; (void)value; return DM_SSL_FAIL; }
uint32_t dm_ssl_get_value(void *object, int property, unsigned *out) { (void)object; (void)property; if (out) *out = 0; return DM_SSL_FAIL; }
uint32_t dm_ssl_set_option(void *object, int option, unsigned value) { (void)object; (void)option; (void)value; return DM_SSL_FAIL; }
uint32_t dm_ssl_get_option(void *object, void *out_bool, int option) { (void)object; (void)out_bool; (void)option; return DM_SSL_FAIL; }
uint32_t dm_ssl_handshake(void *object) { (void)object; return DM_SSL_FAIL; }
uint32_t dm_ssl_handshake_certs(void *object, unsigned *size, unsigned *count, void *buffer, unsigned capacity, bool registered_buffer) {
    (void)object; (void)buffer; (void)capacity; (void)registered_buffer;
    if (size) *size = 0; if (count) *count = 0; return DM_SSL_FAIL;
}
uint32_t dm_ssl_set_cert_buffer(void *object, void *buffer, unsigned capacity) { (void)object; (void)buffer; (void)capacity; return DM_SSL_FAIL; }
uint32_t dm_ssl_needed_cert_size(void *object, unsigned *out) { (void)object; if (out) *out = 0; return DM_SSL_FAIL; }
uint32_t dm_ssl_cipher_info(void *object, void *out) { (void)object; (void)out; return DM_SSL_FAIL; }
uint32_t dm_ssl_read(void *object, void *buffer, int *out, unsigned capacity, bool peek) {
    (void)object; (void)buffer; (void)capacity; (void)peek; if (out) *out = 0; return DM_SSL_FAIL;
}
uint32_t dm_ssl_write(void *object, const void *buffer, int *out, unsigned size) {
    (void)object; (void)buffer; (void)size; if (out) *out = 0; return DM_SSL_FAIL;
}
uint32_t dm_ssl_pending(void *object, int *out) { (void)object; if (out) *out = 0; return DM_SSL_FAIL; }
uint32_t dm_ssl_poll(void *object, unsigned *out, const unsigned *events, unsigned timeout_ms) {
    (void)object; (void)events; (void)timeout_ms; if (out) *out = 0; return DM_SSL_FAIL;
}
uint32_t dm_ssl_last_error(void *object, uint32_t *out, bool verify) { (void)object; (void)verify; if (out) *out = 0; return DM_SSL_FAIL; }
uint32_t dm_ssl_set_alpn(void *object, const uint8_t *data, unsigned size) { (void)object; (void)data; (void)size; return DM_SSL_FAIL; }
uint32_t dm_ssl_get_alpn(void *object, unsigned *state, uint8_t *buffer, unsigned *size, unsigned capacity) {
    (void)object; (void)buffer; (void)capacity; if (state) *state = 0; if (size) *size = 0; return DM_SSL_FAIL;
}
uint32_t dm_ssl_cert_detail(void *out, const void *buffer, unsigned index) { (void)out; (void)buffer; (void)index; return DM_SSL_FAIL; }

// ---- the Metal upload and back-to-texture queues (nvn_mtl.m) ----
// The Vulkan replay backend does this work itself, so these are no-ops rather than failing calls: a caller
// that batches uploads through them gets an empty batch, not an error. The handle types come from nvn_mtl.h,
// which is where the real implementation declares them - defining them again here would be a second, unrelated
// type with the same name.

// mtl_pool_add_flags is NOT a no-op, and forwarding only the flags was not enough either: upstream's
// hle_nvn.c hands every memory pool to the backend through this one call (it used to call mtl_pool_add and
// then set flags separately). The Vulkan backend registers pools in mtl_pool_add (gfx_vk_core.c) and reads
// the NVN flags through vk_pool_set_flags; a stub that only forwarded flags left the pools unregistered, so
// vk_buf_at failed for every vertex and index buffer - "[RED] vertex/index buffer outside the memory pools",
// 60 fps into a black screen, the game's own window texture all zero (DM_VK_SHOT, measured 2026-12-06).
extern void vk_pool_set_flags(const void *mem, int flags);
void mtl_pool_add(const void *mem, uint64_t size);   // gfx_vk_core.c: registers the pool and its AHardwareBuffer chunks
void mtl_pool_add_flags(const void *mem, uint64_t size, uint32_t flags) {
    mtl_pool_add(mem, size);
    vk_pool_set_flags(mem, (int)flags);
}
int mtl_ub_snap_mode(void) { return 0; }
mtl_ubq *mtl_ubq_begin(void) { return NULL; }
void mtl_ubq_take(mtl_ubq *t, uint64_t addr, uint64_t size) { (void)t; (void)addr; (void)size; }
void mtl_ubq_seal(mtl_ubq *t) { (void)t; }
void mtl_ubq_set(mtl_ubq *t) { (void)t; }
void mtl_ubq_release(mtl_ubq *t, uint64_t fence) { (void)t; (void)fence; }
int mtl_b2t_snap_on(void) { return 0; }
mtl_b2tq *mtl_b2tq_begin(void) { return NULL; }
void mtl_b2tq_take(mtl_b2tq *t, const void *copy_rec, uint32_t rec_size, uint32_t rec_off) { (void)t; (void)copy_rec; (void)rec_size; (void)rec_off; }
void mtl_b2tq_seal(mtl_b2tq *t) { (void)t; }
void mtl_b2tq_set(mtl_b2tq *t, const uint8_t *cmd_base) { (void)t; (void)cmd_base; }
void mtl_b2tq_release(mtl_b2tq *t, uint64_t fence) { (void)t; (void)fence; }
void mtl_set_vrr_fps(int fps) { (void)fps; }
void mtl_frame_pacing_times(uint64_t *present, uint64_t *submit) { if (present) *present = 0; if (submit) *submit = 0; }

// ---- the H.264 picture handoff (hle_movie_avc.c) ----
// No decoder on this port yet (movie_avc_ohos.c says the same), so there is never a picture to take.
struct mavc;
int mavc_take_picture(struct mavc *a, uint8_t *nv12, int w, int h, int64_t *pts_us) {
    (void)a; (void)nv12; (void)w; (void)h; (void)pts_us;
    return 0;
}

// ---- the LAN hooks table (hle_net_backend.c, dm_lan_peers.h) ----
// dm_lan_peers.h declares this as a FUNCTION returning the table, not a table: the real one lives in
// lan_discovery.m, which this port does not build. Returning NULL means "no LAN hooks registered", which is
// what an offline host has, and the backend already checks for it. Declared here as a function so the caller's
// `dm_lan_hooks()` is a call and not a jump to address 0 - which is what a variable of the same name linked to.
const dm_lan_hooks_t *dm_lan_hooks(void) { return NULL; }
