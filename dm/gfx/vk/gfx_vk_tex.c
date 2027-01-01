// Android port, Vulkan backend: formats, textures, views, samplers and the texture / sampler ID tables (see gfx_vk.h).
//   A texture object's image is found by its storage: textures over the same pool, offset and description share one image (as nvn_mtl.m's storage-sharing
//   table), which is how a render target and the texture a later pass samples it through meet. A packaged texture (packaged layout, CPU-written) is filled
//   from the guest's block-linear bytes (nvn_deswizzle on the CPU into scratch memory, copied in by the upload command buffer) and filled again when the
//   dirty-page tracker saw a write to its pages; any other texture is the GPU's (render targets, images), filled only by GPU work.
//   Version 1 keeps every image in VK_IMAGE_LAYOUT_GENERAL after its first use, ordered by whole-pipeline barriers.
#include "gfx_vk.h"
#include "nvn_tex.h"
#include "../gfx/tex/nvn_deswizzle.h"
#include "nvn_dirty.h"
#include "nvn_aniso.h"
#include "nvn_hmap.h"
#include <string.h>
#define BCDEC_STATIC
#define BCDEC_BC4BC5_PRECISE
#define BCDEC_IMPLEMENTATION
#include "../third_party/bcdec/bcdec.h"
void nvn_dirty_release(const void *addr, size_t len); uint64_t nvn_dirty_released(void); int nvn_dirty_runs(void);int nvn_ft_written(const tex_t *t);

// ---------------- formats ----------------
enum { K_NONE, K_FLOAT, K_INT, K_SINT };
typedef struct { uint16_t vk; uint8_t noalpha, rb, kind; } fent;   // vk: VkFormat (16 bits suffice for the core formats; ASTC / packed extras computed)
#define F(v) {v, 0, 0, K_FLOAT}
#define FX(v) {v, 1, 0, K_FLOAT}
#define U(v) {v, 0, 0, K_INT}
#define UX(v) {v, 1, 0, K_INT}
#define I(v) {v, 0, 0, K_SINT}
#define IX(v) {v, 1, 0, K_SINT}
static const fent FT[0x9D] = {
    [0x01] = F(VK_FORMAT_R8_UNORM), F(VK_FORMAT_R8_SNORM), U(VK_FORMAT_R8_UINT), I(VK_FORMAT_R8_SINT),
    [0x05] = F(VK_FORMAT_R16_SFLOAT), F(VK_FORMAT_R16_UNORM), F(VK_FORMAT_R16_SNORM), U(VK_FORMAT_R16_UINT), I(VK_FORMAT_R16_SINT),
    [0x0A] = F(VK_FORMAT_R32_SFLOAT), U(VK_FORMAT_R32_UINT), I(VK_FORMAT_R32_SINT),
    [0x0D] = F(VK_FORMAT_R8G8_UNORM), F(VK_FORMAT_R8G8_SNORM), U(VK_FORMAT_R8G8_UINT), I(VK_FORMAT_R8G8_SINT),
    [0x11] = F(VK_FORMAT_R16G16_SFLOAT), F(VK_FORMAT_R16G16_UNORM), F(VK_FORMAT_R16G16_SNORM), U(VK_FORMAT_R16G16_UINT), I(VK_FORMAT_R16G16_SINT),
    [0x16] = F(VK_FORMAT_R32G32_SFLOAT), U(VK_FORMAT_R32G32_UINT), I(VK_FORMAT_R32G32_SINT),
    // 0x19-0x24 three-component formats: not sampleable on mobile GPUs (vertex input only, see vk_vertex_format)
    [0x25] = F(VK_FORMAT_R8G8B8A8_UNORM), F(VK_FORMAT_R8G8B8A8_SNORM), U(VK_FORMAT_R8G8B8A8_UINT), I(VK_FORMAT_R8G8B8A8_SINT),
    [0x29] = F(VK_FORMAT_R16G16B16A16_SFLOAT), F(VK_FORMAT_R16G16B16A16_UNORM), F(VK_FORMAT_R16G16B16A16_SNORM), U(VK_FORMAT_R16G16B16A16_UINT), I(VK_FORMAT_R16G16B16A16_SINT),
    [0x2E] = F(VK_FORMAT_R32G32B32A32_SFLOAT), U(VK_FORMAT_R32G32B32A32_UINT), I(VK_FORMAT_R32G32B32A32_SINT),
    [0x31] = U(VK_FORMAT_S8_UINT), F(VK_FORMAT_D16_UNORM), F(VK_FORMAT_X8_D24_UNORM_PACK32), F(VK_FORMAT_D32_SFLOAT), F(VK_FORMAT_D24_UNORM_S8_UINT), F(VK_FORMAT_D32_SFLOAT_S8_UINT),
    [0x37] = FX(VK_FORMAT_R8G8B8A8_SRGB), F(VK_FORMAT_R8G8B8A8_SRGB),
    [0x39] = F(VK_FORMAT_A4B4G4R4_UNORM_PACK16), FX(VK_FORMAT_A1B5G5R5_UNORM_PACK16_KHR), F(VK_FORMAT_A1B5G5R5_UNORM_PACK16_KHR), F(VK_FORMAT_R5G6B5_UNORM_PACK16),
    [0x3D] = F(VK_FORMAT_A2B10G10R10_UNORM_PACK32), U(VK_FORMAT_A2B10G10R10_UINT_PACK32), F(VK_FORMAT_B10G11R11_UFLOAT_PACK32), F(VK_FORMAT_E5B9G9R9_UFLOAT_PACK32),
    [0x41] = F(VK_FORMAT_BC1_RGB_UNORM_BLOCK), F(VK_FORMAT_BC1_RGBA_UNORM_BLOCK), F(VK_FORMAT_BC2_UNORM_BLOCK), F(VK_FORMAT_BC3_UNORM_BLOCK),
             F(VK_FORMAT_BC1_RGB_SRGB_BLOCK), F(VK_FORMAT_BC1_RGBA_SRGB_BLOCK), F(VK_FORMAT_BC2_SRGB_BLOCK), F(VK_FORMAT_BC3_SRGB_BLOCK),
    [0x49] = F(VK_FORMAT_BC4_UNORM_BLOCK), F(VK_FORMAT_BC4_SNORM_BLOCK), F(VK_FORMAT_BC5_UNORM_BLOCK), F(VK_FORMAT_BC5_SNORM_BLOCK),
             F(VK_FORMAT_BC7_UNORM_BLOCK), F(VK_FORMAT_BC7_SRGB_BLOCK), F(VK_FORMAT_BC6H_SFLOAT_BLOCK), F(VK_FORMAT_BC6H_UFLOAT_BLOCK),
    // *_UI2F / *_I2F: integer storage read as float without normalization = Vulkan's scaled formats
    [0x51] = F(VK_FORMAT_R8_USCALED), F(VK_FORMAT_R8_SSCALED), F(VK_FORMAT_R16_USCALED), F(VK_FORMAT_R16_SSCALED), U(VK_FORMAT_R32_UINT), I(VK_FORMAT_R32_SINT),
    [0x57] = F(VK_FORMAT_R8G8_USCALED), F(VK_FORMAT_R8G8_SSCALED), F(VK_FORMAT_R16G16_USCALED), F(VK_FORMAT_R16G16_SSCALED), U(VK_FORMAT_R32G32_UINT), I(VK_FORMAT_R32G32_SINT),
    [0x63] = F(VK_FORMAT_R8G8B8A8_USCALED), F(VK_FORMAT_R8G8B8A8_SSCALED), F(VK_FORMAT_R16G16B16A16_USCALED), F(VK_FORMAT_R16G16B16A16_SSCALED), U(VK_FORMAT_R32G32B32A32_UINT), I(VK_FORMAT_R32G32B32A32_SINT),
    [0x69] = F(VK_FORMAT_A2B10G10R10_SNORM_PACK32), I(VK_FORMAT_A2B10G10R10_SINT_PACK32), F(VK_FORMAT_A2B10G10R10_USCALED_PACK32), F(VK_FORMAT_A2B10G10R10_SSCALED_PACK32),
    [0x6D] = FX(VK_FORMAT_R8G8B8A8_UNORM), FX(VK_FORMAT_R8G8B8A8_SNORM), UX(VK_FORMAT_R8G8B8A8_UINT), IX(VK_FORMAT_R8G8B8A8_SINT),
    [0x71] = FX(VK_FORMAT_R16G16B16A16_SFLOAT), FX(VK_FORMAT_R16G16B16A16_UNORM), FX(VK_FORMAT_R16G16B16A16_SNORM), UX(VK_FORMAT_R16G16B16A16_UINT), IX(VK_FORMAT_R16G16B16A16_SINT),
    [0x76] = FX(VK_FORMAT_R32G32B32A32_SFLOAT), UX(VK_FORMAT_R32G32B32A32_UINT), IX(VK_FORMAT_R32G32B32A32_SINT),
    [0x95] = F(VK_FORMAT_B5G6R5_UNORM_PACK16), FX(VK_FORMAT_A1R5G5B5_UNORM_PACK16), F(VK_FORMAT_A1R5G5B5_UNORM_PACK16), F(VK_FORMAT_R5G5B5A1_UNORM_PACK16),
    [0x99] = FX(VK_FORMAT_B8G8R8A8_UNORM), F(VK_FORMAT_B8G8R8A8_UNORM), FX(VK_FORMAT_B8G8R8A8_SRGB), F(VK_FORMAT_B8G8R8A8_SRGB),
};
static vkfmt_t g_fmt[0x9D]; static uint8_t g_fmt_done[0x9D];
// BC decoded on the CPU: what each BC format decodes into (dec 1 BC1 RGB, 2 BC1, 3 BC2, 4 BC3, 5 / 6 BC4 unsigned / signed, 7 / 8 BC5, 9 / 10 BC6H unsigned / signed, 11 BC7)
static void bc_target(vkfmt_t *o) {
    int srgb = o->vk == VK_FORMAT_BC1_RGB_SRGB_BLOCK || o->vk == VK_FORMAT_BC1_RGBA_SRGB_BLOCK || o->vk == VK_FORMAT_BC2_SRGB_BLOCK || o->vk == VK_FORMAT_BC3_SRGB_BLOCK || o->vk == VK_FORMAT_BC7_SRGB_BLOCK;
    VkFormat rgba = srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
    switch (o->vk) {
    case VK_FORMAT_BC1_RGB_UNORM_BLOCK: case VK_FORMAT_BC1_RGB_SRGB_BLOCK: o->dec = 1; o->vk = rgba; o->dbpp = 4; break;
    case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: case VK_FORMAT_BC1_RGBA_SRGB_BLOCK: o->dec = 2; o->vk = rgba; o->dbpp = 4; break;
    case VK_FORMAT_BC2_UNORM_BLOCK: case VK_FORMAT_BC2_SRGB_BLOCK: o->dec = 3; o->vk = rgba; o->dbpp = 4; break;
    case VK_FORMAT_BC3_UNORM_BLOCK: case VK_FORMAT_BC3_SRGB_BLOCK: o->dec = 4; o->vk = rgba; o->dbpp = 4; break;
    // Expand unsigned RGTC to RGBA8 instead of R8/RG8: BOTW views these
    // one/two-channel textures through swizzles such as (ONE,ONE,ONE,R); some
    // drivers do not reliably apply component swizzles to single-channel
    // CPU-decoded images. Keep signed RGTC on its mandatory sampled formats.
    case VK_FORMAT_BC4_UNORM_BLOCK: o->dec = 5; o->vk = VK_FORMAT_R8G8B8A8_UNORM; o->dbpp = 4; break;
    case VK_FORMAT_BC4_SNORM_BLOCK: o->dec = 6; o->vk = VK_FORMAT_R8_SNORM; o->dbpp = 1; break;
    case VK_FORMAT_BC5_UNORM_BLOCK: o->dec = 7; o->vk = VK_FORMAT_R8G8B8A8_UNORM; o->dbpp = 4; break;
    case VK_FORMAT_BC5_SNORM_BLOCK: o->dec = 8; o->vk = VK_FORMAT_R8G8_SNORM; o->dbpp = 2; break;
    case VK_FORMAT_BC6H_UFLOAT_BLOCK: o->dec = 9; o->vk = VK_FORMAT_R16G16B16A16_SFLOAT; o->dbpp = 8; break;
    case VK_FORMAT_BC6H_SFLOAT_BLOCK: o->dec = 10; o->vk = VK_FORMAT_R16G16B16A16_SFLOAT; o->dbpp = 8; break;
    default: o->dec = 11; o->vk = rgba; o->dbpp = 4; break;   // BC7
    }
}
// Decodes one 4x4 BC block into t: 4 rows of 4 texels, up to 8 bytes each (BC6H decodes to RGB16F, widened to RGBA16F)
static void bc_decode_block(const vkfmt_t *f, const uint8_t *b, uint8_t *t) {
    switch (f->dec) {
    case 1: case 2: bcdec_bc1(b, t, 16); if (f->dec == 1) for (int i = 0; i < 16; i++) t[i * 4 + 3] = 255; break;   // BC1 RGB: no alpha
    case 3: bcdec_bc2(b, t, 16); break;
    case 4: bcdec_bc3(b, t, 16); break;
    case 5: {
        uint8_t r[16]; bcdec_bc4(b, r, 4, 0);
        for (int i = 0; i < 16; i++) { t[i * 4] = r[i]; t[i * 4 + 1] = 0; t[i * 4 + 2] = 0; t[i * 4 + 3] = 255; }
        break; }
    case 6: bcdec_bc4(b, t, 4, 1); break;
    case 7: {
        uint8_t rg[32]; bcdec_bc5(b, rg, 8, 0);
        for (int i = 0; i < 16; i++) { t[i * 4] = rg[i * 2]; t[i * 4 + 1] = rg[i * 2 + 1]; t[i * 4 + 2] = 0; t[i * 4 + 3] = 255; }
        break; }
    case 8: bcdec_bc5(b, t, 8, 1); break;
    case 9: case 10: {
        uint16_t h3[16 * 3]; bcdec_bc6h_half(b, h3, 12, f->dec == 10);
        for (int i = 0; i < 16; i++) { uint16_t px[4] = {h3[i * 3], h3[i * 3 + 1], h3[i * 3 + 2], 0x3c00}; memcpy(t + i * 8, px, 8); }   // alpha 1.0
        break; }
    default: bcdec_bc7(b, t, 16); break;
    }
}
static void bc_put_block(const vkfmt_t *f, const uint8_t *t, uint8_t *dst, size_t row, uint32_t w, uint32_t h, uint32_t x0, uint32_t y0) {
    uint32_t cw = w - x0 < 4 ? w - x0 : 4, ch = h - y0 < 4 ? h - y0 : 4;
    for (uint32_t r = 0; r < ch; r++) memcpy(dst + (size_t)(y0 + r) * row + (size_t)x0 * f->dbpp, t + r * 4 * f->dbpp, (size_t)cw * f->dbpp);
}
// Decodes BC blocks (rows of whole blocks pitch bytes apart, (h + 3) / 4 rows a slice, z slices) into w x h x z texels of f->vk, rows of w * f->dbpp bytes
static void bc_decode(const vkfmt_t *f, const uint8_t *src, size_t pitch, uint32_t w, uint32_t h, uint32_t z, uint8_t *dst) {
    uint32_t bx = (w + 3) / 4, by = (h + 3) / 4; size_t row = (size_t)w * f->dbpp;
    uint8_t t[4 * 4 * 8];
    for (uint32_t s = 0; s < z; s++) for (uint32_t y = 0; y < by; y++) for (uint32_t x = 0; x < bx; x++) {
        const uint8_t *b = src + ((size_t)s * by + y) * pitch + (size_t)x * f->bpb;
        bc_decode_block(f, b, t);
        bc_put_block(f, t, dst + (size_t)s * h * row, row, w, h, x * 4, y * 4);
    }
}
void vk_bc_decode(const vkfmt_t *f, const uint8_t *src, size_t pitch, uint32_t w, uint32_t h, uint32_t z, uint8_t *dst) { bc_decode(f, src, pitch, w, h, z, dst); }
static pthread_mutex_t g_fmt_mu = PTHREAD_MUTEX_INITIALIZER;
const vkfmt_t *vk_fmt(int f) {
    if (f <= 0 || f >= 0x9D) return NULL;
    if (__atomic_load_n(&g_fmt_done[f], __ATOMIC_ACQUIRE)) return g_fmt[f].kind ? &g_fmt[f] : NULL;   // made already: no lock (the replay looks formats up for every texture it binds)
    pthread_mutex_lock(&g_fmt_mu);
    if (!g_fmt_done[f]) {
        vkfmt_t *o = &g_fmt[f]; memset(o, 0, sizeof *o);
        fent e = FT[f];
        if (f >= 0x79 && f <= 0x94) { int k = (f - 0x79) % 14; e = (fent){(uint16_t)(VK_FORMAT_ASTC_4x4_UNORM_BLOCK + 2 * k + (f >= 0x87)), 0, 0, K_FLOAT}; }
        if (e.vk) {
            int bw, bh; o->bpb = (uint8_t)nvn_fmt_bpb(f, &bw, &bh); o->bw = (uint8_t)bw; o->bh = (uint8_t)bh;
            o->vk = (VkFormat)(e.vk == (uint16_t)VK_FORMAT_A1B5G5R5_UNORM_PACK16_KHR ? VK_FORMAT_A1B5G5R5_UNORM_PACK16_KHR : e.vk);
            if (f == 0x33) {   // DEPTH24: X8_D24 where the device renders to it, else D32
                VkFormatProperties fp; vkGetPhysicalDeviceFormatProperties(V.pd, VK_FORMAT_X8_D24_UNORM_PACK32, &fp);
                if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) o->vk = VK_FORMAT_D32_SFLOAT;
            }
            if (f == 0x31) {   // STENCIL8 alone: a combined format where the device has no S8 attachments
                VkFormatProperties fp; vkGetPhysicalDeviceFormatProperties(V.pd, VK_FORMAT_S8_UINT, &fp);
                if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) o->vk = VK_FORMAT_D24_UNORM_S8_UINT;
            }
#if defined(DM_OHOS)
            // Maleoon 935 (vendor 0x19e5, device 0x20021000) advertises X8_D24 (0x33), D32_SFLOAT (0x34), and
            // D32_SFLOAT_S8_UINT (0x36) as depth-stencil attachments, yet vkCreateGraphicsPipelines fails (-1) with
            // them. Downgrade to D24_UNORM_S8_UINT only on Maleoon 935 (or when DM_VK_FORCE_D24S8=1), keeping native
            // D32_SFLOAT[_S8_UINT] reversed-Z precision on Maleoon 910 (DM_VK_FORCE_D24S8=0 disables).
            if (V.props.vendorID == 0x19e5u && (f == 0x33 || f == 0x34 || f == 0x36)) {
                const char *e = getenv("DM_VK_FORCE_D24S8");
                int allow = !(e && !atoi(e));
                int force_d24s8 = (e && atoi(e) > 0) || V.props.deviceID == 0x20021000u;
                if (allow && force_d24s8) {
                    VkFormatProperties fp; vkGetPhysicalDeviceFormatProperties(V.pd, VK_FORMAT_D24_UNORM_S8_UINT, &fp);
                    if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
                        VKLOG("Maleoon depth format %#x (VkFormat %d) -> VK_FORMAT_D24_UNORM_S8_UINT", f, o->vk);
                        o->vk = VK_FORMAT_D24_UNORM_S8_UINT;
                    }
                }
            }
#endif
            o->depth = f >= 0x32 && f <= 0x36; o->stencil = f == 0x31 || f == 0x35 || f == 0x36 || (f == 0x31);
            o->compressed = o->bw > 1 || o->bh > 1;
            o->is_int = e.kind == K_INT || e.kind == K_SINT; o->is_sint = e.kind == K_SINT; o->kind = 1;
            o->swz = (VkComponentMapping){VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, e.noalpha ? VK_COMPONENT_SWIZZLE_ONE : VK_COMPONENT_SWIZZLE_IDENTITY};
            if (o->compressed && o->vk >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && o->vk <= VK_FORMAT_BC7_SRGB_BLOCK && !V.has_bc) {
                // no BC on the device (the Adreno 618 / 619 drivers of 2021, 512.530): an uncompressed image the CPU decodes into (bc_decode), 4 to 8 times the memory
                VkFormat bc = o->vk; bc_target(o); o->compressed = 0;
                VKLOG("texture format %#x (VkFormat %d): the device has no BC textures, decoded on the CPU into VkFormat %d", f, bc, o->vk);
            }
            if (o->vk >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && o->vk <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK && !V.has_astc) {
                o->kind = 0;   // said once per format: these textures went missing with nothing in the log
                VKLOG("[RED] texture format %#x (VkFormat %d) needs ASTC (textureCompressionASTC_LDR), which the device lacks: textures in it are not drawn", f, o->vk);
            }
        }
        __atomic_store_n(&g_fmt_done[f], 1, __ATOMIC_RELEASE);   // published once complete
    }
    pthread_mutex_unlock(&g_fmt_mu);
    return g_fmt[f].kind ? &g_fmt[f] : NULL;
}
static VkImageAspectFlags aspect_of(const vkfmt_t *f) {
    if (f->vk == VK_FORMAT_S8_UINT) return VK_IMAGE_ASPECT_STENCIL_BIT;
    if (f->depth || f->stencil) return VK_IMAGE_ASPECT_DEPTH_BIT | (f->vk == VK_FORMAT_D24_UNORM_S8_UINT || f->vk == VK_FORMAT_D32_SFLOAT_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
    return VK_IMAGE_ASPECT_COLOR_BIT;
}

// ---------------- images ----------------
static unsigned layers_of(const nvn_texdesc *d) { return d->target == 4 || d->target == 9 ? (d->depth ? d->depth : 1) : d->target == 8 ? 6 : d->target == 3 ? (d->height ? d->height : 1) : 1; }
static VkImageViewType vtype_of(int target) {
    switch (target) {
    case 0: return VK_IMAGE_VIEW_TYPE_1D; case 3: return VK_IMAGE_VIEW_TYPE_1D_ARRAY; case 2: return VK_IMAGE_VIEW_TYPE_3D;
    case 4: case 6: return VK_IMAGE_VIEW_TYPE_2D_ARRAY; case 8: return VK_IMAGE_VIEW_TYPE_CUBE; case 9: return VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    default: return VK_IMAGE_VIEW_TYPE_2D;
    }
}
// storage key: textures with the same pool, offset and description share one image
typedef struct { uint64_t pool; int64_t off; nvn_texdesc d; } akey;
static nvn_hmap g_by_key = {.klen = sizeof(akey)};     // akey → vkimg_t*
static nvn_hmap g_by_serial = {.klen = sizeof(uint64_t)};  // serial → vkimg_t* (images with no storage key: no pool memory)
static pthread_mutex_t g_img_mu = PTHREAD_MUTEX_INITIALIZER;
// The sRGB / UNORM twin of a format (uncompressed colour targets, BC1/2/3/7, and ASTC LDR/sRGB pairs), VK_FORMAT_UNDEFINED when it has none.
static VkFormat srgb_twin(VkFormat f) {
    if (f >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && f <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK) {
        int off = (int)f - (int)VK_FORMAT_ASTC_4x4_UNORM_BLOCK;
        return (VkFormat)((int)VK_FORMAT_ASTC_4x4_UNORM_BLOCK + (off ^ 1));
    }
    switch (f) {
    case VK_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_SRGB; case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_SRGB; case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
    case VK_FORMAT_A8B8G8R8_UNORM_PACK32: return VK_FORMAT_A8B8G8R8_SRGB_PACK32; case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return VK_FORMAT_A8B8G8R8_UNORM_PACK32;
    case VK_FORMAT_BC1_RGB_UNORM_BLOCK: return VK_FORMAT_BC1_RGB_SRGB_BLOCK; case VK_FORMAT_BC1_RGB_SRGB_BLOCK: return VK_FORMAT_BC1_RGB_UNORM_BLOCK;
    case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: return VK_FORMAT_BC1_RGBA_SRGB_BLOCK; case VK_FORMAT_BC1_RGBA_SRGB_BLOCK: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    case VK_FORMAT_BC2_UNORM_BLOCK: return VK_FORMAT_BC2_SRGB_BLOCK; case VK_FORMAT_BC2_SRGB_BLOCK: return VK_FORMAT_BC2_UNORM_BLOCK;
    case VK_FORMAT_BC3_UNORM_BLOCK: return VK_FORMAT_BC3_SRGB_BLOCK; case VK_FORMAT_BC3_SRGB_BLOCK: return VK_FORMAT_BC3_UNORM_BLOCK;
    case VK_FORMAT_BC7_UNORM_BLOCK: return VK_FORMAT_BC7_SRGB_BLOCK; case VK_FORMAT_BC7_SRGB_BLOCK: return VK_FORMAT_BC7_UNORM_BLOCK;
    default: return VK_FORMAT_UNDEFINED;
    }
}
// Canonicalize NVN sRGB formats to their linear twin for storage-key sharing (upstream 8106f7268):
// both uncompressed (RGBA8/RGBX8/BGRA8/BGRX8) and compressed (BC1/2/3/7 + 14 ASTC pairs) share one mutable VkImage.
static int nvn_srgb_canonical(int fmt) {
    if (fmt >= 0x87 && fmt <= 0x94) return fmt - 14;   // ASTC 4x4..12x12 sRGB -> UNORM
    switch (fmt) {
    case 0x37: return 0x6D;   // RGBX8_SRGB -> RGBX8_UNORM
    case 0x38: return 0x25;   // RGBA8_SRGB -> RGBA8_UNORM
    case 0x9B: return 0x99;   // BGRX8_SRGB -> BGRX8_UNORM
    case 0x9C: return 0x9A;   // BGRA8_SRGB -> BGRA8_UNORM
    case 0x45: return 0x41;   // BC1_RGB_SRGB -> BC1_RGB_UNORM
    case 0x46: return 0x42;   // BC1_RGBA_SRGB -> BC1_RGBA_UNORM
    case 0x47: return 0x43;   // BC2_SRGB -> BC2_UNORM
    case 0x48: return 0x44;   // BC3_SRGB -> BC3_UNORM
    case 0x4E: return 0x4D;   // BC7_SRGB -> BC7_UNORM
    default: return fmt;
    }
}
// DM_VK_UBWC (start-up, bits): 1, uncompressed colour images get a format list (their format and its sRGB twin) instead of a free MUTABLE_FORMAT, which Adreno
// needs to keep UBWC framebuffer compression; views in another format then use the image's own (vk_tex_view). 2, depth / stencil images are made without
// MUTABLE_FORMAT and EXTENDED_USAGE (their views always take the image's own format). Unicorn Overlord on an Adreno 730: 1 cut GPU time by 35-40%; Super Mario
// Bros. Wonder's world map on an Adreno 830 took 8.7-8.9 ms of GPU a frame instead of 11.8 (1 alone: 9.5-10.0 ms). Xenoblade Chronicles 3, Graveyard Keeper 2,
// Advance Wars and DKCR drew the same pictures.
//   UBWC is Adreno's compression, so only Qualcomm devices get bit 1 by default; every other GPU gets 2. On Maleoon 910 bit 1 made colour views fall back to
// the image's own format, and BOTW's whole 3D picture came out as a grid of yellow / magenta squares: with DM_VK_UBWC=2 (bit 1 off, depth untouched) or 0 the
// squares are gone (same scene, three frames each, verified on the device). A colour view in another format than the image's and its twin is logged [RED]
// (vk_tex_view): on Adreno such a game wants DM_VK_UBWC=2 (or 0) in its profile, which this default no longer forces on other vendors.
#define UBWC_QUALCOMM_VENDOR_ID 0x5143u
static int ubwc_mode(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("DM_VK_UBWC");
        // vk_init() fills V.props before any image can be made (img_new needs V.dev). The chosen
        // value is logged once so a device's effective mode is visible in its startup log.
        v = e ? atoi(e) : (V.props.vendorID == UBWC_QUALCOMM_VENDOR_ID ? 3 : 2);
        VKLOG("UBWC format list: colour %s, depth %s (vendor %#x, DM_VK_UBWC %s)",
              v & 1 ? "on" : "off", v & 2 ? "on" : "off", V.props.vendorID, e ? e : "default");
    }
    return v;
}
static int bc_mip_skip(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("DM_VK_BC_MIP_SKIP");
#if defined(DM_OHOS)
        v = e ? atoi(e) : 1;
#else
        v = e ? atoi(e) : 0;
#endif
    }
    return v;
}
static vkimg_t *img_new(const tex_t *t, const vkfmt_t *f) {
    vkimg_t *im = calloc(1, sizeof *im);
    const nvn_texdesc *d = &t->d;
    im->w = d->width ? d->width : 1; im->h = d->target == 0 || d->target == 3 ? 1 : (d->height ? d->height : 1);
    im->d = d->target == 2 ? (d->depth ? d->depth : 1) : 1; im->layers = layers_of(d);
    im->levels = d->levels ? d->levels : 1; im->samples = d->samples > 1 ? d->samples : 1; im->target = d->target; im->nvn_format = d->format;
    // On OHOS/Maleoon, Switch 2 titles stream 1-2 GB of mipmapped BC/ASTC textures while guest RAM
    // already holds 4+ GB, pushing AnonPage + GL past HarmonyOS's ~7.3 GB RSS_THRESHOLD_KILLER.
    // Drop mip 0 on large mipmapped compressed textures (both CPU-decoded BC and ASTC) >= 512x512
    // so GL texture VRAM drops ~4x (matching phone screen density) with faster decode and bandwidth.
    static uint64_t bc_min_px = 0;
    if (!bc_min_px) {
        const char *em = getenv("DM_VK_BC_MIP_MIN");
#if defined(DM_OHOS)
        uint64_t side = (em && atoi(em) > 0) ? (uint64_t)atoi(em) : 512ull;
        bc_min_px = side * side;
#else
        bc_min_px = (em && atoi(em) > 0) ? (uint64_t)atoi(em) * (uint64_t)atoi(em) : (2048ull * 1024ull);
#endif
    }
#if defined(DM_OHOS)
    int mip_cand = (f->dec || f->compressed) && !f->depth && !f->stencil;
#else
    int mip_cand = f->dec != 0;
#endif
    if (mip_cand && bc_mip_skip() > 0 && im->levels > 1 && im->samples <= 1 &&
        !(d->flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET | NVN_TEXTURE_FLAGS_COMPRESSIBLE)) &&
        (uint64_t)im->w * im->h * (im->layers > 1 ? im->layers : 1) >= bc_min_px) {
        im->mip_skip = 1;
        im->w = im->w > 1 ? im->w >> 1 : 1;
        im->h = im->h > 1 ? im->h >> 1 : 1;
        im->d = im->d > 1 ? im->d >> 1 : 1;
        im->levels--;
    }
    im->fmt = f->vk; im->vtype = vtype_of(d->target); im->aspect = aspect_of(f);
    VkFormatProperties fp; vkGetPhysicalDeviceFormatProperties(V.pd, f->vk, &fp);
    VkImageUsageFlags u = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) u |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) u |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
#if defined(DM_OHOS)
    // Switch 2 (Ounce) compute shaders (e.g., AV1 YUV->RGB 49dff010b9832251) bind textures with flags=0 as storage images;
    // Maleoon silently drops OpImageWrite when VK_IMAGE_USAGE_STORAGE_BIT is absent from the image or view.
    if (im->samples <= 1 && (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) u |= VK_IMAGE_USAGE_STORAGE_BIT;
#else
    if ((d->flags & NVN_TEXTURE_FLAGS_IMAGE) && (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) u |= VK_IMAGE_USAGE_STORAGE_BIT;
#endif
    // a block-compressed texture can be drawn into through a view in the uncompressed format of its block size (Mario Kart 8 Deluxe writes BC3 blocks into its
    // reflection cubemaps through RGBA32UI views): with EXTENDED_USAGE the image may carry a usage its own format lacks, and an attachment view needs it on the image
    if (f->compressed && !f->dec && (f->bpb == 16 || f->bpb == 8)) { VkFormatProperties up; vkGetPhysicalDeviceFormatProperties(V.pd, f->bpb == 16 ? VK_FORMAT_R32G32B32A32_UINT : VK_FORMAT_R32G32_UINT, &up);
        if (up.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) u |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT; }
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL,
        // a square 2D array of 6n layers too: shaders read one as a cube (Pokémon Legends: Arceus's reflection probes; the view was refused by the validation layer without the flag)
        VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT | (d->target == 8 || d->target == 9 || (d->target == 4 && im->layers >= 6 && im->layers % 6 == 0 && im->w == im->h && im->samples <= 1) ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0) |
        (d->target == 2 ? VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT : 0) | (f->compressed ? VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT : 0),
        d->target == 2 ? VK_IMAGE_TYPE_3D : d->target == 0 || d->target == 3 ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D, f->vk,
        {im->w, im->h, im->d}, im->levels, im->layers, (VkSampleCountFlagBits)im->samples, VK_IMAGE_TILING_OPTIMAL, u, VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
    if (im->samples > 1) ci.flags &= ~(VkImageCreateFlags)VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
    VkFormat fl[2] = {f->vk, srgb_twin(f->vk)}; VkImageFormatListCreateInfo fli = {VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, NULL, fl[1] ? 2u : 1u, fl};
    // DM_VK_FIXED_FMT (start-up, diagnostic) on B10G11R11 colour targets only (BOTW's scene/fog MRT):
    //   1 = the plain format-list path (drops MUTABLE_FORMAT|EXTENDED_USAGE) — reproduces Maleoon's yellow/magenta view fallback;
    //   2 = drop EXTENDED_USAGE alone, keep MUTABLE_FORMAT and no format list — tests whether EXTENDED_USAGE corrupts the tile store.
    static int fixed_fmt_knob = -1;
    if (fixed_fmt_knob < 0) { const char *e = getenv("DM_VK_FIXED_FMT"); fixed_fmt_knob = e ? atoi(e) : 0; }
    int is_122c = f->vk == VK_FORMAT_B10G11R11_UFLOAT_PACK32 && im->aspect == VK_IMAGE_ASPECT_COLOR_BIT;
    int force_fixed = fixed_fmt_knob == 1 && is_122c;
    if (!f->compressed && ((ubwc_mode() & (im->aspect == VK_IMAGE_ASPECT_COLOR_BIT ? 1 : 2)) || force_fixed)) {   // (a depth format has no twin: a list of itself, no MUTABLE_FORMAT)
        im->fixed_fmt = 1; im->fmt2 = fl[1]; ci.pNext = &fli;
        ci.flags &= ~(VkImageCreateFlags)VK_IMAGE_CREATE_EXTENDED_USAGE_BIT; if (!fl[1]) ci.flags &= ~(VkImageCreateFlags)VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    }
    if (fixed_fmt_knob == 2 && is_122c && !f->compressed) ci.flags &= ~(VkImageCreateFlags)VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
    im->usage = ci.usage; im->cflags = ci.flags;
    VkResult r = vkCreateImage(V.dev, &ci, NULL, &im->img);
    if (r && f->compressed && (ci.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) {   // the driver refused the attachment usage on a compressed image: as before, without it
        VKRED_ONCE(96, "compressed image format %#x refused colour-attachment usage (%d): created without it", d->format, r);
        ci.usage &= ~(VkImageUsageFlags)VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT; im->usage = ci.usage; r = vkCreateImage(V.dev, &ci, NULL, &im->img); }
    if (r) { VKRED_ONCE(10, "vkCreateImage failed (%d): %ux%ux%u format %#x (vk %d) target %d levels %u layers %u samples %u", r, im->w, im->h, im->d, d->format, f->vk, d->target, im->levels, im->layers, im->samples); free(im); return NULL; }
    VkMemoryRequirements req; vkGetImageMemoryRequirements(V.dev, im->img, &req);
    if ((ci.usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) && im->w >= 256) { static int n; if (n++ < 16)   // UBWC check: a compressed target takes room for its metadata
        VKLOG("target %ux%u format %d%s: %llu bytes", im->w, im->h, f->vk, im->fixed_fmt ? " (format-listed)" : "", (unsigned long long)req.size); }
    VkDeviceSize moff; uint32_t mtype = vk_mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    uint64_t actual_alloc = req.size;
    if (!(im->mem = vk_image_memory(&req, mtype, &moff, &im->sub, &actual_alloc))) {
        VKRED_ONCE(11, "image memory allocation failed (%llu bytes)", (unsigned long long)req.size); vkDestroyImage(V.dev, im->img, NULL); free(im); return NULL; }
    VKCHK(vkBindImageMemory(V.dev, im->img, im->mem, moff));
    im->alloc_size = actual_alloc;
    im->mem_type = mtype;
    im->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    return im;
}
#if defined(DM_OHOS)
static int defer_zero_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("DM_VK_DEFER_ZERO"); on = !(e && !atoi(e)); }
    return on;
}
void vk_tex_prepare_rt(VkCommandBuffer cb, vkimg_t *im) {
    if (im->layout == VK_IMAGE_LAYOUT_GENERAL) return;
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, im->img, {im->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    im->layout = VK_IMAGE_LAYOUT_GENERAL;
}
void vk_tex_prepare(VkCommandBuffer cb, vkimg_t *im) {
    vk_tex_prepare_rt(cb, im);
    if (im->zero_pending) {
        im->zero_pending = 0;
        if (im->aspect == VK_IMAGE_ASPECT_COLOR_BIT && (im->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
            VkClearColorValue z = {{0, 0, 0, 0}};
            VkImageSubresourceRange sr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, im->levels, 0, im->layers};
            vkCmdClearColorImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &sr);
            vk_img_barrier_all(cb);
        }
    }
}
void vk_tex_mark_write(vkimg_t *im) {
    if (!im) return;
    uint64_t mtl_active_fence(void);
    im->gpu_w = 1;
    im->write_fence = mtl_active_fence();
}
#else
void vk_tex_prepare(VkCommandBuffer cb, vkimg_t *im) {
    if (im->layout == VK_IMAGE_LAYOUT_GENERAL) return;
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, im->img, {im->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    im->layout = VK_IMAGE_LAYOUT_GENERAL;
}
#endif
// Upload a packaged texture from guest memory: each level and layer deswizzled into scratch memory, copied in by the upload command buffer
uint64_t g_pkg_n, g_pkg_bytes, g_pkg_ns;   // packaged texture uploads: count, bytes, CPU time (the replay's per-frame line)
uint64_t g_pkg_prot_ns, g_pkg_prot_n, g_pkg_desw_ns, g_pkg_copy_ns;   // diagnostic breakdown: nvn_dirty_protect, deswizzle, upload cmd recording
uint64_t g_pkg_hash_ns, g_pkg_dec_ns;   // diagnostic breakdown: content hash in pkg_watch_add, bc_decode in pkg_upload_
static inline uint64_t pkg_ns_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
// Incremental CPU decode of a BC packaged texture (FFT battle: a 520x388 BC7 texture is rewritten and re-uploaded every few
// frames; decoding its 12,610 blocks from scratch took ~8 ms an upload, 2-3 ms of the replay thread a frame). The image keeps
// the source blocks and the decoded image of its last upload: on a re-upload only the blocks whose bytes differ are decoded
// into the kept image, and a re-upload whose blocks are all unchanged is skipped (returns 2). For single-level single-layer
// textures whose decoded image fits in 4 MB. 1 = decoded into *img_out, 0 = full decode (no cache / not applicable).
static void bc_cache_reset(vkimg_t *im) { free(im->bc_src); free(im->bc_img); im->bc_src = im->bc_img = NULL; im->bc_src_len = 0; im->bc_w = im->bc_h = 0; }
static int bc_decode_inc(vkimg_t *im, uint64_t ser, const vkfmt_t *f, const uint8_t *blocks, size_t pitch, uint32_t w, uint32_t h, size_t slab, size_t up_slab, uint8_t **img_out) {
    if (!f->dec || !f->bpb) return 0;
    if (!im->bc_src || im->bc_src_len != slab || im->bc_w != w || im->bc_h != h) {
        if (slab > (16u << 20) || up_slab > (48u << 20)) return 0;   // big enough for FFT's 9.8 MB -> 35 MB BC7 world map atlas: re-uploads then decode only changed blocks
        uint8_t *s = malloc(slab), *d = malloc(up_slab);
        if (!s || !d) { free(s); free(d); return 0; }
        bc_cache_reset(im);
        im->bc_src = s; im->bc_img = d; im->bc_src_len = slab; im->bc_w = w; im->bc_h = h;
        memcpy(s, blocks, slab);
        uint64_t t0 = pkg_ns_now();
        bc_decode(f, blocks, pitch, w, h, 1, d);
        g_pkg_dec_ns += pkg_ns_now() - t0;
        *img_out = d;
        return 1;
    }
    uint8_t *prev = im->bc_src, *img = im->bc_img; uint32_t bx = (w + 3) / 4, by = (h + 3) / 4;
    size_t bpb = f->bpb, row = (size_t)w * f->dbpp;
    uint32_t changed = 0; uint8_t t[4 * 4 * 8];
    uint64_t t0 = pkg_ns_now();
    for (uint32_t y = 0; y < by; y++) for (uint32_t x = 0; x < bx; x++) {
        const uint8_t *b = blocks + (size_t)y * pitch + (size_t)x * bpb;
        uint8_t *pb = prev + (size_t)y * pitch + (size_t)x * bpb;
        if (!memcmp(b, pb, bpb)) continue;
        memcpy(pb, b, bpb); changed++;
        bc_decode_block(f, b, t);
        bc_put_block(f, t, img, row, w, h, x * 4, y * 4);
    }
    uint64_t dt = pkg_ns_now() - t0; g_pkg_dec_ns += dt;
    static int on = -1; if (on < 0) { const char *e = getenv("DM_VK_PKG_PROF"); on = e && atoi(e); }
    if (on) { static int n, nu; if ((changed && n < 60) || (!changed && nu < 40)) {
        if (changed) n++; else nu++;
        VKLOG("pkg inc: ser=%llu %ux%u: %u of %u blocks changed, %.2f ms%s", (unsigned long long)ser, w, h, changed, bx * by, dt * 1e-6, changed ? "" : " (unchanged, upload skipped)"); } }
    if (!changed) return 2;
    *img_out = img;
    return 1;
}
// DM_VK_PKG_PROF=1 (diagnostic): the packaged uploads of the last 300 presents by caller, with the costliest textures:
// what a battle keeps re-uploading (and what slows the replay thread / flickers on screen) is named there.
enum { PKG_WHY_FIRST = 0, PKG_WHY_SPARSE, PKG_WHY_BIND_DIRTY, PKG_WHY_WATCH_STAMP, PKG_WHY_WATCH_HASH, PKG_WHY_WATCH_BIG, PKG_WHY_N };
static const char *const g_pkg_why_nm[PKG_WHY_N] = {"first", "sparse", "bind-dirty", "watch-stamp", "watch-hash", "watch-big"};
enum { PKG_TOP = 16 };
static uint64_t g_pw_n[PKG_WHY_N], g_pw_bytes[PKG_WHY_N], g_pw_ns[PKG_WHY_N];
static struct { uint64_t ser, bytes, ns; uint32_t w, h, fmt, why, n; } g_ptop[PKG_TOP];
static void pkg_prof_note(int why, const tex_t *t, uint64_t bytes, uint64_t ns) {
    static int on = -1; if (on < 0) { const char *e = getenv("DM_VK_PKG_PROF"); on = e && atoi(e); } if (!on || why < 0 || why >= PKG_WHY_N) return;
    g_pw_n[why]++; g_pw_bytes[why] += bytes; g_pw_ns[why] += ns;
    int slot = -1, worst = 0;
    for (int i = 0; i < PKG_TOP; i++) {
        if (g_ptop[i].ser == t->serial && g_ptop[i].ser) { slot = i; break; }
        if (!g_ptop[i].ser) { slot = i; break; }
        if (g_ptop[i].ns > g_ptop[worst].ns) worst = i;
    }
    if (slot < 0) { if (ns <= g_ptop[worst].ns) return; slot = worst; g_ptop[slot].ser = 0; }
    if (g_ptop[slot].ser != t->serial) memset(&g_ptop[slot], 0, sizeof g_ptop[slot]);
    g_ptop[slot].ser = t->serial; g_ptop[slot].w = t->d.width; g_ptop[slot].h = t->d.height; g_ptop[slot].fmt = t->d.format; g_ptop[slot].why = (uint32_t)why;
    g_ptop[slot].n++; g_ptop[slot].bytes += bytes; g_ptop[slot].ns += ns;
}
static void pkg_prof_report(void) {
    static int on = -1; if (on < 0) { const char *e = getenv("DM_VK_PKG_PROF"); on = e && atoi(e); } if (!on) return;
    uint64_t any = 0; for (int k = 0; k < PKG_WHY_N; k++) any |= g_pw_n[k]; if (!any) return;
    char b[512]; int o = 0;
    for (int k = 0; k < PKG_WHY_N; k++) if (g_pw_n[k]) o += snprintf(b + o, sizeof b - (size_t)o, "%s%s: %.0f MB / %.1f ms (%llu)", o ? ", " : "", g_pkg_why_nm[k], g_pw_bytes[k] / 1048576.0, g_pw_ns[k] * 1e-6, (unsigned long long)g_pw_n[k]);
    VKLOG("[pkg prof] uploads by caller: %s", b);
    for (int i = 0; i < PKG_TOP; i++) if (g_ptop[i].ser && g_ptop[i].n >= 2)
        VKLOG("[pkg prof]   ser=%llu %ux%u fmt %#x: %s, %u times, %.0f MB / %.1f ms", (unsigned long long)g_ptop[i].ser, g_ptop[i].w, g_ptop[i].h, g_ptop[i].fmt,
             g_pkg_why_nm[g_ptop[i].why < PKG_WHY_N ? g_ptop[i].why : 0], g_ptop[i].n, g_ptop[i].bytes / 1048576.0, g_ptop[i].ns * 1e-6);
    memset(g_pw_n, 0, sizeof g_pw_n); memset(g_pw_bytes, 0, sizeof g_pw_bytes); memset(g_pw_ns, 0, sizeof g_pw_ns); memset(g_ptop, 0, sizeof g_ptop);
}
static void pkg_upload_(vkimg_t *im, const tex_t *t, const vkfmt_t *f, int track_dirty);
static void wt_flush_pending(void);
static void wt_flush_key(const akey *k);
static void pkg_upload(vkimg_t *im, const tex_t *t, const vkfmt_t *f, int why) {
    struct timespec a, b; clock_gettime(CLOCK_MONOTONIC, &a);
    pkg_upload_(im, t, f, 1);
    clock_gettime(CLOCK_MONOTONIC, &b); uint64_t dt = (uint64_t)((b.tv_sec - a.tv_sec) * 1000000000ll + (b.tv_nsec - a.tv_nsec));
    g_pkg_ns += dt; g_pkg_n++; g_pkg_bytes += t->L.size;
    pkg_prof_note(why, t, t->L.size, dt);
}
// Packaged textures drawn from CPU-written storage: the first upload can happen while the game is still writing the
// texture's rows (FFT's world map atlas on Maleoon 935: only part of the rows were written at its first use, the rest
// followed over the next frames). The per-bind re-upload check in vk_tex() only runs when the descriptor set is built,
// which never happens again while the set memo holds (no new texture registration bumps g_tex_gen), so the missing
// rows stayed stale on screen. Recently uploaded textures are watched here for a while and re-uploaded when their
// source pages were written after the upload (the writes fault or go through prep_write, both stamp a new generation).
enum { PKG_WATCH_SUBS = 7200, PKG_WATCH_MIN_BYTES = 256 << 10, PKG_BIG_BYTES = 8u << 20, PKG_BIG_GAP_SUBS = 8, PKG_BIG_REUP = 48 };
// FFT's world map atlas is 9.8 MB and the game fills it in chunks of about 500 KB spread over seconds (only the parts it has
// written contain the atlas; the rest still holds the pool's previous allocation, so a first upload caught mid-fill shows a
// garbled map). A texture that big is registered without page protection (hle_nvn.c ft_add noprot: a fault per page made the
// fill itself slow), so a write stamps nothing and nvn_dirty_since_span cannot see it: the content hash is the only witness,
// and the generic cadence (every 8 + 4/MB submissions, two confirmations) reported the first change 6.7 s late. Big textures
// are watched tightly instead: one hash every two submissions, a re-upload on the first difference, and the upload's own
// content hash kept as the baseline, so the picture follows the fill within a frame or two.
typedef struct { vkimg_t *im; tex_t t; const vkfmt_t *f; int left, reup, every, quiet, age, big, since_up; uint64_t hash, last, up_h; } pkgw_t;
static pkgw_t *g_pkgw; static int g_pkgw_n, g_pkgw_cap;
static pthread_mutex_t g_pkgw_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t pkg_watch_hash(const uint8_t *p, size_t n) {
    // four independent multiply chains (the single chain's four dependent multiplies per 32 bytes ran at ~1 GB/s: the watch
    // hashing of the 37 MB / 30 MB loading textures was ~3 ms of the replay thread's frame in FFT's battle)
    uint64_t h0 = 1469598103934665603ull ^ (uint64_t)n, h1 = 0x9e3779b97f4a7c15ull, h2 = 0xc2b2ae3d27d4eb4full, h3 = 0x165667b19e3779f9ull;
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        uint64_t a, b, c, d; memcpy(&a, p + i, 8); memcpy(&b, p + i + 8, 8); memcpy(&c, p + i + 16, 8); memcpy(&d, p + i + 24, 8);
        h0 = (h0 ^ a) * 1099511628211ull; h1 = (h1 ^ b) * 14029467366897019727ull; h2 = (h2 ^ c) * 11400714785074694791ull; h3 = (h3 ^ d) * 1609587929392839161ull;
    }
    uint64_t h = h0 ^ (h1 >> 1) ^ (h2 >> 2) ^ (h3 >> 3);
    for (; i + 8 <= n; i += 8) { uint64_t a; memcpy(&a, p + i, 8); h = (h ^ a) * 1099511628211ull; }
    for (; i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}
// A huge CPU-decoded (BC) packaged texture can be drawn while the game is still writing its rows into the pool (FFT's
// world map atlas on Maleoon 935: its first upload had 104 of 572 block rows and the screen showed a garbled map until
// the rest arrived 8 s later and a watched re-upload replaced it). The first upload waits here until the source stops
// changing, so the last frame stays on screen a little longer instead of a half-written texture; on timeout the
// watched re-upload still catches a texture that keeps changing. DM_VK_PKG_SETTLE_MS=0 turns the wait off (default
// 1.5 s, and 400 ms of quiet is enough to settle: a fill that keeps moving is followed by the watch instead).
// Valid 15 KB units (one 3840-wide BC7 block row) of a big CPU-filled atlas: >= 90% of the 960 blocks have a non-zero first
// byte (a valid BC7 mode), the same measure pkg_fill_profile reports.
static size_t pkg_valid_units(const uint8_t *s, size_t n) {
    enum { UNIT = 15360 };
    size_t units = n / UNIT, good = 0;
    for (size_t i = 0; i < units; i++) {
        const uint8_t *u = s + i * UNIT; uint32_t nv = 0;
        for (size_t k = 0; k + 16 <= UNIT; k += 16) if (u[k]) nv++;
        if (nv * 100 >= 960 * 90) good++;
    }
    return good;
}
static vkimg_t *g_atlas_wait; static tex_t g_atlas_t; static const vkfmt_t *g_atlas_f;
static int atlas_defer_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("DM_VK_PKG_DEFER"); v = !e || atoi(e) != 0; } return v; }
static int pkg_atlas_units(const tex_t *t, size_t *good_out) {
    size_t units = t->L.size / 15360, good = units ? pkg_valid_units(t->mem, t->L.size) : 0;
    if (good_out) *good_out = good;
    return units == 0 || good >= units * 4 / 5;
}
static void pkg_settle_wait(const tex_t *t, const vkfmt_t *f) {
    static int settle_ms = -1;   // longest wait (DM_VK_PKG_SETTLE_MS, default 8 s)
    if (settle_ms < 0) { const char *e = getenv("DM_VK_PKG_SETTLE_MS"); settle_ms = e && atoi(e) >= 0 ? atoi(e) : 8000; }
    if (settle_ms <= 0 || !t->mem || !t->L.size || !f->dec || t->L.size < (8u << 20)) return;
    static int quiet_ms = -1;    // content quiet this long ends the wait (DM_VK_PKG_QUIET_MS, default 1000 ms)
    if (quiet_ms < 0) { const char *e = getenv("DM_VK_PKG_QUIET_MS"); quiet_ms = e && atoi(e) > 0 ? atoi(e) : 1000; }
    uint64_t h = pkg_watch_hash(t->mem, t->L.size), f0 = 0, p0 = 0, f1 = 0, p1 = 0;
    nvn_dirty_stats(&f0, &p0);
    // r8fix20: the 1 s quiet window used to be accepted before the fill had even started (first-entry log 2026-12-30:
    // waited 1000 ms, content changed 0 times, only 158 of 640 units valid, first non-valid unit 0): the atlas was then drawn
    // half-filled, and the game stops filling it once it has been drawn. Settle only after the fill has started: the content
    // already holds at least 4/5 of the units as valid rows (512 of the world map atlas's 640 units; the clean first upload
    // had 0..511 valid and 512 first non-valid), or it changed during this wait. Otherwise keep waiting (up to settle_ms);
    // on timeout the big watch still follows the fill.
    size_t units = t->L.size / 15360, min_valid = units * 4 / 5, good0 = pkg_valid_units(t->mem, t->L.size);
    int started = units && good0 >= min_valid;
    int unchanged = 0, changes = 0, waited = 0, settled = 0;
    while (waited < settle_ms) {
        struct timespec ts = {0, 20 * 1000000};
        nanosleep(&ts, NULL); waited += 20;
        uint64_t h2 = pkg_watch_hash(t->mem, t->L.size);
        // The world map atlas is filled while the map loads and the fill stops once the map is drawn: wait for 1 s of quiet so
        // the first upload has as much of the atlas as the game will ever write (r8fix7's 400 ms head start left 6 bad units).
        if (h2 == h) {
            if (started) { unchanged += 20; if (unchanged >= quiet_ms) { settled = 1; break; } }
        } else { changes++; unchanged = 0; h = h2; started = 1; }
    }
    nvn_dirty_stats(&f1, &p1);
    static int nlog; if (nlog++ < 24) VKLOG("pkg settle: ser=%llu %ux%u %u MB: waited %d ms, content changed %d times, valid units %zu/%zu (min %zu, started %d), faults +%llu, %s",
        (unsigned long long)t->serial, t->d.width, t->d.height, (unsigned)(t->L.size >> 20), waited, changes, good0, units, min_valid, started,
        (unsigned long long)(f1 - f0), settled ? "stable" : "TIMEOUT");
}
// Diagnostic for the big CPU-filled textures (FFT's world map atlas, BC7 3840x2288): a 15 KB unit is one 3840-wide BC7 block
// row (960 blocks of 16 bytes); a block's mode is the lowest set bit of its first byte's low 3 bits, so a zero first byte is
// an invalid mode (about half of the blocks of pool garbage are invalid, while real rows are ~all valid). Per upload: how many
// units are >=90% valid blocks, the first non-valid unit, and how many units changed since the previous upload of the same
// texture (a unit checksum). Tells whether the game ever finishes writing the atlas, and how much each re-upload added.
static void pkg_fill_profile(const tex_t *t, size_t n, int tag) {
    enum { UNIT = 15360, MAXU = 1024 };
    if (!t->mem || n < UNIT) return;
    size_t units = n / UNIT; if (units > MAXU) units = MAXU;
    static uint64_t prev_h[MAXU]; static size_t prev_n; static uint64_t prev_ser; static int prev_tag;
    size_t good = 0, part = 0, empty = 0, first_bad = units, changed = 0;
    uint16_t nvs[MAXU];
    for (size_t i = 0; i < units; i++) {
        const uint8_t *s = t->mem + i * UNIT; uint32_t nv = 0; uint64_t h = 1469598103934665603ull;
        for (size_t k = 0; k + 16 <= UNIT; k += 16) {
            if (s[k]) nv++;
            uint64_t a, b; memcpy(&a, s + k, 8); memcpy(&b, s + k + 8, 8); h = (h ^ a) * 1099511628211ull; h = (h ^ b) * 1099511628211ull;
        }
        nvs[i] = (uint16_t)nv;
        int ok = nv * 100 >= 960 * 90;
        if (ok) good++; else { if (first_bad == units) first_bad = i; if (nv * 100 < 960 * 10) empty++; else part++; }
        if (prev_n == units && prev_ser == t->serial && prev_tag != tag && prev_h[i] != h) changed++;
        prev_h[i] = h;
    }
    prev_n = units; prev_ser = t->serial; prev_tag = tag;
    VKLOG("atlas bc7: ser=%llu %zu units: %zu valid(>=90%%), %zu partial, %zu empty(<10%%); first non-valid unit %zu; changed since last upload %s: %zu",
        (unsigned long long)t->serial, units, good, part, empty, first_bad == units ? units : first_bad, tag ? "yes" : "no(first)", changed);
    if (tag == 0 || units == 640) {   // the units around the first-entry hole (443..448) plus a sanity window
        char b[512]; int o = 0; o += snprintf(b + o, sizeof b - (size_t)o, "atlas units valid/960:");
        for (size_t i = 440; i < 456 && i < units; i++) o += snprintf(b + o, sizeof b - (size_t)o, " %zu:%u", i, nvs[i]);
        for (size_t i = 508; i < 520 && i < units; i++) o += snprintf(b + o, sizeof b - (size_t)o, " %zu:%u", i, nvs[i]);
        VKLOG("%s", b);
        b[0] = 0; o = 0; o += snprintf(b + o, sizeof b - (size_t)o, "atlas bad units nv/960:");
        int listed = 0;
        for (size_t i = 0; i < units; i++) {
            if (nvs[i] * 100 >= 960 * 90) continue;
            if (listed >= 96) { o += snprintf(b + o, sizeof b - (size_t)o, " ..."); break; }
            o += snprintf(b + o, sizeof b - (size_t)o, " %zu:%u", i, nvs[i]);
            listed++;
        }
        VKLOG("%s", b);
    }
}
static void pkg_watch_drop(vkimg_t *im) {
    pthread_mutex_lock(&g_pkgw_mu);
    for (int i = 0; i < g_pkgw_n; i++) if (g_pkgw[i].im == im) g_pkgw[i].im = NULL;
    pthread_mutex_unlock(&g_pkgw_mu);
}
// Every freshly uploaded packaged texture gets an entry; a scene first use uploads a dozen at once, so the list grows and
// entries only leave on expiry / image drop (a fixed size list evicted the world map atlas before its first hash check).
static void pkg_watch_add(vkimg_t *im, const tex_t *t, const vkfmt_t *f) {
    if (!im->pkg_span || t->L.size < PKG_WATCH_MIN_BYTES) return;
    // Only the big CPU-decoded textures (registered without page protection in hle_nvn.c, so their writes stamp nothing) need
    // a content hash. Every other watched texture is protected: its writes fault or go through prep_write, and the page-stamp
    // check above sees them. Hashing all of them (every upload, and every few submissions) cost ~3 ms a frame in FFT's battle.
    int big = f->dec && t->L.size >= PKG_BIG_BYTES;
    uint64_t h = 0;
    if (big) { uint64_t wh0 = pkg_ns_now(); h = pkg_watch_hash(t->mem, t->L.size); g_pkg_hash_ns += pkg_ns_now() - wh0; }
    int every = big ? 2 : 0;
    pthread_mutex_lock(&g_pkgw_mu);
    int slot = -1;
    for (int i = 0; i < g_pkgw_n; i++) if (g_pkgw[i].im == im) { slot = i; break; }
    int keep_age = slot >= 0 ? g_pkgw[slot].age : 0;   // a re-upload keeps the age (the big cadence watches from the upload on)
    if (slot < 0) {
        if (g_pkgw_n == g_pkgw_cap) {
            int nc = g_pkgw_cap ? g_pkgw_cap * 2 : 16;
            pkgw_t *np = realloc(g_pkgw, (size_t)nc * sizeof(*np));
            if (!np) { pthread_mutex_unlock(&g_pkgw_mu); return; }
            g_pkgw = np; g_pkgw_cap = nc;
        }
        slot = g_pkgw_n++;
        g_pkgw[slot].reup = 0;
        static int nlog; if (t->d.width >= 3000 && nlog < 24) { nlog++; VKLOG("pkg watch: watching ser=%llu %ux%u, %d MB%s", (unsigned long long)t->serial, t->d.width, t->d.height, (int)(t->L.size >> 20), big ? " (big: follows the fill, hash every 2 subs)" : " (page stamps only)"); }
        if (big) pkg_fill_profile(t, t->L.size, 0);
    }
    g_pkgw[slot].im = im; g_pkgw[slot].t = *t; g_pkgw[slot].f = f; g_pkgw[slot].left = PKG_WATCH_SUBS;
    g_pkgw[slot].every = every; g_pkgw[slot].quiet = 0; g_pkgw[slot].age = keep_age; g_pkgw[slot].hash = h; g_pkgw[slot].last = h;
    g_pkgw[slot].big = big; g_pkgw[slot].up_h = h; g_pkgw[slot].since_up = 0;
    pthread_mutex_unlock(&g_pkgw_mu);
}
// Called once per submission from vk_exec_reset(), inside the submission so re-uploads record into this submission's upload command buffer.
// A packaged texture can be drawn long before the game has written all of its bytes (FFT's world map atlas: the first rows are
// there at its first use, the rest arrives over the next seconds to a minute). The descriptor-set memo keeps vk_tex() from
// running its per-bind check again, so the uploaded image would stay half-stale. Watch recently uploaded textures for up to
// two minutes: re-upload on stamped writes, and (for writes the page tracker cannot see) once a sampled content hash has moved
// and then stayed still between two checks, so a slowly arriving atlas is uploaded once it is complete rather than per row.
// A big CPU-filled texture (the world map atlas) instead follows its fill: see the pkgw_t comment above.
void vk_tex_watch_pkg(void) {
    if (!vk_sub_open()) return;
    wt_flush_pending();   // apply queued WriteTexels sub-region patches before any watch check looks at dirty pages
    // r8fix21: a big CPU-decoded atlas first drawn while its storage is still filling (FFT world map: frames stopped filling it
    // when the first draw was held back; drawing it half-filled left it garbled for good). It was shown as a cleared placeholder
    // and frames kept flowing; upload the whole atlas once the fill reached 4/5 valid units, or after a timeout.
    if (g_atlas_wait) {
        vkimg_t *im = g_atlas_wait;
        if (!im->atlas_wait) g_atlas_wait = NULL;
        else {
            im->atlas_age++;
            int timeout = im->atlas_age >= 360;   // about 6 s of submissions at 60 Hz
            if ((im->atlas_age & 3) == 0 || timeout) {
                size_t good = 0; int ready = pkg_atlas_units(&g_atlas_t, &good);
                if (ready || timeout) {
                    im->atlas_wait = 0; g_atlas_wait = NULL; im->packaged = 1;
                    VKLOG("atlas wait: ser=%llu %ux%u %s after %u submissions: %zu/%zu valid units", (unsigned long long)g_atlas_t.serial, g_atlas_t.d.width, g_atlas_t.d.height,
                         ready ? "filled" : "TIMEOUT", im->atlas_age, good, g_atlas_t.L.size / 15360);
                    pkg_upload(im, &g_atlas_t, g_atlas_f, PKG_WHY_FIRST);
                } else if (im->atlas_age <= 24 || (im->atlas_age % 60) == 0) {
                    VKLOG("atlas wait: ser=%llu age %u submissions, %zu/%zu valid units", (unsigned long long)g_atlas_t.serial, im->atlas_age, good, g_atlas_t.L.size / 15360);
                }
            }
        }
    }
    enum { DUE_MAX = 16 };
    struct { vkimg_t *im; tex_t t; const vkfmt_t *f; int why; } due[DUE_MAX]; int nd = 0;
    pthread_mutex_lock(&g_pkgw_mu);
    for (int i = 0; i < g_pkgw_n; i++) {
        if (!g_pkgw[i].im) { g_pkgw[i].left = 0; continue; }
        vkimg_t *im = g_pkgw[i].im;
        if (!im->pkg_span || !im->pkg_mem || im->pkg_released || !im->packaged) { g_pkgw[i].im = NULL; g_pkgw[i].left = 0; continue; }
        g_pkgw[i].age++; g_pkgw[i].since_up++;
        int big = g_pkgw[i].big;
        // Big textures keep the page-stamp path too (pkg_upload_ protects their storage, so a write after the upload faults) and
        // add the tight content hash below for the writes no page stamps (hle_nvn.c registers a texture this big unprotected).
        int dirty = g_pkgw[i].age >= (big ? PKG_BIG_GAP_SUBS : 16) && nvn_dirty_since_span(im->pkg_span, im->pkg_mem, im->pkg_len, im->pkg_stamp);
        int by_hash = 0;
        if (!dirty && big && (g_pkgw[i].age % g_pkgw[i].every) == 0) {
            uint64_t wh0 = pkg_ns_now(), h = pkg_watch_hash(im->pkg_mem, im->pkg_len); g_pkg_hash_ns += pkg_ns_now() - wh0;
            // follow the fill: any change of the storage since the upload is uploaded, at most every PKG_BIG_GAP_SUBS submissions.
            // Once unchanged for 16 checks (32 submissions) the fill has settled: from then on hash rarely (every 240 submissions),
            // so a big texture drawn at 30 fps does not pay a 9.8 MB hash every 2 frames for the rest of the run.
            if (h == g_pkgw[i].up_h) { if (++g_pkgw[i].quiet == 16 && g_pkgw[i].every < 240) g_pkgw[i].every = 240; }
            else {
                g_pkgw[i].quiet = 0;
                if (g_pkgw[i].since_up >= PKG_BIG_GAP_SUBS) { dirty = 1; by_hash = 1; g_pkgw[i].hash = h; g_pkgw[i].last = h; }
            }
        }
        if (dirty) {
            int cap = big ? PKG_BIG_REUP : 16;
            if (g_pkgw[i].reup >= cap) {
                if (big) { VKLOG("atlas fill: ser=%llu gave up after %d re-uploads, frontier still moving or stuck", (unsigned long long)g_pkgw[i].t.serial, g_pkgw[i].reup); pkg_fill_profile(&g_pkgw[i].t, im->pkg_len, g_pkgw[i].reup); }
                g_pkgw[i].im = NULL; g_pkgw[i].left = 0; continue;
            }
            g_pkgw[i].reup++;
            static int nlog; if (nlog < 40) { nlog++; VKLOG("pkg watch: re-upload ser=%llu %ux%u (%s, +%d subs, #%d)", (unsigned long long)g_pkgw[i].t.serial, g_pkgw[i].t.d.width, g_pkgw[i].t.d.height, by_hash ? (big ? "fill moved" : "content settled") : "pages stamped", g_pkgw[i].age, g_pkgw[i].reup); }
            if (big) pkg_fill_profile(&g_pkgw[i].t, im->pkg_len, g_pkgw[i].reup);
            if (nd < DUE_MAX) { due[nd].im = im; due[nd].t = g_pkgw[i].t; due[nd].f = g_pkgw[i].f; due[nd].why = big ? (by_hash ? PKG_WHY_WATCH_BIG : PKG_WHY_WATCH_STAMP) : (by_hash ? PKG_WHY_WATCH_HASH : PKG_WHY_WATCH_STAMP); nd++; }
            g_pkgw[i].left = PKG_WATCH_SUBS;
        } else if (--g_pkgw[i].left <= 0) { g_pkgw[i].im = NULL; }
    }
    // compact dead entries
    int w = 0;
    for (int i = 0; i < g_pkgw_n; i++) if (g_pkgw[i].im) { if (w != i) g_pkgw[w] = g_pkgw[i]; w++; }
    g_pkgw_n = w;
    pthread_mutex_unlock(&g_pkgw_mu);
    for (int k = 0; k < nd; k++) pkg_upload(due[k].im, &due[k].t, due[k].f, due[k].why);
}
static int mem_any(const uint8_t *p, size_t n) {
    size_t i = 0;
    for (; i + 8 <= n; i += 8) { uint64_t v; memcpy(&v, p + i, 8); if (v) return 1; }
    for (; i < n; i++) if (p[i]) return 1;
    return 0;
}
extern int nvn_flushed(const void *p, uint64_t n);
extern int nvn_sparse_pool(const void *pool);
extern uint64_t nvn_sparse_copy(const void *pool, void *dst, uint64_t a, uint64_t n);
extern uint64_t nvn_sparse_gen(void);
extern int nvn_sparse_since(const void *pool, uint64_t a, uint64_t n, uint64_t gen, uint64_t stamp);
extern void nvn_sparse_protect(const void *pool, uint64_t a, uint64_t n);
// First-use fill of a non-packaged texture whose storage the CPU flushed via nvnMemoryPoolFlushMappedRange
// (e.g. BotW's precomputed System/KSys/sky.skybin 256x32x16 3D in-scattering table + 256x64 transmittance + 64x64 irradiance LUTs).
static int tex_init_fill(vkimg_t *im, const tex_t *t, const vkfmt_t *f) {
    if (!t->mem || !t->pool || t->has_layout || !t->L.size) return 0;
    if (t->pool->flags & (NVN_MEMORY_POOL_FLAGS_VIRTUAL | NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS)) return 0;
    if (t->d.samples > 1 || f->depth || f->stencil) return 0;
    static int flush_fill = -1;
    if (flush_fill < 0) { const char *e = getenv("DM_NVN_FLUSH_FILL"); flush_fill = !e || atoi(e) != 0; }
    if (!flush_fill || !nvn_flushed(t->mem, t->L.size)) return 0;
    if (!mem_any(t->mem, t->L.size)) return 0;
    pkg_upload_(im, t, f, 0);
    static uint64_t nf;
    if (nf++ < 16) VKLOG("initial content: ser=%llu %ux%ux%u format %#x target %d filled from flushed storage (%llu so far)",
        (unsigned long long)t->serial, t->d.width, t->d.height, t->d.depth, t->d.format, t->d.target, (unsigned long long)nf);
    return 1;
}
static void pkg_upload_(vkimg_t *im, const tex_t *t, const vkfmt_t *f, int track_dirty) {
    { static int n; const char *e = getenv("DM_VK_LOG_UPLOADS"); if (e && atoi(e) && n < 60) { n++;   // which packaged textures are (re-)uploaded
        VKLOG("upload: serial %llu %ux%ux%u nvn format %#x (vk %d) target %d levels %u layers %u flags %#x stride %u size %llu mem %p, tileH*100 %d%s",
              (unsigned long long)t->serial, t->d.width, t->d.height, t->d.depth, t->d.format, f->vk, t->d.target, im->levels, im->layers, t->d.flags, t->d.stride, (unsigned long long)t->L.size,
              (const void *)t->mem, (int)t->L.tileH * 100, im->packaged > 1 ? " (again)" : ""); } }
    // DM_VK_TEXDIAG=1 (live): big texture uploads (world map atlas etc.): placement/format state, and the first two uploads' compressed source bytes written under DM_ROOT
    { const char *dg = getenv("DM_VK_TEXDIAG");
      if (dg && atoi(dg) && (t->d.width >= 2048 || t->d.height >= 2048 || t->L.size >= (4u << 20))) {
          static int up_n;
          VKLOG("texdiag upload #%d: ser=%llu %ux%u nvn fmt %#x dec=%d vk=%d target=%d flags=%#x stride=%u size=%llu layer=%llu tileH=%u tileD=%u levels=%u layers=%u gob=%u pkg_lay=%#x has_layout=%d packaged=%d track_dirty=%d",
                up_n, (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format, f->dec, f->vk, t->d.target, t->d.flags, t->d.stride,
                (unsigned long long)t->L.size, (unsigned long long)t->L.layer_size, t->L.tileH, t->L.tileD, t->d.levels, t->L.layers, t->d.gob_order, t->d.pkg_layout,
                (int)t->has_layout, im->packaged, track_dirty);
          const char *root = getenv("DM_ROOT");
          { static int dn;   // wide CPU-written textures (the world map atlas): dump every upload's source bytes, up to 8
            if (root && dn < 8 && t->mem && t->d.width >= 3000) {
              char path[1024]; snprintf(path, sizeof path, "%s/texsrc_%d_%llu.bin", root, dn, (unsigned long long)t->serial);
              FILE *fp = fopen(path, "wb"); if (fp) { fwrite(t->mem, 1, (size_t)t->L.size, fp); fclose(fp); VKLOG("texdiag: wrote %s (%llu bytes)", path, (unsigned long long)t->L.size); }
              dn++;
            } }
          up_n++;
      } }
    int is_sp = t->pool && nvn_sparse_pool(t->pool);
    uint8_t *sp_buf = NULL;
    const uint8_t *src_mem = t->mem;
    if (is_sp) {
        if (!t->L.size) return;
        sp_buf = malloc(t->L.size);
        if (!sp_buf) return;
        uint64_t miss = nvn_sparse_copy(t->pool, sp_buf, (uint64_t)(uintptr_t)t->mem, t->L.size);
        src_mem = sp_buf;
        static int splog;
        if (splog++ < 12) VKLOG("sparse upload: ser=%llu %ux%u nvn %#x size %llu miss %llu", (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format, (unsigned long long)t->L.size, (unsigned long long)miss);
    }
    if (track_dirty) {
        if (im->packaged < 100) im->packaged++;
        if (is_sp) {
            im->sparse_pkg = 1;
            nvn_sparse_protect(t->pool, (uint64_t)(uintptr_t)t->mem, t->L.size);
            im->sp_gen = nvn_sparse_gen(); im->pkg_stamp = nvn_dirty_now(); im->pkg_seen = im->pkg_stamp;
            im->pkg_mem = NULL; im->pkg_len = 0; im->pkg_released = 0;
        } else {
            // Stamp first, then protect, then read (nvn_dirty.h): a write whose fault took its generation before the stamp
            // but stored after this upload read would otherwise never be seen again (its page is writable from then on).
            uint64_t st0 = nvn_dirty_now();
            // Big CPU-decoded atlases (>= 8 MB, BC) are registered unprotected on purpose (hle_nvn.c ft_add noprot: a page fault per
            // written page made the game's fill very slow): do not protect them here either, or the fill that continues after the
            // first draw hits the protection (r8fix8: the atlas stopped at 432/640 units at first use and never got the rest).
            // The big content-hash watch (vk_tex_watch_pkg) sees their writes instead.
            if (!(f->dec && t->L.size >= PKG_BIG_BYTES)) { uint64_t pt0 = pkg_ns_now(); nvn_dirty_site(6 /* NVN_SITE_TEX_PKG */); nvn_dirty_protect(t->mem, t->L.size); nvn_dirty_site(0); g_pkg_prot_ns += pkg_ns_now() - pt0; g_pkg_prot_n++; }
            im->pkg_stamp = st0; im->pkg_span = nvn_dirty_span(t->mem, t->L.size); im->pkg_seen = st0;
            im->pkg_mem = t->mem; im->pkg_len = t->L.size; im->pkg_released = 0;
            pkg_watch_add(im, t, f);
        }
    }
    int linear = (t->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) != 0;
    unsigned bw = f->bw ? f->bw : 1, bh = f->bh ? f->bh : 1, bpb = f->bpb;
    if (!bpb) { free(sp_buf); VKRED_ONCE(12, "packaged texture format %#x has no block size", t->d.format); return; }
    for (unsigned lv = 0; lv < im->levels; lv++) {
        uint32_t w = im->w >> lv ? im->w >> lv : 1, h = im->h >> lv ? im->h >> lv : 1, z = im->d >> lv ? im->d >> lv : 1;
        uint32_t bx = (w + bw - 1) / bw, by = (h + bh - 1) / bh; size_t pitch = (size_t)bx * bpb, slab = pitch * by * z;
        for (unsigned ly = 0; ly < im->layers; ly++) {
            size_t up_row_bytes = f->dec ? (size_t)w * f->dbpp : pitch;
            uint32_t up_bh = f->dec ? 1u : bh;
            uint32_t up_by = f->dec ? h : by;
            size_t up_slab = up_row_bytes * up_by * z;
            uint8_t *blocks = f->dec ? malloc(slab) : NULL;
            if (f->dec && !blocks) { free(sp_buf); return; }
            uint8_t *cpu_tmp = NULL; int cpu_owned = 1;
            VkBuffer sb = VK_NULL_HANDLE; VkDeviceSize so = 0;
#if defined(DM_OHOS)
            const size_t sync_thresh = 512u << 10;
#else
            const size_t sync_thresh = 4u << 20;
#endif
            uint8_t *dst = blocks ? blocks : (z == 1 && up_slab > sync_thresh ? (cpu_tmp = malloc(slab)) : vk_scratch(slab, 16, &sb, &so));
            if (!dst) { free(blocks); free(sp_buf); return; }
            if (linear) {   // linear storage: rows of the texture's stride, one level, one layer
                size_t stride = t->d.stride ? t->d.stride : pitch;
                for (uint32_t y = 0; y < by * z; y++) memcpy(dst + y * pitch, src_mem + (size_t)y * stride, pitch);
            } else { uint64_t dt0 = pkg_ns_now(); int dr = nvn_deswizzle(&t->d, lv + im->mip_skip, ly, src_mem, dst, pitch); g_pkg_desw_ns += pkg_ns_now() - dt0; if (dr) { free(blocks); free(cpu_tmp); free(sp_buf); VKRED_ONCE(13, "deswizzle refused texture format %#x target %d", t->d.format, t->d.target); return; } }
            if (blocks) {
                uint64_t dc0 = pkg_ns_now();
                uint8_t *inc_img = NULL;
                int inc = 0;
                if (!linear && z == 1 && im->levels == 1 && im->layers == 1 && !is_sp)
                    inc = bc_decode_inc(im, t->serial, f, blocks, pitch, w, h, slab, up_slab, &inc_img);
                if (inc == 2) {   // every block the same as at the last upload: nothing to decode or copy
                    free(blocks); free(sp_buf);
                    return;
                }
                if (inc == 1) { dst = cpu_tmp = inc_img; cpu_owned = 0; }
                else if (z == 1 && up_slab > sync_thresh) {
                    cpu_tmp = malloc(up_slab);
                    if (!cpu_tmp) { free(blocks); free(sp_buf); return; }
                    bc_decode(f, blocks, pitch, w, h, z, cpu_tmp);
                    dst = cpu_tmp;
                } else {
                    dst = vk_scratch(up_slab, 16, &sb, &so);
                    bc_decode(f, blocks, pitch, w, h, z, dst);
                }
                g_pkg_dec_ns += pkg_ns_now() - dc0;
                free(blocks);
            }   // (BC the device lacks)
            // DM_VK_DUMPBC=1 (start-up, diagnostic): write the first CPU-decoded BC textures, level 0
            // layer 0, as linear RGBA8 bytes, next to the pass dumps. Default off; at most 12 files.
            { static int dn, on = -1; if (on < 0) { const char *de = getenv("DM_VK_DUMPBC"); on = de && atoi(de); }
              if (on && dn < 12 && f->dec && f->dbpp == 4 && lv == 0 && ly == 0 && w >= 32 && h >= 32) {
                  const char *root = getenv("DM_ROOT"); char path[1024];
                  snprintf(path, sizeof path, "%s/bc_%02d.ppm", root && *root ? root : ".", dn);
                  FILE *fp = fopen(path, "wb");
                  if (!fp) VKLOG("cannot write decoded BC texture to %s", path);
                  else { uint8_t *line = malloc((size_t)w * 3); int ok = line && fprintf(fp, "P6\n%u %u\n255\n", w, h) > 0;
                      if (ok) for (uint32_t y = 0; y < h && ok; y++) {
                          for (uint32_t x = 0; x < w; x++) { const uint8_t *p = dst + ((size_t)y * w + x) * 4;
                              line[(size_t)3 * x] = p[0]; line[(size_t)3 * x + 1] = p[1]; line[(size_t)3 * x + 2] = p[2]; }
                          ok = fwrite(line, 1, (size_t)w * 3, fp) == (size_t)w * 3; }
                      if (ok) { VKLOG("decoded BC texture %ux%u (nvn %#x) dumped to %s", w, h, t->d.format, path); dn++;
                          // a second PPM with alpha as grey: a BC3/BC1 alpha decoded to all-zero
                          // would make the artwork invisible and leave only the UI's solid background
                          char apath[1024]; snprintf(apath, sizeof apath, "%s/bca_%02d.ppm", root && *root ? root : ".", dn - 1);
                          FILE *af = fopen(apath, "wb");
                          if (af && fprintf(af, "P6\n%u %u\n255\n", w, h) > 0) {
                              for (uint32_t y = 0; y < h; y++) { for (uint32_t x = 0; x < w; x++) {
                                      uint8_t a = dst[((size_t)y * w + x) * 4 + 3];
                                      line[(size_t)3 * x] = a; line[(size_t)3 * x + 1] = a; line[(size_t)3 * x + 2] = a; }
                                  fwrite(line, 1, (size_t)w * 3, af); }
                              fclose(af); } else if (af) fclose(af); }
                      else VKLOG("short write dumping decoded BC texture to %s", path);
                      free(line); fclose(fp); }
              } }
            VkImageAspectFlags asp = im->aspect & VK_IMAGE_ASPECT_COLOR_BIT ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;
            if (cpu_tmp) {
                // Large (>= 512 KB) levels: the first few of a submission go through the chunked async upload command
                // buffer; only a bulk load (a loading screen: hundreds of large textures in one submission) uses the
                // synchronous uploader, whose submit + wait-for-fence stalls the replay thread for the whole GPU
                // round trip (measured in FFT battle: ~19 ms a call unaccounted in the upload, menu frames 20 fps).
                extern uint64_t g_up_gen; static uint64_t big_gen; static int big_n;
                if (big_gen != g_up_gen) { big_gen = g_up_gen; big_n = 0; }
                int bulk = ++big_n > 3;
                if (!bulk || !vk_upload_sync_2d(im, cpu_tmp, up_row_bytes, w, h, up_bh, up_by, asp, lv, ly)) {
                    VkCommandBuffer cb = vk_upload_cmd();
                    if (im->layout != VK_IMAGE_LAYOUT_GENERAL) vk_tex_prepare(cb, im);
                    uint32_t max_rows = (uint32_t)((4u << 20) / up_row_bytes); if (!max_rows) max_rows = 1;
                    for (uint32_t yb = 0; yb < up_by; yb += max_rows) {
                        uint32_t cby = up_by - yb < max_rows ? up_by - yb : max_rows;
                        uint32_t y0 = yb * up_bh;
                        uint32_t ch = y0 + cby * up_bh <= h ? cby * up_bh : h - y0;
                        size_t cbytes = (size_t)cby * up_row_bytes;
                        VkBuffer csb; VkDeviceSize cso;
                        void *cdst = vk_scratch(cbytes, 16, &csb, &cso);
                        memcpy(cdst, cpu_tmp + (size_t)yb * up_row_bytes, cbytes);
                        VkBufferImageCopy r = {cso, 0, 0, {asp, lv, ly, 1}, {0, (int32_t)y0, 0}, {w, ch, 1}};
                        vkCmdCopyBufferToImage(cb, csb, im->img, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
                    }
                }
                if (cpu_owned) free(cpu_tmp);
            } else {
                uint64_t ct0 = pkg_ns_now();
                VkCommandBuffer cb = vk_upload_cmd();
                if (im->layout != VK_IMAGE_LAYOUT_GENERAL) vk_tex_prepare(cb, im);
                VkBufferImageCopy r = {so, 0, 0, {asp, lv, ly, 1}, {0, 0, 0}, {w, h, z}};
                vkCmdCopyBufferToImage(cb, sb, im->img, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
                g_pkg_copy_ns += pkg_ns_now() - ct0;
            }
        }
    }
    im->ds_clean_mask = 0;
    im->col_clean_valid = 0;
    free(sp_buf);
}
// ---------------- WriteTexels sub-region GPU patches (OHOS port of vn_mtl.m's mtl_tex_write_subregion) ----------------
// FFT's battle rewrites 256x256 RGBA8 textures with WriteTexels every frame. The generic path wrote the guest block-linear
// storage and left its pages dirty, so the replay thread re-uploaded (deswizzled + copied) the whole texture at every bind
// (about 5 ms a frame). A sub-region write onto an already uploaded packaged texture now also stages the linear region in
// host memory and queues a patch; the replay thread copies the staged rows straight into the image's rectangle with
// vkCmdCopyBufferToImage on the submission's upload command buffer, and moves the image's dirty baseline past the write.
// Guest storage is still written synchronously (ReadTexels, eviction and a fallback re-upload read it).
// DM_NVN_WT_SUBREGION=0 disables the path for A/B testing.
enum { WT_PATCH_MAX = 1u << 20, WT_NZ_MAX = 128, WT_QUEUE_MAX_BYTES = 64u << 20, WT_EX_MAX = 256 };
typedef struct wt_patch {
    akey k; uint64_t serial;
    uint16_t level, layer; uint8_t bpb;
    uint32_t x, y, z, w, h, d, row;   // staging rows are row bytes apart; VkBufferImageCopy.bufferRowLength = row / bpb texels
    uint64_t lo, hi;                  // storage byte range written in guest memory (prepare + exclusion from the dirty check)
    uint8_t *data;                    // row * h * d bytes
    struct wt_patch *next;
} wt_patch_t;
static pthread_mutex_t g_wt_mu = PTHREAD_MUTEX_INITIALIZER;
static wt_patch_t *g_wt_head, *g_wt_tail;
static size_t g_wt_queued_bytes;
static _Atomic int g_wt_pending_n;
static _Atomic uint64_t g_wt_enqueued;
static uint64_t g_wt_n_applied, g_wt_n_skipped, g_wt_bytes_applied, g_wt_calls, g_wt_rep_n, g_wt_rep_skip;
static _Atomic uint64_t g_wt_enter_n, g_wt_rej[12], g_wt_applied25, g_wt_bytes25;
enum { WT_RJ_ARGS, WT_RJ_FMT, WT_RJ_REGION, WT_RJ_SIZE, WT_RJ_GEOM, WT_RJ_NOIMG, WT_RJ_NOTPKG, WT_RJ_GPUW, WT_RJ_META, WT_RJ_LEVELS, WT_RJ_DIRTY, WT_RJ_OTHER };
static int wt_subregion_on(void) { static int on = -1; if (on < 0) { const char *e = getenv("DM_NVN_WT_SUBREGION"); on = !e || atoi(e) != 0; } return on; }
static void wt_patch_drop(wt_patch_t *p) { free(p->data); free(p); }
static void wt_flush_pending(void) {
    if (!vk_sub_open()) return;
    pthread_mutex_lock(&g_wt_mu);
    wt_patch_t *list = g_wt_head; g_wt_head = g_wt_tail = NULL; g_wt_queued_bytes = 0;
    atomic_store_explicit(&g_wt_pending_n, 0, memory_order_release);
    pthread_mutex_unlock(&g_wt_mu);
    while (list) {
        wt_patch_t *p = list; list = p->next; p->next = NULL;
        wt_patch_t *grp = p, *gt = p, **pp = &list;
        while (*pp) {
            if (!memcmp(&(*pp)->k, &grp->k, sizeof(akey))) { wt_patch_t *q = *pp; *pp = q->next; q->next = NULL; gt->next = q; gt = q; }
            else pp = &(*pp)->next;
        }
        int ng = 0; uint64_t bytes = 0;
        for (wt_patch_t *q = grp; q; q = q->next) { ng++; bytes += (uint64_t)q->row * q->h * q->d; }
        uint64_t st = nvn_dirty_now();   // stamp taken before the check: a write after it gets a newer generation and is seen next time
        vkimg_t *im = NULL; int eligible = 0;
        pthread_mutex_lock(&g_img_mu);
        im = nvn_hm_get(&g_by_key, &grp->k);
        if (im && im->packaged && !im->sparse_pkg && !im->gpu_w && im->pkg_span && im->pkg_mem && im->pkg_len && im->aspect == VK_IMAGE_ASPECT_COLOR_BIT)
            eligible = 1;
        pthread_mutex_unlock(&g_img_mu);
        int apply = eligible && ng <= WT_EX_MAX;
        if (apply) {
            uintptr_t ex[WT_EX_MAX][2]; int ne = 0;
            for (wt_patch_t *q = grp; q; q = q->next) {
                ex[ne][0] = (uintptr_t)im->pkg_mem + (uintptr_t)q->lo; ex[ne][1] = (uintptr_t)im->pkg_mem + (uintptr_t)q->hi; ne++;
            }
            // pages outside the patched byte ranges written since the upload (an external CPU write, or untracked storage): the regular
            // path re-uploads the whole texture from guest storage, which already holds both that write and these patch bytes
            if (nvn_dirty_since_except(im->pkg_span, im->pkg_mem, im->pkg_len, im->pkg_stamp, ex, ne, NULL)) apply = 0;
        }
        if (!apply) {
            g_wt_n_skipped++;
            for (wt_patch_t *q = grp, *nx; q; q = nx) { nx = q->next; wt_patch_drop(q); }
            continue;
        }
        VkCommandBuffer cb = VK_NULL_HANDLE;
        uint32_t did = 0;
        for (wt_patch_t *q = grp; q; q = q->next) {
            size_t nb = (size_t)q->row * q->h * q->d;
            VkBuffer sb; VkDeviceSize so;
            uint8_t *dst = vk_scratch((VkDeviceSize)nb, 16, &sb, &so);
            if (!dst) continue;
            memcpy(dst, q->data, nb);
            if (!cb) { cb = vk_upload_cmd(); if (im->layout != VK_IMAGE_LAYOUT_GENERAL) vk_tex_prepare(cb, im); }
            VkBufferImageCopy c; memset(&c, 0, sizeof c);
            c.bufferOffset = so; c.bufferRowLength = q->row / q->bpb; c.bufferImageHeight = q->h;
            c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; c.imageSubresource.mipLevel = q->level;
            c.imageSubresource.baseArrayLayer = q->d > 1 ? 0 : q->layer; c.imageSubresource.layerCount = 1;
            c.imageOffset.x = (int32_t)q->x; c.imageOffset.y = (int32_t)q->y; c.imageOffset.z = (int32_t)q->z;
            c.imageExtent.width = q->w; c.imageExtent.height = q->h; c.imageExtent.depth = q->d;
            vkCmdCopyBufferToImage(cb, sb, im->img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
            did++;
        }
        if (did) {
            pthread_mutex_lock(&g_img_mu);
            im->pkg_stamp = st; im->pkg_seen = st;
            pthread_mutex_unlock(&g_img_mu);
            g_wt_n_applied++; g_wt_bytes_applied += bytes;
            if (grp->k.d.format == 0x25) { atomic_fetch_add(&g_wt_applied25, 1); atomic_fetch_add(&g_wt_bytes25, bytes); }
            static int wlog, wlog2; if (wlog < 12 || (grp->k.d.format != 0x1 && wlog2 < 12)) { if (wlog < 12) wlog++; else wlog2++; VKLOG("wt subregion: apply ser=%llu %ux%u fmt %#x lvl=%u region %u,%u %ux%u (layer %u, d %u) %u blit(s), %llu B, stamp %llu",
                (unsigned long long)grp->serial, grp->k.d.width, grp->k.d.height, grp->k.d.format, grp->level, grp->x, grp->y, grp->w, grp->h, grp->layer, grp->d,
                did, (unsigned long long)bytes, (unsigned long long)st); }
        } else g_wt_n_skipped++;
        for (wt_patch_t *q = grp, *nx; q; q = nx) { nx = q->next; wt_patch_drop(q); }
    }
    if (++g_wt_calls % 300 == 0 && (g_wt_n_applied != g_wt_rep_n || g_wt_n_skipped != g_wt_rep_skip)) {
        VKLOG("wt subregion (300 flushes): %llu groups applied (%.1f MB; fmt0x25 %llu / %.1f MB), %llu skipped; calls %llu (noimg %llu notpkg %llu gpuw %llu meta %llu dirty %llu other %llu)",
             (unsigned long long)g_wt_n_applied, g_wt_bytes_applied / 1048576.0, (unsigned long long)atomic_load(&g_wt_applied25), atomic_load(&g_wt_bytes25) / 1048576.0,
             (unsigned long long)g_wt_n_skipped, (unsigned long long)atomic_load(&g_wt_enter_n), (unsigned long long)atomic_load(&g_wt_rej[WT_RJ_NOIMG]),
             (unsigned long long)atomic_load(&g_wt_rej[WT_RJ_NOTPKG]), (unsigned long long)atomic_load(&g_wt_rej[WT_RJ_GPUW]), (unsigned long long)atomic_load(&g_wt_rej[WT_RJ_META]),
             (unsigned long long)atomic_load(&g_wt_rej[WT_RJ_DIRTY]), (unsigned long long)atomic_load(&g_wt_rej[WT_RJ_OTHER]));
        g_wt_rep_n = g_wt_n_applied; g_wt_rep_skip = g_wt_n_skipped;
    }
}
static void wt_flush_key(const akey *k) {
    if (!atomic_load_explicit(&g_wt_pending_n, memory_order_relaxed)) return;
    pthread_mutex_lock(&g_wt_mu);
    int hit = 0;
    for (wt_patch_t *p = g_wt_head; p; p = p->next) if (!memcmp(&p->k, k, sizeof *k)) { hit = 1; break; }
    pthread_mutex_unlock(&g_wt_mu);
    if (hit) wt_flush_pending();
}
int mtl_tex_write_subregion(const tex_t *t, unsigned level, unsigned layer0, const NVNcopyRegion *r, const uint8_t *src, size_t row, size_t img, int bw, int bh, int bpb) {
    if (!wt_subregion_on() || !t || !src || !t->mem || !t->serial || !t->pool || !bpb) return 0;
    atomic_fetch_add(&g_wt_enter_n, 1);
    if ((t->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) || t->d.samples > 1) { atomic_fetch_add(&g_wt_rej[WT_RJ_ARGS], 1); return 0; }
    if (t->d.target != NVN_TEXTURE_TARGET_2D && t->d.target != NVN_TEXTURE_TARGET_2D_ARRAY && t->d.target != NVN_TEXTURE_TARGET_3D &&
        t->d.target != NVN_TEXTURE_TARGET_CUBEMAP && t->d.target != NVN_TEXTURE_TARGET_CUBEMAP_ARRAY) { atomic_fetch_add(&g_wt_rej[WT_RJ_ARGS], 1); return 0; }
    if (bw != 1 || bh != 1 || bpb <= 0 || bpb > 16 || (bpb & (bpb - 1))) { atomic_fetch_add(&g_wt_rej[WT_RJ_FMT], 1); return 0; }
    const vkfmt_t *f = vk_fmt(t->d.format);
    if (!f || f->dec || f->compressed || f->depth || f->stencil || f->bw > 1 || f->bh > 1 || f->bpb != (uint8_t)bpb) { atomic_fetch_add(&g_wt_rej[WT_RJ_FMT], 1); return 0; }
    if (nvn_sparse_pool(t->pool)) { atomic_fetch_add(&g_wt_rej[WT_RJ_FMT], 1); return 0; }
    if (!r || r->xoffset < 0 || r->yoffset < 0 || r->zoffset < 0 || r->width <= 0 || r->height <= 0) { atomic_fetch_add(&g_wt_rej[WT_RJ_REGION], 1); return 0; }
    int nz = r->depth ? r->depth : 1, is3d = t->d.target == NVN_TEXTURE_TARGET_3D;
    if (nz <= 0 || nz > WT_NZ_MAX) { atomic_fetch_add(&g_wt_rej[WT_RJ_REGION], 1); return 0; }
    unsigned levels = t->d.levels ? t->d.levels : 1;
    if (level >= levels) { atomic_fetch_add(&g_wt_rej[WT_RJ_REGION], 1); return 0; }
    uint32_t lw = t->d.width >> level ? t->d.width >> level : 1, lh = t->d.height >> level ? t->d.height >> level : 1;
    if ((uint64_t)r->xoffset + (uint64_t)r->width > lw || (uint64_t)r->yoffset + (uint64_t)r->height > lh) { atomic_fetch_add(&g_wt_rej[WT_RJ_REGION], 1); return 0; }
    uint64_t x0q = (uint64_t)r->xoffset * (uint64_t)bpb;
    if (x0q > 0xFFFFFFFFu) { atomic_fetch_add(&g_wt_rej[WT_RJ_REGION], 1); return 0; }
    uint32_t x0 = (uint32_t)x0q, y0 = (uint32_t)r->yoffset;
    size_t wb = (size_t)r->width * (size_t)bpb, hb = (size_t)r->height;
    size_t row_s = row ? row : wb, img_s = img ? img : row_s * hb;
    size_t dst_row = (wb + 15u) & ~(size_t)15u, dst_img = dst_row * hb;
    uint64_t total = (uint64_t)dst_img * (uint64_t)nz;
    if (!total || total > WT_PATCH_MAX) { atomic_fetch_add(&g_wt_rej[WT_RJ_SIZE], 1); return 0; }
    uint64_t lo[WT_NZ_MAX], hi[WT_NZ_MAX]; unsigned lay[WT_NZ_MAX], slc[WT_NZ_MAX];
    uint32_t row_bytes, rows, slices, gbpb; uint64_t base; unsigned th, td;
    for (int z = 0; z < nz; z++) {
        unsigned layer = is3d ? 0 : layer0 + (unsigned)(r->zoffset + z), slice = is3d ? (unsigned)(r->zoffset + z) : 0;
        if (nvn_deswizzle_geom(&t->d, level, layer, &row_bytes, &rows, &slices, &base, &th, &td, &gbpb) || (int)gbpb != bpb ||
            slice >= slices || x0 + wb > row_bytes || y0 + hb > rows) { atomic_fetch_add(&g_wt_rej[WT_RJ_GEOM], 1); return 0; }
        uint32_t lb = nvn_tex_level_gobs(&t->d, level) * 64; if (lb < row_bytes) lb = row_bytes;
        uint32_t x1 = x0 + (uint32_t)wb - 1, y1 = y0 + (uint32_t)hb - 1;
        uint32_t block_h = 1u << th, block_d = 1u << td;
        uint64_t gobs_x = (lb + 63u) / 64u, blocks_y = (rows + 8u * block_h - 1u) / (8u * block_h), block = 512ull * block_h * block_d;
        uint64_t z_off = (slice / block_d) * gobs_x * blocks_y * block;
        uint64_t mn = base + z_off + (y0 / (8u * block_h)) * gobs_x * block + (x0 / 64u) * block + ((slice % block_d) * block_h + (y0 % (8u * block_h)) / 8u) * 512ull;
        uint64_t mx = base + z_off + (y1 / (8u * block_h)) * gobs_x * block + (x1 / 64u) * block + ((slice % block_d) * block_h + (y1 % (8u * block_h)) / 8u + 1u) * 512ull;
        if (mn >= t->L.size || mx > t->L.size || mx <= mn) { atomic_fetch_add(&g_wt_rej[WT_RJ_GEOM], 1); return 0; }
        lo[z] = mn; hi[z] = mx; lay[z] = layer; slc[z] = slice;
    }
    akey k; memset(&k, 0, sizeof k); k.pool = (uint64_t)(uintptr_t)t->pool; k.off = t->off; k.d = t->d;
    k.d.flags &= NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_SPARSE | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET | NVN_TEXTURE_FLAGS_MINIMAL_LAYOUT | (f->depth || f->stencil ? 0 : NVN_TEXTURE_FLAGS_IMAGE);
    k.d.format = nvn_srgb_canonical(k.d.format);
    // earlier WriteTexels patches for this same image still queued: their guest pages were stamped after the upload stamp too,
    // exclude them so a second write before the flush is accepted (all of them are applied together at the flush)
    uint64_t plo[64], phi[64]; int npend = 0, pover = 0;
    pthread_mutex_lock(&g_wt_mu);
    for (wt_patch_t *q = g_wt_head; q; q = q->next) if (!memcmp(&q->k, &k, sizeof k)) {
        if (npend < 64) { plo[npend] = q->lo; phi[npend] = q->hi; npend++; } else pover = 1;
    }
    pthread_mutex_unlock(&g_wt_mu);
    int ok = 0;
    pthread_mutex_lock(&g_img_mu);
    vkimg_t *im = nvn_hm_get(&g_by_key, &k);
    if (!im) atomic_fetch_add(&g_wt_rej[WT_RJ_NOIMG], 1);
    else if (!im->packaged || im->sparse_pkg) atomic_fetch_add(&g_wt_rej[WT_RJ_NOTPKG], 1);
    else if (im->gpu_w) atomic_fetch_add(&g_wt_rej[WT_RJ_GPUW], 1);
    else if (!im->pkg_span || im->pkg_mem != t->mem || im->pkg_len != t->L.size || im->aspect != VK_IMAGE_ASPECT_COLOR_BIT) atomic_fetch_add(&g_wt_rej[WT_RJ_META], 1);
    else if (level >= im->levels) atomic_fetch_add(&g_wt_rej[WT_RJ_LEVELS], 1);
    else {
        ok = 1;
        for (int z = 0; z < nz && ok; z++) { if (is3d) { if (slc[z] >= im->d) ok = 0; } else if (lay[z] >= im->layers) ok = 0; }
        if (!ok) atomic_fetch_add(&g_wt_rej[WT_RJ_LEVELS], 1);
        else if (pover) { ok = 0; atomic_fetch_add(&g_wt_rej[WT_RJ_DIRTY], 1); }
        else {
            // A region covering the whole single-level single-layer image replaces every texel: prior dirty pages inside its storage
            // are superseded by this write (neighbour allocations sharing a host page also stamp pages of the storage).
            int full_ov = im->levels == 1 && im->layers == 1 && im->d == 1 && level == 0 && r->xoffset == 0 && r->yoffset == 0 &&
                          (uint32_t)r->width == lw && (uint32_t)r->height == lh;
            if (!full_ov) {
                // pages written since the upload outside the bytes this write (and the patches already queued for this image)
                // replaces: an external write elsewhere (or untracked storage) -> the regular dirty path re-uploads from storage
                uintptr_t ex[64 + WT_NZ_MAX][2]; int ne = 0;
                for (int i = 0; i < npend; i++) { ex[ne][0] = (uintptr_t)im->pkg_mem + (uintptr_t)plo[i]; ex[ne][1] = (uintptr_t)im->pkg_mem + (uintptr_t)phi[i]; ne++; }
                for (int z = 0; z < nz; z++) { ex[ne][0] = (uintptr_t)im->pkg_mem + (uintptr_t)lo[z]; ex[ne][1] = (uintptr_t)im->pkg_mem + (uintptr_t)hi[z]; ne++; }
                uintptr_t first = 0;
                size_t dn = nvn_dirty_since_except(im->pkg_span, t->mem, t->L.size, im->pkg_stamp, (const uintptr_t (*)[2])ex, ne, &first);
                if (dn) {
                    ok = 0; atomic_fetch_add(&g_wt_rej[WT_RJ_DIRTY], 1);
                    static _Atomic int dnlog; if (atomic_fetch_add(&dnlog, 1) < 10) VKLOG("wt subregion: dirty reject ser=%llu %ux%u fmt=%#x region %d,%d %dx%d: dirty pages %zu first storage off %lld, npend %d, stamp %llu now %llu",
                        (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format, r->xoffset, r->yoffset, r->width, r->height, dn,
                        (long long)((intptr_t)(first - (uintptr_t)im->pkg_mem)), npend, (unsigned long long)im->pkg_stamp, (unsigned long long)nvn_dirty_now());
                }
            }
        }
    }
    pthread_mutex_unlock(&g_img_mu);
    if (!ok) return 0;
    int np = is3d ? 1 : nz, ai = 0;
    wt_patch_t **items = calloc((size_t)np, sizeof *items);
    if (!items) return 0;
    for (int i = 0; i < np; i++) {
        size_t nb = is3d ? dst_img * (size_t)nz : dst_img;
        wt_patch_t *q = calloc(1, sizeof *q);
        uint8_t *buff = malloc(nb);
        if (!q || !buff) {
            free(q); free(buff);
            for (int j = 0; j < ai; j++) wt_patch_drop(items[j]);
            free(items); atomic_fetch_add(&g_wt_rej[WT_RJ_OTHER], 1); return 0;
        }
        q->k = k; q->serial = t->serial; q->level = (uint16_t)level; q->bpb = (uint8_t)bpb;
        q->x = (uint32_t)r->xoffset; q->y = (uint32_t)r->yoffset; q->w = (uint32_t)r->width; q->h = (uint32_t)r->height;
        q->row = (uint32_t)dst_row; q->data = buff;
        if (is3d) {
            q->layer = 0; q->z = (uint32_t)r->zoffset; q->d = (uint32_t)nz;
            uint64_t mn = lo[0], mx = hi[0]; for (int z = 1; z < nz; z++) { if (lo[z] < mn) mn = lo[z]; if (hi[z] > mx) mx = hi[z]; }
            q->lo = mn; q->hi = mx;
            for (int z = 0; z < nz; z++)
                for (size_t y = 0; y < hb; y++) memcpy(buff + (size_t)z * dst_img + y * dst_row, src + (size_t)z * img_s + y * row_s, wb);
        } else {
            q->layer = (uint16_t)lay[i]; q->z = 0; q->d = 1; q->lo = lo[i]; q->hi = hi[i];
            for (size_t y = 0; y < hb; y++) memcpy(buff + y * dst_row, src + (size_t)i * img_s + y * row_s, wb);
        }
        items[ai++] = q;
    }
    // write guest storage in block-linear layout, as the regular path does: ReadTexels and any full re-upload read it
    for (int z = 0; z < nz; z++) {
        dm_guest_write_prepare((uint8_t *)t->mem + lo[z], (size_t)(hi[z] - lo[z]));
        if (nvn_swizzle_region(&t->d, level, lay[z], slc[z], src + (size_t)z * img_s, row_s, x0, y0, (uint32_t)wb, (uint32_t)hb, t->mem)) {
            for (int j = 0; j < ai; j++) wt_patch_drop(items[j]);
            free(items); atomic_fetch_add(&g_wt_rej[WT_RJ_OTHER], 1); return 0;
        }
    }
    pthread_mutex_lock(&g_wt_mu);
    if (g_wt_queued_bytes + (size_t)total > WT_QUEUE_MAX_BYTES) {
        pthread_mutex_unlock(&g_wt_mu);
        for (int j = 0; j < ai; j++) wt_patch_drop(items[j]);
        free(items); return 0;
    }
    for (int j = 0; j < ai; j++) { items[j]->next = NULL; if (g_wt_tail) g_wt_tail->next = items[j]; else g_wt_head = items[j]; g_wt_tail = items[j]; }
    g_wt_queued_bytes += (size_t)total;
    atomic_store_explicit(&g_wt_pending_n, 1, memory_order_release);
    atomic_fetch_add(&g_wt_enqueued, (uint64_t)ai);
    pthread_mutex_unlock(&g_wt_mu);
    free(items);
    return 1;
}
static int packaged_tex(const tex_t *t);
static int lin_copy(vkimg_t *im, const tex_t *t, const vkfmt_t *f);
static void vk_tex_view_drop_all(vkimg_t *im);
// Images over the same memory with different descriptions (the storage key differs) are separate Vulkan images: on the Switch a texture sees what another
// one over its memory rendered, here it does not. They are linked both ways at creation (up to 8 each), and a sampled image older than an overlapping
// image's last rendering is logged ([alias] stale read), to find what a game reinterprets
static uint64_t g_wseq;
static void alias_link(vkimg_t *im) {
    for (uint32_t i = 0; i < g_by_key.cap; i++) {
        vkimg_t *o = g_by_key.vals[i]; if (!o || o == im || o->pool != im->pool || o->off >= im->off + im->size || im->off >= o->off + o->size) continue;
        if (im->novl < 8 && o->novl < 8) { im->ovl[im->novl++] = o; o->ovl[o->novl++] = im; }
    }
}
static void alias_unlink(vkimg_t *im) {
    for (int i = 0; i < im->novl; i++) { vkimg_t *o = im->ovl[i]; for (int j = 0; j < o->novl; j++) if (o->ovl[j] == im) { o->ovl[j] = o->ovl[--o->novl]; break; } }
    im->novl = 0;
}
static void alias_check(vkimg_t *im) {   // im is about to be sampled
    for (int i = 0; i < im->novl; i++) {
        vkimg_t *o = im->ovl[i]; if (o->wseq <= im->wseq || o->wseq <= im->rseen) continue;
        im->rseen = o->wseq;
        static int n; if (n++ < 200) VKLOG("[alias] stale read: %ux%u fmt %#x levels %u at %+lld..%+lld sampled, but %ux%u fmt %#x levels %u at %+lld..%+lld rendered over its memory later",
            im->w, im->h, im->nvn_format, im->levels, (long long)im->off, (long long)(im->off + im->size), o->w, o->h, o->nvn_format, o->levels, (long long)o->off, (long long)(o->off + o->size));
    }
}
extern uint64_t g_tex_frame;   // presents so far, for the packaged textures' last use (vk_tex_sweep)
// Images are kept per storage key until their pool goes, so a texture the game streams into memory another texture had before gets an image of its own and the old one
// stayed: Xenoblade Chronicles 3 streams its field textures through pools that live for good, the device's GPU memory grew by about 470 MB a minute while walking (6.3 GB
// after 20 minutes) and Android's low-memory killer ended the game. A new image takes over: the images of the same pool over its memory that were not looked up in the
// last EVICT_KEEP presents go (their memory now holds another texture; one drawn again is made and filled again). Called with g_img_mu held
enum { EVICT_KEEP = 60 };
static uint64_t g_img_n, g_img_bytes, g_img_alloc_bytes, g_img_evicted;   // live images and their bytes, images evicted so far (vk_tex_sweep's line)
static void img_drop(vkimg_t *im) {
#if defined(DM_OHOS)
    if (im->size >= (4 << 20) || im->alloc_size >= (8u << 20) || im->w >= 3000) {
        static int nd; if (nd < 120) { nd++;
            VKLOG("r4 img_drop #%d: %ux%u fmt=%#x size=%lld alloc=%llu packaged=%d gpu_w=%d atlas_wait=%d off=%+lld frame=%llu",
                nd, im->w, im->h, im->nvn_format, (long long)im->size, (unsigned long long)im->alloc_size, im->packaged, im->gpu_w, im->atlas_wait,
                (long long)im->off, (unsigned long long)g_tex_frame);
        }
    }
#endif
    if (im == g_atlas_wait) g_atlas_wait = NULL; pkg_watch_drop(im); vk_lrz_forget(im); free(im->bc_src); free(im->bc_img); if (im->lin_mem) nvn_dirty_release(im->lin_mem, im->lin_len); if (im->packaged && !im->pkg_released && im->pkg_mem) nvn_dirty_release(im->pkg_mem, im->pkg_len); g_img_n--; g_img_bytes -= im->size > 0 ? (uint64_t)im->size : 0; g_img_alloc_bytes -= im->alloc_size; alias_unlink(im); vk_tex_view_drop_all(im); if (im->sub) vk_defer_free_image_sub(im->img, im->sub); else vk_defer_free_image_sz(im->img, im->mem, im->alloc_size, im->mem_type); free(im); }
static void evict_overlaps(uint64_t pool, int64_t off, int64_t size) {
    akey ks[64]; int n = 0;
    for (uint32_t i = 0; i < g_by_key.cap && n < 64; i++) {
        vkimg_t *o = g_by_key.vals[i]; if (!o || o->pool != pool || o->off >= off + size || off >= o->off + o->size || g_tex_frame - o->used < EVICT_KEEP) continue;
        memcpy(&ks[n++], g_by_key.keys + (size_t)i * g_by_key.klen, sizeof(akey));
    }
    for (int j = 0; j < n; j++) { vkimg_t *o = nvn_hm_get(&g_by_key, &ks[j]); if (!o) continue; nvn_hm_del(&g_by_key, &ks[j]); img_drop(o); g_img_evicted++; }
}
static vkimg_t *vk_tex_(const tex_t *t);
#if defined(DM_OHOS)
// r4 diag: big-texture (>= 4 MB) image lifecycle / bind heartbeat
static void r4_big_trace(const tex_t *t, vkimg_t *im, int fresh, const char *wh) {
    if (!im || t->L.size < (4u << 20)) return;
    uint8_t st = (uint8_t)((fresh ? 1 : 0) | (im->packaged ? 2 : 0) | (im->gpu_w ? 4 : 0) | (im->atlas_wait ? 8 : 0) | (im->zero_pending ? 16 : 0));
    static int n; static uint64_t ncalls;
    ncalls++;
    if (st != im->r4_st || ncalls % 600 == 0) {
        im->r4_st = st;
        if (n < 240) { n++;
            VKLOG("r4 bigtex #%d [%s]: ser=%llu %ux%u fmt=%#x fresh=%d im=%p packaged=%d gpu_w=%d atlas_wait=%d zero_pending=%d alloc=%llu frame=%llu calls=%llu state=%u",
                n, wh, (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format, fresh, (void *)im, im->packaged, im->gpu_w, im->atlas_wait,
                (int)im->zero_pending, (unsigned long long)im->alloc_size, (unsigned long long)g_tex_frame, (unsigned long long)ncalls, (unsigned)st);
        }
    }
}
#endif
vkimg_t *vk_tex(const tex_t *t) { extern int g_prof_on; extern uint64_t g_prof_ns[8]; struct timespec a, b; if (g_prof_on) clock_gettime(CLOCK_MONOTONIC, &a);
    vkimg_t *im = vk_tex_(t); if (g_prof_on) { clock_gettime(CLOCK_MONOTONIC, &b); g_prof_ns[1] += (uint64_t)((b.tv_sec - a.tv_sec) * 1000000000ll + (b.tv_nsec - a.tv_nsec)); } return im; }
int vk_tex_is_live(const tex_t *t) {
    if (!t || !t->serial || t->magic != MAGIC('T', 'E', 'X', 0) || t->d.target == NVN_TEXTURE_TARGET_BUFFER) return 0;
    const vkfmt_t *f = vk_fmt(t->d.format);
    if (!f) return 0;
    akey k; memset(&k, 0, sizeof k); k.pool = (uint64_t)(uintptr_t)t->pool; k.off = t->off; k.d = t->d;
    k.d.flags &= NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_SPARSE | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET | NVN_TEXTURE_FLAGS_MINIMAL_LAYOUT | (f->depth || f->stencil ? 0 : NVN_TEXTURE_FLAGS_IMAGE);
    if (k.d.format == 0x38) k.d.format = 0x25;
    else if (k.d.format == 0x9B) k.d.format = 0x99;
    else if (k.d.format == 0x9C) k.d.format = 0x9A;
    pthread_mutex_lock(&g_img_mu);
    vkimg_t *im = t->pool ? nvn_hm_get(&g_by_key, &k) : nvn_hm_get(&g_by_serial, &t->serial);
    pthread_mutex_unlock(&g_img_mu);
    return im != NULL;
}
static uint64_t img_budget_bytes(void) {
    static uint64_t b = 1;
    if (b == 1) {
        const char *e = getenv("DM_VK_IMG_BUDGET_MB");
#if defined(DM_OHOS)
        b = (e && atoi(e) > 0 ? (uint64_t)atoi(e) : 1536ull) << 20;
#else
        b = e && atoi(e) > 0 ? (uint64_t)atoi(e) << 20 : 0;
#endif
    }
    return b;
}
static void tex_evict_budget(uint64_t budget);
static vkimg_t *vk_tex_(const tex_t *t) {
    if (!t || !t->serial || t->magic != MAGIC('T', 'E', 'X', 0)) return NULL;
    const vkfmt_t *f = vk_fmt(t->d.format);
    if (!f) { VKRED_ONCE(14, "texture format %#x has no Vulkan counterpart here (first case %ux%u target %d)", t->d.format, t->d.width, t->d.height, t->d.target); return NULL; }
    if (t->d.target == NVN_TEXTURE_TARGET_BUFFER) return NULL;   // buffer textures: texel buffer views of the pool (vk_tex_view)
    akey k; memset(&k, 0, sizeof k); k.pool = (uint64_t)(uintptr_t)t->pool; k.off = t->off; k.d = t->d;
    // flags that do not change the storage's layout are not part of the key: on the Switch two textures over the same memory that differ only in them see the
    // same texels. Xenoblade Chronicles 3 renders its shadow maps and depth-stencil buffer through textures with COMPRESSIBLE and samples them through others with
    // IMAGE added; as separate images those were never written, the shadows were total and the stencil's material tags 0, and its lit scene black. IMAGE stays
    // in the key for colour formats (it gives the image storage usage), not for depth and stencil, which cannot be storage images
    k.d.flags &= NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_SPARSE | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET | NVN_TEXTURE_FLAGS_MINIMAL_LAYOUT | (f->depth || f->stencil ? 0 : NVN_TEXTURE_FLAGS_IMAGE);
    // UNORM / sRGB twins (uncompressed RGBA8/RGBX8/BGRA8/BGRX8, BC1/2/3/7, and 14 ASTC pairs) over the same memory share
    // one mutable VkImage; vk_tex_view supplies the requested format view (prevents stale sRGB copies after GPU writes).
    k.d.format = nvn_srgb_canonical(k.d.format);
    int keyed = t->pool != NULL;
    pthread_mutex_lock(&g_img_mu);
    vkimg_t *im = keyed ? nvn_hm_get(&g_by_key, &k) : nvn_hm_get(&g_by_serial, &t->serial);
    int fresh = 0;
    if (!im) {
        if (keyed) evict_overlaps(k.pool, t->off, (int64_t)t->L.size);
        { uint64_t b = img_budget_bytes(); if (b && g_img_alloc_bytes > b) tex_evict_budget(b); }
        im = img_new(t, f); if (!im) { pthread_mutex_unlock(&g_img_mu); return NULL; }
        im->pool = k.pool; im->off = t->off; im->size = (int64_t)t->L.size; im->flags = t->d.flags; g_img_n++; g_img_bytes += t->L.size; g_img_alloc_bytes += im->alloc_size;
        if (keyed) { alias_link(im); nvn_hm_put(&g_by_key, &k, im); } else nvn_hm_put(&g_by_serial, &t->serial, im);
        fresh = 1;
    }
    im->used = g_tex_frame;
    pthread_mutex_unlock(&g_img_mu);
#if defined(DM_OHOS)
    r4_big_trace(t, im, fresh, "presub");
#endif
    if (!vk_sub_open()) return fresh ? NULL : im;   // looked up outside a submission (present): nothing can be recorded, a new image has no contents yet
    if (!fresh) wt_flush_key(&k);   // queued WriteTexels patches for this image: apply them on this submission's upload command buffer first
    if (t->mem && t->pool && nvn_sparse_pool(t->pool)) {
        if (!im->gpu_w && !(f->depth || f->stencil) && t->d.samples <= 1 && t->L.size > 0) {
            im->pkg_used = g_tex_frame;
            if (!im->packaged) { im->packaged = 1; pkg_upload(im, t, f, PKG_WHY_FIRST); }
            else {
                uint64_t sg = nvn_sparse_gen(), now = nvn_dirty_now();
                if (sg != im->sp_gen || now != im->pkg_seen) {
                    if (nvn_sparse_since(t->pool, (uint64_t)(uintptr_t)t->mem, t->L.size, im->sp_gen, im->pkg_stamp)) pkg_upload(im, t, f, PKG_WHY_SPARSE);
                    else { im->sp_gen = sg; im->pkg_seen = now; }
                }
            }
        } else if (fresh) {
            VkCommandBuffer ucb = vk_upload_cmd();
#if defined(DM_OHOS)
            vk_tex_prepare_rt(ucb, im);
            if (im->aspect == VK_IMAGE_ASPECT_COLOR_BIT && im->samples <= 1 && !f->compressed && !f->dec && (im->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
                if (defer_zero_on() && im->levels == 1 && im->layers == 1 && im->d == 1 && (uint64_t)im->w * im->h <= 16777216ull) {
                    im->zero_pending = 1;
                } else {
                    VkClearColorValue z = {{0, 0, 0, 0}};
                    VkImageSubresourceRange sr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, im->levels, 0, im->layers};
                    vkCmdClearColorImage(ucb, im->img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &sr);
                    vk_img_barrier_all(ucb);
                }
            }
#else
            vk_tex_prepare(ucb, im);
#endif
        }
    } else if (t->mem && lin_copy(im, t, f)) {}
    else if (t->mem && (packaged_tex(t) || (!im->gpu_w && !(f->depth || f->stencil) && !(t->pool && (t->pool->flags & NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS)) && nvn_ft_written(t) && (mtl_tex_cpu_written(t), 1)))) {
        im->pkg_used = g_tex_frame;
        if (!im->packaged) {
            // Do not clobber a shared image already populated by GPU work (e.g. CopyBufferToTexture into linear twin before sampling sRGB twin).
            if (im->atlas_wait) { /* cleared placeholder awaits the fill, vk_tex_watch_pkg uploads when ready */ }
            else if (!im->gpu_w) {
                if (atlas_defer_on() && f->dec && t->L.size >= (8u << 20) && t->mem) {
                    size_t good = 0;
                    if (!pkg_atlas_units(t, &good)) {
                        VkCommandBuffer ucb = vk_upload_cmd();
                        vk_tex_prepare_rt(ucb, im);
                        VkClearColorValue z = {{0, 0, 0, 0}};
                        VkImageSubresourceRange sr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, im->levels, 0, im->layers};
                        vkCmdClearColorImage(ucb, im->img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &sr);
                        vk_img_barrier_all(ucb);
                        im->atlas_wait = 1; im->atlas_age = 0; g_atlas_wait = im; g_atlas_t = *t; g_atlas_f = f;
                        static int nl; if (nl++ < 8) VKLOG("atlas wait: ser=%llu %ux%u first use with %zu/%zu valid units: placeholder cleared, following the fill",
                            (unsigned long long)t->serial, t->d.width, t->d.height, good, t->L.size / 15360);
                    } else { im->packaged = 1; pkg_upload(im, t, f, PKG_WHY_FIRST); }
                } else { im->packaged = 1; pkg_settle_wait(t, f); pkg_upload(im, t, f, PKG_WHY_FIRST); }
            }
        } else {
            uint64_t now = nvn_dirty_now();
            int dirty = ((!im->sparse_pkg && !im->pkg_span) || (now != im->pkg_seen && nvn_dirty_since_span(im->pkg_span, t->mem, t->L.size, im->pkg_stamp)));
            { const char *dg = getenv("DM_VK_TEXDIAG");   // diagnostic: does the re-upload check see writes to a big atlas after its upload?
              if (dg && atoi(dg) && t->d.width >= 3000) { static uint64_t lastlog; static int n;
                  if (n < 30 && (now - lastlog > 300000000ull)) { lastlog = now; n++; VKLOG("texdiag hold: ser=%llu %ux%u now=%llu pkg_seen=%llu pkg_stamp=%llu span=%d dirty=%d frame=%llu packaged=%d", (unsigned long long)t->serial, t->d.width, t->d.height, (unsigned long long)now, (unsigned long long)im->pkg_seen, (unsigned long long)im->pkg_stamp, im->pkg_span != NULL, dirty, (unsigned long long)g_tex_frame, im->packaged); } } }
            if (dirty) pkg_upload(im, t, f, PKG_WHY_BIND_DIRTY);   // pages written since the upload (or untracked storage)
            im->pkg_seen = now;
        }
    } else if (fresh) {
        if (!tex_init_fill(im, t, f)) {
            VkCommandBuffer ucb = vk_upload_cmd();
#if defined(DM_OHOS)
            vk_tex_prepare_rt(ucb, im);
            if (im->aspect == VK_IMAGE_ASPECT_COLOR_BIT && im->samples <= 1 && !f->compressed && !f->dec && (im->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
                if (defer_zero_on() && im->levels == 1 && im->layers == 1 && im->d == 1 && (uint64_t)im->w * im->h <= 16777216ull) {
                    im->zero_pending = 1;
                } else {
                    VkClearColorValue z = {{0, 0, 0, 0}};
                    VkImageSubresourceRange sr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, im->levels, 0, im->layers};
                    vkCmdClearColorImage(ucb, im->img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &sr);
                    vk_img_barrier_all(ucb);
                }
            }
#else
            vk_tex_prepare(ucb, im);
#endif
        }
    }
#if defined(DM_OHOS)
    r4_big_trace(t, im, fresh, "end");
#endif
    return im;
}
// Packaged textures give up their write protection (nvn_dirty_release; drawn again, they are uploaded and protected again) when not drawn for PKG_IDLE presents, and the
// least recently drawn ones beyond that while the protected runs, each splitting its pool's mapping, are more than PKG_RUNS (textures stay protected until the game writes them).
// Textures drawn in the last PKG_KEEP presents keep theirs (released, they would be uploaded again at once). Swept every 300 presents, with the pools whose mapping the
// protection has split most mapped again in one piece (nvn_dirty_defrag: Xenoblade Chronicles 3 went from 43,000 mappings after 25 minutes of walking, toward the kernel's
// limit of 65,530, to about 17,500)
enum { PKG_IDLE = 1800, PKG_KEEP = 60, PKG_RUNS = 8000 };   // about 60 s and 2 s at 30 fps; at most about 16,000 mappings for the protection
uint64_t g_tex_frame;
typedef struct { uint64_t used; vkimg_t *im; uint8_t is_key; uint8_t prio; akey key; } pkg_age;
static int pkg_age_cmp(const void *a, const void *b) {
    const pkg_age *pa = (const pkg_age *)a, *pb = (const pkg_age *)b;
    if (pa->prio != pb->prio) return pa->prio < pb->prio ? -1 : 1;
    return pa->used < pb->used ? -1 : pa->used > pb->used ? 1 : 0;
}
static void tex_evict_budget(uint64_t budget) {
    if (!budget) return;
#if defined(DM_OHOS)
    static uint64_t last_sweep = 0;
    static int g_budget_trim_lv = 0;
    uint64_t warn_b = budget * 85 / 100;
    int lv = g_img_alloc_bytes > budget ? 2 : (g_img_alloc_bytes > warn_b ? 1 : 0);
    if (!lv) { g_budget_trim_lv = 0; return; }
    int escalating = lv > g_budget_trim_lv;
    uint64_t cooldown = lv >= 2 ? 15u : 30u;
    if (!escalating && last_sweep && g_tex_frame >= last_sweep && g_tex_frame - last_sweep < cooldown) return;
    last_sweep = g_tex_frame;
    g_budget_trim_lv = lv;
    uint64_t done_f = vk_fence_done();
#else
    if (g_img_alloc_bytes <= budget) return;
    static uint64_t last_sweep = 0;
    int urgent = g_img_alloc_bytes > budget + (budget >> 2);
    if (!urgent && last_sweep && g_tex_frame >= last_sweep && g_tex_frame - last_sweep < 30) return;
    last_sweep = g_tex_frame;
#endif
    pkg_age *ev = NULL; size_t nev = 0, ecap = 0;
    for (int m = 0; m < 2; m++) {
        nvn_hmap *h = m ? &g_by_serial : &g_by_key;
        for (uint32_t i = 0; i < h->cap; i++) {
            vkimg_t *im = h->vals[i];
            if (!im) continue;
            uint8_t prio = 1;
#if defined(DM_OHOS)
            // Upstream f924e9295 idea: under residency pressure, prioritize evicting completed idle
            // GPU-written render targets (overwritten dynamic-res / transient RTs) before packaged textures.
            int is_rt = im->gpu_w && !im->packaged;
            uint64_t min_age = is_rt ? (lv >= 2 ? 4u : 12u) : (lv >= 2 ? 30u : 60u);
            if (g_tex_frame - im->used < min_age) continue;
            if (is_rt && im->last_use > done_f) continue;
            prio = is_rt ? 0 : 1;
#else
            if (g_tex_frame - im->used < (im->packaged ? 15u : 60u)) continue;
#endif
            if (nev == ecap) { ecap = ecap ? ecap * 2 : 512; pkg_age *nw = realloc(ev, ecap * sizeof *ev); if (!nw) break; ev = nw; }
            pkg_age item = {im->used, im, (uint8_t)(m == 0), prio, {0}};
            if (h->klen <= sizeof item.key) memcpy(&item.key, h->keys + (size_t)i * h->klen, h->klen);
            ev[nev++] = item;
        }
    }
    if (ev && nev) {
        qsort(ev, nev, sizeof *ev, pkg_age_cmp);
        uint64_t target = budget * 3 / 4, dropped = 0, dropped_rt = 0;
        for (size_t i = 0; i < nev && g_img_alloc_bytes > target; i++) {
            nvn_hmap *h = ev[i].is_key ? &g_by_key : &g_by_serial;
            if (nvn_hm_get(h, &ev[i].key) == ev[i].im) {
                if (ev[i].prio == 0) dropped_rt++;
                nvn_hm_del(h, &ev[i].key);
                img_drop(ev[i].im); g_img_evicted++; dropped++;
            }
        }
        if (dropped) {
            vk_drain_retired_slots();
            VKLOG("images budget sweep: evicted %llu idle images (%llu overwritten RTs), now %llu live (%.0f MB req / %.0f MB guest)", (unsigned long long)dropped, (unsigned long long)dropped_rt, (unsigned long long)g_img_n, g_img_alloc_bytes / 1048576.0, g_img_bytes / 1048576.0);
        }
    }
#if defined(DM_OHOS)
    if (g_img_alloc_bytes <= warn_b) g_budget_trim_lv = 0;
#endif
    free(ev);
}
void vk_tex_sweep(void) {
    ++g_tex_frame;
    uint64_t budget = img_budget_bytes();
#if defined(DM_OHOS)
    if (budget && g_tex_frame % 15 == 0 && __atomic_load_n(&g_img_alloc_bytes, __ATOMIC_RELAXED) > budget * 85 / 100) {
        pthread_mutex_lock(&g_img_mu);
        tex_evict_budget(budget);
        pthread_mutex_unlock(&g_img_mu);
    }
#else
    if (budget && g_tex_frame % 60 == 0 && __atomic_load_n(&g_img_alloc_bytes, __ATOMIC_RELAXED) > budget) {
        pthread_mutex_lock(&g_img_mu);
        tex_evict_budget(budget);
        pthread_mutex_unlock(&g_img_mu);
    }
#endif
    if (g_tex_frame % 300) return;
    uint64_t idle = 0, lru = 0, before = nvn_dirty_released();
    pthread_mutex_lock(&g_img_mu);
    pkg_age *v = NULL; size_t nv = 0, cap = 0;
    for (int m = 0; m < 2; m++) {
        nvn_hmap *h = m ? &g_by_serial : &g_by_key;
        for (uint32_t i = 0; i < h->cap; i++) {
            vkimg_t *im = h->vals[i];
            if (!im || !im->packaged || im->pkg_released || !im->pkg_mem) continue;
            if (g_tex_frame - im->pkg_used >= PKG_IDLE) { nvn_dirty_release(im->pkg_mem, im->pkg_len); im->pkg_released = 1; idle++; continue; }
            if (g_tex_frame - im->pkg_used < PKG_KEEP) continue;
            if (nv == cap) { cap = cap ? cap * 2 : 4096; pkg_age *nw = realloc(v, cap * sizeof *v); if (!nw) break; v = nw; }
            pkg_age item = {im->pkg_used, im, (uint8_t)(m == 0), {0}};
            v[nv++] = item;
        }
    }
    { int vk_pool_remap_ro(void *mem, size_t len); int nvn_dirty_defrag(int (*)(void *, size_t)); struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0); int d = nvn_dirty_defrag(vk_pool_remap_ro); clock_gettime(CLOCK_MONOTONIC, &t1); static uint64_t nd;
        if (d && (nd += d) <= 8) VKLOG("dirty-page tracking: %d pool(s) mapped again in one piece in %.1f ms (%llu so far)", d, (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6, (unsigned long long)nd); }
    int runs = nvn_dirty_runs();
    if (runs > PKG_RUNS && nv) {   // the least recently drawn first, in batches, until the runs are well under the budget
        qsort(v, nv, sizeof *v, pkg_age_cmp);
        for (size_t i = 0; i < nv && runs > PKG_RUNS * 3 / 4; ) {
            for (size_t e = i + 256; i < nv && i < e; i++) { nvn_dirty_release(v[i].im->pkg_mem, v[i].im->pkg_len); v[i].im->pkg_released = 1; lru++; }
            runs = nvn_dirty_runs();
        }
    }
    pthread_mutex_unlock(&g_img_mu);
    free(v);
    static uint64_t total; total += idle + lru;
    { extern void vk_mem_stats(uint64_t *, uint64_t *, uint64_t *); uint64_t pm = 0, im = 0, sm = 0; vk_mem_stats(&pm, &im, &sm);
      VKLOG("images: %llu live, %.0f MB of textures, %llu evicted | vk_mem: pool %llu MB, img_alloc %llu MB, scratch %llu MB, df_pending %llu MB",
            (unsigned long long)g_img_n, g_img_bytes / 1048576.0, (unsigned long long)g_img_evicted,
            (unsigned long long)pm, (unsigned long long)im, (unsigned long long)sm, (unsigned long long)vk_df_pending_mb()); }
    { static uint64_t pn; if (g_pkg_n != pn) { VKLOG("pkg uploads %llu -> %llu: %.1f ms total (%llu protect %.1f ms, deswizzle %.1f ms, cmd+copy %.1f ms, hash %.1f ms, decode %.1f ms)",
            (unsigned long long)pn, (unsigned long long)g_pkg_n, g_pkg_ns * 1e-6, (unsigned long long)g_pkg_prot_n, g_pkg_prot_ns * 1e-6, g_pkg_desw_ns * 1e-6, g_pkg_copy_ns * 1e-6, g_pkg_hash_ns * 1e-6, g_pkg_dec_ns * 1e-6); pn = g_pkg_n; } }
    pkg_prof_report();
    if ((idle || lru) && (g_tex_frame % 3000 == 0 || lru)) VKLOG("packaged textures: %llu not drawn for %d presents and %llu least recently drawn released their write protection (%llu pages; %llu so far); %d protected runs",
                    (unsigned long long)idle, PKG_IDLE, (unsigned long long)lru, (unsigned long long)(nvn_dirty_released() - before), (unsigned long long)total, runs);
}
static void vk_tex_drop_pool_imgs(const void *pool) {   // caller holds g_rmu + g_pool_life_rwl(w)
    pthread_mutex_lock(&g_img_mu);
    for (uint32_t i = 0; i < g_by_key.cap; i++) {
        if (!g_by_key.vals[i]) continue;
        akey k; memcpy(&k, g_by_key.keys + (size_t)i * g_by_key.klen, sizeof k);
        if (k.pool != (uint64_t)(uintptr_t)pool) continue;
        vkimg_t *im = g_by_key.vals[i]; nvn_hm_del(&g_by_key, &k); i = (uint32_t)-1;   // the table was rehashed by the delete: rescan
        img_drop(im);
    }
    pthread_mutex_unlock(&g_img_mu);
}
// CPU-written textures (WriteTexels / a dirty first use): packaged from now on
static nvn_hmap g_cpu_written = {.klen = sizeof(uint64_t)}; static pthread_mutex_t g_cw_mu = PTHREAD_MUTEX_INITIALIZER;
void mtl_tex_cpu_written(const tex_t *t) { if (!t->serial) return; pthread_mutex_lock(&g_cw_mu); nvn_hm_put(&g_cpu_written, &t->serial, (void *)1); pthread_mutex_unlock(&g_cw_mu); }
int vk_tex_cpu_rewritten(const tex_t *t) {
    if (!t || !t->serial || !t->mem || !t->pool || t->d.samples > 1 ||
        (t->d.flags & (NVN_TEXTURE_FLAGS_DISPLAY | NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)))
        return MTL_REWRITE_GPU;
    const vkfmt_t *f = vk_fmt(t->d.format);
    if (!f || f->depth || f->stencil) return MTL_REWRITE_GPU;
    akey k; memset(&k, 0, sizeof k); k.pool = (uint64_t)(uintptr_t)t->pool; k.off = t->off; k.d = t->d;
    k.d.flags &= NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_SPARSE | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET | NVN_TEXTURE_FLAGS_MINIMAL_LAYOUT | NVN_TEXTURE_FLAGS_IMAGE;
    pthread_mutex_lock(&g_img_mu);
    vkimg_t *im = nvn_hm_get(&g_by_key, &k);
    if (im && im->gpu_w) { pthread_mutex_unlock(&g_img_mu); return MTL_REWRITE_GPU_NOW; }
    if (im) im->pkg_seen = 0;
    pthread_mutex_unlock(&g_img_mu);
    mtl_tex_cpu_written(t);
    return MTL_REWRITE_UPLOADED;
}
// An explicit CPU write into the texture's storage (WriteTexels / packaged data) replaces what the GPU wrote there
// before, so the image that shares this storage key gives up its GPU-written ownership right here, at exact byte
// granularity (no host-page alignment involved: a 64x64 RGBA8 sprite misaligned in its pool counts too). Without it
// a staging texture whose offset was a former CopyTextureToTexture destination kept gpu_w = 1; the sibling
// NVNtexture a game populates with WriteTexels has a serial of its own, so packaged_tex() is false for the object
// the copy uses as its source and the !im->gpu_w gate in vk_tex_ skipped nvn_ft_written: CopyTextureToTexture kept
// copying the image's stale GPU content (another unit's limbs) onto neighbouring units. This is the Vulkan
// backend's counterpart of nvn_mtl.m's mtl_tex_storage_cpu_written / gws_clear (GitHub issue #3876, FINAL FANTASY
// TACTICS battle unit sprites).
void mtl_tex_storage_cpu_written(const tex_t *t) {
    if (!t || !t->mem || !t->L.size || !t->pool) return;
    const vkfmt_t *f = vk_fmt(t->d.format);
    if (!f) return;
    akey k; memset(&k, 0, sizeof k); k.pool = (uint64_t)(uintptr_t)t->pool; k.off = t->off; k.d = t->d;
    k.d.flags &= NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_SPARSE | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET | NVN_TEXTURE_FLAGS_MINIMAL_LAYOUT | (f->depth || f->stencil ? 0 : NVN_TEXTURE_FLAGS_IMAGE);
    if (k.d.format == 0x38) k.d.format = 0x25;
    else if (k.d.format == 0x9B) k.d.format = 0x99;
    else if (k.d.format == 0x9C) k.d.format = 0x9A;
    pthread_mutex_lock(&g_img_mu);
    vkimg_t *im = nvn_hm_get(&g_by_key, &k);
    if (im && im->gpu_w) { im->gpu_w = 0; im->pkg_seen = 0; bc_cache_reset(im); }   // the image holds GPU content now: the CPU upload must replace it (no incremental skip)
    pthread_mutex_unlock(&g_img_mu);
}
// Linear textures (LINEAR) in a pool are their storage on the Switch: the CPU writes the pool memory and the GPU reads it (Metal's tex_linear makes them on the pool buffer).
// Hades II rasterizes its glyphs on the CPU into a 1024x1216 R8 IMAGE|LINEAR atlas (pool CPU_UNCACHED|GPU_CACHED, no flush, no WriteTexels) and decodes its Bink movies
// into linear planes: as GPU-only images of zeros all text, the title art and the movies were blank. A Vulkan image cannot be bound to the pool's memory (a dedicated
// AHardwareBuffer import, bound to its buffer), so each upload command buffer that a submission's draws need it in copies it from the pool buffer on the GPU (lin_copy).
// The packaged path (CPU upload, re-upload on written pages) is the fallback; as the only path the page faults of the CPU's writes cost Hades II about 120 a frame and
// 2 million while loading. Not LINEAR_RENDER_TARGET: the GPU draws into those, and a copy from storage would replace what it drew
static int linear_tex(const tex_t *t) { return t->pool && (t->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) == NVN_TEXTURE_FLAGS_LINEAR; }
// lin_copy takes LINEAR_RENDER_TARGET textures too: Super Mario Bros. Wonder's CPU writes its sky's four 64x1 RGBA16F gradients straight into such textures (NVN flags 0x40)
// that nothing draws into, and as GPU-only images of zeros the sky drew diagonal bands of saturated colour over every level. What the GPU draws into one (gpu_w) stays, as for a
// cleared or copied linear texture, until the CPU writes its storage again. The packaged path (linear_tex) still leaves them out: a re-upload there would replace a drawing
static int linear_storage(const tex_t *t) { return t->pool && (t->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)); }
extern uint64_t g_up_gen;
static int lin_copy(vkimg_t *im, const tex_t *t, const vkfmt_t *f) {   // 1 = the image holds its storage as of this upload buffer
    if (!linear_storage(t) || im->levels != 1 || im->d != 1 || im->layers != 1 || f->bw > 1 || f->bh > 1 || !f->bpb || im->aspect != VK_IMAGE_ASPECT_COLOR_BIT) return 0;
    size_t stride = t->d.stride ? t->d.stride : (size_t)im->w * f->bpb; VkBuffer b; VkDeviceSize o;
    if (stride % f->bpb || stride < (size_t)im->w * f->bpb || !vk_buf_at((uint64_t)(uintptr_t)t->mem, (uint64_t)stride * (im->h - 1) + (uint64_t)im->w * f->bpb, &b, &o) || o % f->bpb) return 0;
    // the GPU wrote it (a clear, a copy, a storage write): it holds that until the CPU writes its storage again, which its pages, set read-only, tell
    size_t len = stride * (im->h - 1) + (size_t)im->w * f->bpb;
    if (im->gpu_w && !im->lin_mem) { nvn_dirty_site(7 /* NVN_SITE_TEX_LIN */); nvn_dirty_protect(t->mem, len); nvn_dirty_site(0); im->lin_stamp = nvn_dirty_now(); im->lin_span = nvn_dirty_span(t->mem, len); im->lin_mem = t->mem; im->lin_len = len; return 1; }
    if (im->gpu_w) { if (!nvn_dirty_since_span(im->lin_span, t->mem, len, im->lin_stamp)) return 1; nvn_dirty_release(im->lin_mem, im->lin_len); im->lin_mem = NULL; im->gpu_w = 0; im->lin_gen = 0; }
    VkCommandBuffer cb = vk_upload_cmd();
    if (im->lin_gen == g_up_gen) return 1;
    im->lin_gen = g_up_gen;
    vk_img_barrier_all(cb);   // after the reads of earlier submissions
    if (im->layout != VK_IMAGE_LAYOUT_GENERAL) vk_tex_prepare(cb, im);
    VkBufferImageCopy r = {o, (uint32_t)(stride / f->bpb), 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {im->w, im->h, 1}};
    vkCmdCopyBufferToImage(cb, b, im->img, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
    im->col_clean_valid = 0;
    return 1;
}
static int packaged_tex(const tex_t *t) {
    if (t->has_layout || linear_tex(t)) return 1;
    pthread_mutex_lock(&g_cw_mu); int r = nvn_hm_get(&g_cpu_written, &t->serial) != NULL; pthread_mutex_unlock(&g_cw_mu);
    return r;
}
void mtl_tex_init(const tex_t *t) { (void)t; }
int mtl_tex_release(tex_t *t) { (void)t; return 0; }   // images belong to their storage key, dropped with the pool
int mtl_tex_gpu_owned(uint64_t serial) { (void)serial; return 0; }

// ---------------- views ----------------
typedef struct vview { VkImageView v; VkImageViewType type; VkFormat fmt; uint32_t lv0, nlv, ly0, nly; VkComponentMapping swz; VkImageAspectFlags aspect; int attach; struct vview *next; } vview;   // attach: an attachment view (its usage differs from a sampling view's)
static nvn_hmap g_views = {.klen = sizeof(vkimg_t *)};   // vkimg_t* → vview list
static pthread_mutex_t g_view_mu = PTHREAD_MUTEX_INITIALIZER;
extern uint64_t g_tex_gen;
static void vk_tex_view_drop_all(vkimg_t *im) {
    pthread_mutex_lock(&g_view_mu);
    vview *v = nvn_hm_get(&g_views, &im); g_tex_gen++;
    while (v) { vview *n = v->next; vk_defer_free_view(v->v); free(v); v = n; }
    nvn_hm_del(&g_views, &im);
    pthread_mutex_unlock(&g_view_mu);
}
static VkComponentSwizzle swz_comp(int nvn) {   // NVN swizzle enum: 0 zero 1 one 2 R 3 G 4 B 5 A
    switch (nvn) { case 0: return VK_COMPONENT_SWIZZLE_ZERO; case 1: return VK_COMPONENT_SWIZZLE_ONE; case 2: return VK_COMPONENT_SWIZZLE_R; case 3: return VK_COMPONENT_SWIZZLE_G; case 4: return VK_COMPONENT_SWIZZLE_B; default: return VK_COMPONENT_SWIZZLE_A; }
}
static VkComponentSwizzle apply(VkComponentSwizzle outer, const VkComponentMapping *inner, VkComponentSwizzle self) {   // outer picks a channel of what inner produces
    if (outer == VK_COMPONENT_SWIZZLE_IDENTITY) outer = self;
    switch (outer) {
    case VK_COMPONENT_SWIZZLE_R: return inner->r == VK_COMPONENT_SWIZZLE_IDENTITY ? VK_COMPONENT_SWIZZLE_R : inner->r;
    case VK_COMPONENT_SWIZZLE_G: return inner->g == VK_COMPONENT_SWIZZLE_IDENTITY ? VK_COMPONENT_SWIZZLE_G : inner->g;
    case VK_COMPONENT_SWIZZLE_B: return inner->b == VK_COMPONENT_SWIZZLE_IDENTITY ? VK_COMPONENT_SWIZZLE_B : inner->b;
    case VK_COMPONENT_SWIZZLE_A: return inner->a == VK_COMPONENT_SWIZZLE_IDENTITY ? VK_COMPONENT_SWIZZLE_A : inner->a;
    default: return outer;
    }
}
// Startup-only A/B: descriptor caches do not support a live mode switch.
static pthread_once_t g_swizzle_once = PTHREAD_ONCE_INIT;
static int g_legacy_swizzle, g_swizzle_log;
static void swizzle_init(void) {
    const char *s = getenv("DM_VK_LEGACY_SWIZZLE");
    g_legacy_swizzle = s && !strcmp(s, "1");
    s = getenv("DM_VK_LOGVIEW"); g_swizzle_log = s && atoi(s) > 0;
}
__thread VkFormat vk_view_fmt; __thread uint32_t vk_view_layers;
#if defined(DM_OHOS)
static uint32_t vk_fmt_texel_bytes(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8_UNORM: case VK_FORMAT_R8_SNORM: case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_SINT:
        return 1;
    case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R8G8_SNORM: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8_SINT:
    case VK_FORMAT_R16_UNORM: case VK_FORMAT_R16_SNORM: case VK_FORMAT_R16_UINT: case VK_FORMAT_R16_SINT: case VK_FORMAT_R16_SFLOAT:
        return 2;
    case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SNORM: case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R8G8B8A8_SINT: case VK_FORMAT_R8G8B8A8_SRGB:
    case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_A2B10G10R10_UINT_PACK32: case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
    case VK_FORMAT_R16G16_UNORM: case VK_FORMAT_R16G16_SNORM: case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16_SFLOAT:
    case VK_FORMAT_R32_UINT: case VK_FORMAT_R32_SINT: case VK_FORMAT_R32_SFLOAT:
        return 4;
    case VK_FORMAT_R16G16B16A16_UNORM: case VK_FORMAT_R16G16B16A16_SNORM: case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R16G16B16A16_SINT: case VK_FORMAT_R16G16B16A16_SFLOAT:
    case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32_SINT: case VK_FORMAT_R32G32_SFLOAT:
        return 8;
    case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_R32G32B32A32_SINT: case VK_FORMAT_R32G32B32A32_SFLOAT:
        return 16;
    default: return 0;
    }
}
VkImageView vk_tex_view(const tex_t *t, const view_t *vw, int dim, int arrayed, int as_attachment, vkimg_t **img_out) {
    return vk_tex_view_fmt(t, vw, dim, arrayed, as_attachment, VK_FORMAT_UNDEFINED, img_out);
}
VkImageView vk_tex_view_fmt(const tex_t *t, const view_t *vw, int dim, int arrayed, int as_attachment, VkFormat fmt_override, vkimg_t **img_out) {
#else
VkImageView vk_tex_view(const tex_t *t, const view_t *vw, int dim, int arrayed, int as_attachment, vkimg_t **img_out) {
#endif
    vkimg_t *im = vk_tex(t); if (img_out) *img_out = im;
    if (!im) return VK_NULL_HANDLE;
    if (as_attachment) { im->wseq = ++g_wseq; im->gpu_w = 1; } else if (im->novl) alias_check(im);
    vk_watch(im, as_attachment ? "attachment" : "sampled or image");
    if (!as_attachment) { void vk_texdump_note(vkimg_t *im); vk_texdump_note(im); }
    const vkfmt_t *f = vk_fmt(vw && vw->set_format ? vw->format : t->d.format); if (!f) f = vk_fmt(t->d.format);
    uint32_t lv0 = vw && vw->set_levels ? (vw->base_level > im->mip_skip ? vw->base_level - im->mip_skip : 0) : 0;
    uint32_t nlv = vw && vw->set_levels ? vw->nlevels : im->levels - lv0;
    if (lv0 >= im->levels) lv0 = im->levels - 1; if (!nlv || lv0 + nlv > im->levels) nlv = im->levels - lv0;
    // a 3D image drawn into: the view's layers are depth slices of its level (the image is 2D-array compatible). Xenoblade Chronicles 3 renders its 16x16x16 colour grading
    // LUT one slice per pass through 2D views at layers 0-15; clamped to the image's one layer, every slice went to slice 0, and the graded title sky came out flat blue
    uint32_t nlay = as_attachment && im->vtype == VK_IMAGE_VIEW_TYPE_3D ? (im->d >> lv0 ? im->d >> lv0 : 1) : im->layers;
    uint32_t ly0 = vw && vw->set_layers ? vw->min_layer : 0;
    if (ly0 >= nlay) { VKRED_ONCE(207, "texture view starts at layer %u past the %u of its image: an empty slot", ly0, nlay); return VK_NULL_HANDLE; }
    uint32_t nly = vw && vw->set_layers && vw->nlayers ? vw->nlayers : nlay - ly0;
    int target = vw && vw->set_target ? vw->target : im->target;
    VkImageViewType type = vtype_of(target);
    // what the shader declares wins over the object's target (a 2D render target sampled as an array, a cube face read as 2D)
    if (dim != 0xff && !as_attachment) {
        VkImageViewType want = dim == 0 ? (arrayed ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D) : dim == 1 ? (arrayed ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D) :
                               dim == 2 ? VK_IMAGE_VIEW_TYPE_3D : dim == 3 ? (arrayed ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE) : type;
        if (want == VK_IMAGE_VIEW_TYPE_2D && type == VK_IMAGE_VIEW_TYPE_2D_ARRAY) nly = 1;
        if ((want == VK_IMAGE_VIEW_TYPE_CUBE || want == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) && nly % 6) {
            if (im->layers >= 6 && (ly0 + nly) * 6 <= nlay) { ly0 *= 6; nly *= 6; }
            else want = type;   // not a cube: keep it as it is
        }
        if (want == VK_IMAGE_VIEW_TYPE_CUBE) nly = 6;
        if (want == VK_IMAGE_VIEW_TYPE_3D && im->d == 1) want = type;
        if ((want == VK_IMAGE_VIEW_TYPE_1D || want == VK_IMAGE_VIEW_TYPE_1D_ARRAY) != (type == VK_IMAGE_VIEW_TYPE_1D || type == VK_IMAGE_VIEW_TYPE_1D_ARRAY)) want = type;
        type = want;
    }
    if (as_attachment) { type = im->layers > 1 && nly > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : (im->vtype == VK_IMAGE_VIEW_TYPE_3D ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D); nlv = 1; }
    if (type == VK_IMAGE_VIEW_TYPE_2D || type == VK_IMAGE_VIEW_TYPE_1D || type == VK_IMAGE_VIEW_TYPE_3D) nly = 1;
    if (ly0 + nly > nlay) {
        uint32_t cut = nlay - ly0;
        if (type == VK_IMAGE_VIEW_TYPE_CUBE || type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) cut -= cut % 6;
        if (type == VK_IMAGE_VIEW_TYPE_CUBE && cut > 6) cut = 6;
        if (!cut) { VKRED_ONCE(207, "texture view has no usable layers from %u of %u (type %d): an empty slot", ly0, nlay, type); return VK_NULL_HANDLE; }
        nly = cut;
    }
    if (type == VK_IMAGE_VIEW_TYPE_CUBE && nly > 6) nly = 6;
    VkImageAspectFlags aspect = im->aspect;
    if (aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT) && !as_attachment)
        aspect = (!f->depth || t->stencil || (vw && vw->set_dsmode && vw->dsmode == 1)) ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;   // (STENCIL8 alone may be stored combined)
    VkComponentMapping swz = f->swz;
    if (!as_attachment) {
        pthread_once(&g_swizzle_once, swizzle_init);
        // An explicit view swizzle overrides the texture's; both select from the format mapping.
        if (t->set_swz && (g_legacy_swizzle || !(vw && vw->set_swizzle))) { VkComponentMapping o = swz; swz.r = apply(swz_comp(t->swz & 7), &o, VK_COMPONENT_SWIZZLE_R); swz.g = apply(swz_comp(t->swz >> 3 & 7), &o, VK_COMPONENT_SWIZZLE_G);
                          swz.b = apply(swz_comp(t->swz >> 6 & 7), &o, VK_COMPONENT_SWIZZLE_B); swz.a = apply(swz_comp(t->swz >> 9 & 7), &o, VK_COMPONENT_SWIZZLE_A); }
        if (vw && vw->set_swizzle) { VkComponentMapping o = swz; swz.r = apply(swz_comp(vw->swz[0]), &o, VK_COMPONENT_SWIZZLE_R); swz.g = apply(swz_comp(vw->swz[1]), &o, VK_COMPONENT_SWIZZLE_G);
                                     swz.b = apply(swz_comp(vw->swz[2]), &o, VK_COMPONENT_SWIZZLE_B); swz.a = apply(swz_comp(vw->swz[3]), &o, VK_COMPONENT_SWIZZLE_A); }
    } else swz = (VkComponentMapping){0};
    VkFormat fmt = f->vk;
    const vkfmt_t *imf = vk_fmt(im->nvn_format);   // (a BC format decoded on the CPU counts as compressed: its view keeps the decoded image's format)
    if ((im->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT) || (f->compressed || f->dec) != (imf->compressed || imf->dec) || (f->dec && f->vk != imf->vk && f->vk != srgb_twin(imf->vk)) || (f->dec && f->dbpp != imf->dbpp)) fmt = im->fmt;   // depth views and block-size changes keep the image's format
#if defined(DM_OHOS)
    // Storage image format aliasing (e.g. FFT's uirender.tec reads RGBA8Unorm window texture through an r32ui view):
    // when the shader declares a compatible same-texel-size format on a mutable uncompressed colour image, cast the view.
    if (fmt_override != VK_FORMAT_UNDEFINED && fmt_override != fmt && !as_attachment &&
        im->aspect == VK_IMAGE_ASPECT_COLOR_BIT && !im->fixed_fmt && !f->compressed && !f->dec &&
        vk_fmt_texel_bytes(fmt_override) && vk_fmt_texel_bytes(fmt_override) == vk_fmt_texel_bytes(im->fmt)) {
        VkFormatProperties ofp; vkGetPhysicalDeviceFormatProperties(V.pd, fmt_override, &ofp);
        if (ofp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) {
            fmt = fmt_override;
            swz = (VkComponentMapping){0};   // storage image views must use identity swizzle
        } else { static int n; if (n++ < 8) VKLOG("[RED] storage image alias refused: format %d has no STORAGE_IMAGE on this device (image fmt %d, texture ID %d)", (int)fmt_override, (int)im->fmt, -1); }
    } else if (fmt_override != VK_FORMAT_UNDEFINED && fmt_override != fmt && !as_attachment) {
        static int n; if (n++ < 8) VKLOG("storage image alias skipped: override %d vs image fmt %d (fixed_fmt %d, texel %u/%u, storage usage %d)",
                                          (int)fmt_override, (int)im->fmt, im->fixed_fmt, vk_fmt_texel_bytes(fmt_override), vk_fmt_texel_bytes(im->fmt),
                                          (im->usage & VK_IMAGE_USAGE_STORAGE_BIT) ? 1 : 0);
    }
#endif
    if (im->fixed_fmt && fmt != im->fmt && fmt != srgb_twin(im->fmt)) { fmt = im->fmt; static int n; if (n++ < 8) VKLOG("[RED] view format %d of a format-listed image (%d, DM_VK_UBWC): the image's own used", f->vk, im->fmt); }
    pthread_mutex_lock(&g_view_mu);
    // Count before cache hits; the startup logging flag avoids per-hit environment reads.
    if (!as_attachment && t->set_swz && vw && vw->set_swizzle) {
        static uint64_t hits;
        uint64_t n = ++hits;
        if (g_swizzle_log && (n <= 32 || !(n & (n - 1))))
            VKLOG("swizzle-double: hits=%llu legacy=%d nvn=%#x viewfmt=%#x packed=%#x view=%u/%u/%u/%u base=%d/%d/%d/%d final=%d/%d/%d/%d %ux%u pool=%#llx+%#llx",
                  (unsigned long long)n, g_legacy_swizzle, t->d.format, vw->set_format ? vw->format : t->d.format, (unsigned)t->swz,
                  vw->swz[0], vw->swz[1], vw->swz[2], vw->swz[3], f->swz.r, f->swz.g, f->swz.b, f->swz.a,
                  swz.r, swz.g, swz.b, swz.a, im->w, im->h, (unsigned long long)(uintptr_t)im->pool, (unsigned long long)im->off);
    }
    vview *head = nvn_hm_get(&g_views, &im);
    for (vview *v = head; v; v = v->next)
        if (v->type == type && v->fmt == fmt && v->lv0 == lv0 && v->nlv == nlv && v->ly0 == ly0 && v->nly == nly && v->aspect == aspect && v->attach == (as_attachment != 0) && !memcmp(&v->swz, &swz, sizeof swz)) { pthread_mutex_unlock(&g_view_mu); vk_view_fmt = fmt; vk_view_layers = nly; return v->v; }
    VkImageViewUsageCreateInfo uci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, NULL, 0};
    VkFormatProperties fp; vkGetPhysicalDeviceFormatProperties(V.pd, fmt, &fp);
    uci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (as_attachment) uci.usage = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0) | (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : 0);
#if defined(DM_OHOS)
    else if (im->samples <= 1 && (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) uci.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
#else
    else if ((t->d.flags & NVN_TEXTURE_FLAGS_IMAGE) && (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) uci.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
#endif
    // DM_VK_LOGVIEW=1 (start-up, diagnostic): the first sampled views, with the format actually
    // used, the channel mapping and the image's storage key (for DM_VK_TEXDUMP). Default off.
    { static int vn, last = -1; const char *vl = getenv("DM_VK_LOGVIEW"); int want = vl ? atoi(vl) : 0;
      if (want != last) { last = want; vn = 0; }   // a DM_CTL "env" line re-arms the 80-line budget in the current scene
      if (want > 0 && !as_attachment && vn < 80) { vn++;
          VKLOG("view: nvn %#x imfmt %d fmt %d swz %d/%d/%d/%d %ux%u lv%u ly%u pool %#llx+%#llx tswz %d vswz %d",
                t->d.format, im->fmt, fmt, swz.r, swz.g, swz.b, swz.a, im->w, im->h, lv0, ly0,
                (unsigned long long)(uintptr_t)im->pool, (unsigned long long)im->off, t->set_swz, vw && vw->set_swizzle); } }
    VkImageViewCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, &uci, 0, im->img, type, fmt, swz, {aspect, lv0, nlv, ly0, nly}};
    VkImageView view; VkResult r = vkCreateImageView(V.dev, &ci, NULL, &view);
    if (r) { pthread_mutex_unlock(&g_view_mu); VKRED_ONCE(15, "vkCreateImageView failed (%d): type %d format %d levels %u+%u layers %u+%u of image %ux%ux%u", r, type, fmt, lv0, nlv, ly0, nly, im->w, im->h, im->layers); return VK_NULL_HANDLE; }
    vview *nv = calloc(1, sizeof *nv); *nv = (vview){view, type, fmt, lv0, nlv, ly0, nly, swz, aspect, as_attachment != 0, head};
    nvn_hm_put(&g_views, &im, nv);
    pthread_mutex_unlock(&g_view_mu);
    vk_view_fmt = fmt; vk_view_layers = nly;
    return view;
}

// ---------------- texture / sampler ID tables ----------------
// A registration as the replay of each submission sees it. NVN's texture pool is memory the GPU reads as it runs, and a game rewrites an ID once the work
// that used it is done; with the replay on its own thread (DM_NVN_ASYNC) a submission is replayed after the game has gone on, and Xenoblade Chronicles 3
// rewrites about 90 IDs a second with other textures: a frame replayed late drew with the next frame's textures (whole-screen garbage while the camera
// turned). So each registration keeps the number of replay jobs queued when it was made, and a job sees the newest one made before it was queued
// (nvn_jobs_queued / nvn_replaying_job, gfx/nvn/hle_nvn.c); without a replay thread that is always the newest. TREG_OLD older ones per ID, kept for IDs rewritten
enum { TREG_OLD = 3 };
typedef struct { tex_t t; view_t v; uint8_t ok, has_v; uint64_t seq; } treg_ver;
typedef struct { treg_ver cur; treg_ver *old; } treg_t;   // old: TREG_OLD earlier versions, newest first (allocated at the first rewrite)
static treg_t *g_treg; static int g_ntreg;
static uint64_t *g_treg_occ; static int g_ntreg_occ;   // 1-bit occupancy map mirroring g_treg[id].cur.ok (under g_rmu)
uint64_t g_tex_gen = 1;   // changes whenever a texture ID is registered again or views go (gfx_vk_exec.c's per-submission view cache)
uint64_t g_samp_gen = 1;  // changes whenever a sampler ID is registered with other parameters (gfx_vk_exec.c samp_cached and the descriptor set memo)
static samp_par *g_sreg; static uint8_t *g_sreg_ok; static VkSampler *g_samp; static int g_nsreg;
static uint64_t *g_sreg_occ; static int g_nsreg_occ;   // 1-bit occupancy map mirroring g_sreg_ok[sid] (under g_rmu)
static inline void occ_grow(uint64_t **bm, int *nwords, int nslots) {
    int need = (nslots + 63) >> 6;
    if (need <= *nwords) return;
    *bm = realloc(*bm, (size_t)need * sizeof(uint64_t));
    memset(*bm + *nwords, 0, (size_t)(need - *nwords) * sizeof(uint64_t));
    *nwords = need;
}
static inline void occ_set(uint64_t *bm, int id, int on) {
    uint64_t bit = 1ull << (id & 63);
    if (on) bm[id >> 6] |= bit; else bm[id >> 6] &= ~bit;
}
// Samplers as a bind saw them. Super Mario Odyssey hands out sampler IDs from a cache of slots and registers a slot again with other parameters while a command
// buffer it has not submitted yet still binds that ID: the first pass of its bloom (a 400x228 chain, the level read chosen by the sampler's LOD range 0..0) bound a
// sampler that was then registered again as LOD 1..1 to 3..3, and read the chain's previous upsampled level. The bloom came out 2.7 times too strong for that frame:
// the glow around the moon flashed while the camera turned, in about 1% of frames (3 of 332 first passes; issue #42). Every registration that changes an ID's
// parameters counts (g_sregs), each bind records the count when it was made (mtl_samp_seq, hle_nvn.c), and a bind resolves its sampler to the newest version
// registered before it (vk_samp_at): SREG_OLD earlier versions are kept per ID. DM_NVN_SAMP_SNAP=0 (live, gfx_vk_exec.c): the newest, as before
enum { SREG_OLD = 3 };
typedef struct { samp_par p; uint64_t seq; } sreg_ver;
static uint64_t *g_sseq; static sreg_ver *g_sold; static uint64_t g_sregs;   // the current version's count, SREG_OLD older ones per ID (newest first)
uint64_t mtl_samp_seq(void) { return __atomic_load_n(&g_sregs, __ATOMIC_ACQUIRE); }
static pthread_mutex_t g_rmu = PTHREAD_MUTEX_INITIALIZER;
__attribute__((weak)) uint64_t nvn_jobs_queued(void) { return 0; }
__attribute__((weak)) uint64_t nvn_replaying_job(void) { return 0; }
static pthread_rwlock_t g_pool_life_rwl = PTHREAD_RWLOCK_INITIALIZER;
void vk_pool_life_rlock(void) { pthread_rwlock_rdlock(&g_pool_life_rwl); }
void vk_pool_life_runlock(void) { pthread_rwlock_unlock(&g_pool_life_rwl); }
void vk_tex_drop_pool(const void *pool) {   // pool finalized: retire its descriptor registrations before tearing down its images
    if (!pool) return;
    pthread_rwlock_wrlock(&g_pool_life_rwl);
    pthread_mutex_lock(&g_rmu);
    int dropped = 0;
    for (int i = 0; i < g_ntreg; i++) {
        if (g_treg[i].cur.ok && (const void *)g_treg[i].cur.t.pool == pool) {
            g_treg[i].cur.ok = 0; if (g_treg_occ) occ_set(g_treg_occ, i, 0); dropped++;
#if defined(DM_OHOS)
            vk_seen_clear((uint32_t)i);
#endif
        }
        if (g_treg[i].old) {
            for (int k = 0; k < TREG_OLD; k++) {
                if (g_treg[i].old[k].ok && (const void *)g_treg[i].old[k].t.pool == pool) {
                    g_treg[i].old[k].ok = 0; dropped++;
                }
            }
        }
    }
    if (dropped) g_tex_gen++;
    vk_tex_drop_pool_imgs(pool);
    pthread_mutex_unlock(&g_rmu);
    pthread_rwlock_unlock(&g_pool_life_rwl);
}
void mtl_reg_tex(int tid, const tex_t *t, const view_t *v) {
    if (tid < 0) return;
    if (t && t->pool && t->pool->magic != MAGIC('P', 'O', 'O', 'L')) t = NULL;
    const char *lt = getenv("DM_VK_LOG_TID"); if (lt && tid == atoi(lt)) VKLOG("reg tex %d: serial %llu pool %p+%#llx", tid, (unsigned long long)(t ? t->serial : 0), (const void *)(t ? t->pool : NULL), (unsigned long long)(t ? t->off : 0));
    uint64_t seq = nvn_jobs_queued();
    pthread_mutex_lock(&g_rmu);
    if (tid >= g_ntreg) { int n = tid + 1024; g_treg = realloc(g_treg, n * sizeof *g_treg); memset(g_treg + g_ntreg, 0, (n - g_ntreg) * sizeof *g_treg); g_ntreg = n; occ_grow(&g_treg_occ, &g_ntreg_occ, n); }
    g_tex_gen++; treg_t *r = &g_treg[tid];
    if (r->cur.ok && seq) {   // keep the one replaced for the jobs queued before this registration
        if (!r->old) r->old = calloc(TREG_OLD, sizeof *r->old);
        if (r->old) { memmove(r->old + 1, r->old, sizeof *r->old * (TREG_OLD - 1)); r->old[0] = r->cur; }
    }
    r->cur.ok = t != NULL; if (t) r->cur.t = *t; r->cur.has_v = v != NULL; if (v) r->cur.v = *v; r->cur.seq = seq;
    occ_set(g_treg_occ, tid, r->cur.ok);
    pthread_mutex_unlock(&g_rmu);
}
void mtl_unreg_tex_range(int base, int count) {
    if (base < 0) { count += base; base = 0; }
    if (count <= 0) return;
    uint64_t seq = nvn_jobs_queued();
    pthread_mutex_lock(&g_rmu);
    int end = base + count;
    if (end > g_ntreg) end = g_ntreg;
    if (base < end && g_treg_occ) {
        int changed = 0;
        int w0 = base >> 6, w1 = (end - 1) >> 6;
        for (int w = w0; w <= w1; w++) {
            uint64_t mask = ~0ull;
            if (w == w0) mask &= (~0ull << (base & 63));
            if (w == w1 && (end & 63)) mask &= (1ull << (end & 63)) - 1ull;
            uint64_t bits = g_treg_occ[w] & mask;
            if (!bits) continue;
            g_treg_occ[w] &= ~bits;
            while (bits) {
                int b = __builtin_ctzll(bits);
                bits &= bits - 1;
                int tid = (w << 6) + b;
                treg_t *r = &g_treg[tid];
                if (r->cur.ok) {
                    if (seq) {
                        if (!r->old) r->old = calloc(TREG_OLD, sizeof *r->old);
                        if (r->old) { memmove(r->old + 1, r->old, sizeof *r->old * (TREG_OLD - 1)); r->old[0] = r->cur; }
                    }
                    r->cur.ok = 0; r->cur.has_v = 0; r->cur.seq = seq;
                    changed = 1;
#if defined(DM_OHOS)
                    vk_seen_clear((uint32_t)tid);
#endif
                }
            }
        }
        if (changed) g_tex_gen++;
    }
    pthread_mutex_unlock(&g_rmu);
}
void mtl_set_tex_pool_n(int n) { (void)n; }
void vk_tex_pool_move(int from, int to, int count) {
    if (count <= 0 || from == to || from < 0 || to < 0) return;
    pthread_mutex_lock(&g_rmu);
    int need = to + count;
    if (need > g_ntreg) {
        int n = need + 1024;
        g_treg = realloc(g_treg, (size_t)n * sizeof *g_treg);
        memset(g_treg + g_ntreg, 0, (size_t)(n - g_ntreg) * sizeof *g_treg);
        g_ntreg = n;
        occ_grow(&g_treg_occ, &g_ntreg_occ, n);
    }
    for (int i = 0; i < count; i++) {
        int s = from + i, d = to + i;
        free(g_treg[d].old);
        g_treg[d].old = NULL;
        if (s < g_ntreg && g_treg[s].cur.ok) {
            g_treg[d] = g_treg[s];
            memset(&g_treg[s], 0, sizeof g_treg[s]);
            occ_set(g_treg_occ, d, 1);
            occ_set(g_treg_occ, s, 0);
        } else {
            memset(&g_treg[d], 0, sizeof g_treg[d]);
            occ_set(g_treg_occ, d, 0);
            if (s < g_ntreg) {
                free(g_treg[s].old);
                memset(&g_treg[s], 0, sizeof g_treg[s]);
                occ_set(g_treg_occ, s, 0);
            }
        }
#if defined(DM_OHOS)
        vk_seen_clear((uint32_t)s);
#endif
    }
    g_tex_gen++;
    pthread_mutex_unlock(&g_rmu);
}
static __thread treg_ver t_treg;   // the version a lookup found, copied (the table may be rewritten or grow meanwhile)
vkimg_t *vk_tex_by_id(int tid, const view_t **view_out, const tex_t **tex_out) {
    uint64_t job = nvn_replaying_job();
    pthread_mutex_lock(&g_rmu);
    const treg_ver *r = tid > 0 && tid < g_ntreg ? &g_treg[tid].cur : NULL;
    if (r && job && r->seq >= job && g_treg[tid].old)   // registered after this job was queued: the newest earlier one
        for (int k = 0; k < TREG_OLD; k++) { const treg_ver *o = &g_treg[tid].old[k]; if (!o->ok) break; r = o; if (o->seq < job) break; }
    int ok = r && r->ok; if (ok) t_treg = *r;
    pthread_mutex_unlock(&g_rmu);
    if (!ok) return NULL;
    if (view_out) *view_out = t_treg.has_v ? &t_treg.v : NULL; if (tex_out) *tex_out = &t_treg.t;
    return (vkimg_t *)1;   // presence only: the caller makes the view with vk_tex_view
}
static VkSamplerAddressMode wrap(int w) {
    switch (w) { case 1: return VK_SAMPLER_ADDRESS_MODE_REPEAT; case 6: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT; case 2: case 3: return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
                 case 4: case 5: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER; default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE; }
}
static VkCompareOp cmp_op(int f) { return f >= 1 && f <= 8 ? (VkCompareOp)(f - 1) : VK_COMPARE_OP_ALWAYS; }   // NVN NEVER..ALWAYS = 1..8, Vulkan 0..7 in the same order
static VkSampler make_sampler(const samp_par *p) {
    VkSamplerCustomBorderColorCreateInfoEXT cb = {VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT};
    VkSamplerReductionModeCreateInfo rd = {VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO, NULL, p->reduction == 1 ? VK_SAMPLER_REDUCTION_MODE_MIN : p->reduction == 2 ? VK_SAMPLER_REDUCTION_MODE_MAX : VK_SAMPLER_REDUCTION_MODE_WEIGHTED_AVERAGE};
    VkSamplerCreateInfo ci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, p->reduction ? &rd : NULL};
    ci.magFilter = p->magf ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    ci.minFilter = p->minf == 1 || p->minf == 3 || p->minf == 5 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    ci.mipmapMode = p->minf == 4 || p->minf == 5 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    ci.addressModeU = wrap(p->ws); ci.addressModeV = wrap(p->wt); ci.addressModeW = wrap(p->wr);
    ci.mipLodBias = p->lod_bias;
    static int aniso_env = -1;
    if (aniso_env < 0) aniso_env = nvn_aniso_env(getenv("DM_NVN_ANISO"));
    float aniso = nvn_aniso_floor(p->minf, p->magf, p->cmp_mode, p->reduction, p->lod_min, p->lod_max, p->aniso, aniso_env);
    ci.anisotropyEnable = aniso > 1.0f; ci.maxAnisotropy = aniso > V.max_aniso ? V.max_aniso : aniso;
    ci.compareEnable = p->cmp_mode == 1; ci.compareOp = cmp_op(p->cmp_func);
    // 非 mip 过滤忽略 LOD 范围，只读基础层；保留 mip 过滤的显式零上限。
    // Vulkan 允许负 minLod，但要求 maxLod >= minLod。
    ci.minLod = p->minf <= 1 ? 0.f : p->lod_min;
    ci.maxLod = p->minf <= 1 ? 0.25f : p->lod_max;
    if (ci.maxLod < ci.minLod) ci.maxLod = ci.minLod;
    int border = ci.addressModeU == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER || ci.addressModeV == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER || ci.addressModeW == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    ci.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    if (border) {
        const float *b = p->border;
        if (b[0] == 0 && b[1] == 0 && b[2] == 0 && b[3] == 1) ci.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        else if (b[0] == 1 && b[1] == 1 && b[2] == 1 && b[3] == 1) ci.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
        else if ((b[0] || b[1] || b[2] || b[3]) && V.has_custom_border) {
            ci.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT; memcpy(cb.customBorderColor.float32, b, 16); cb.format = VK_FORMAT_UNDEFINED;
            cb.pNext = (void *)ci.pNext; ci.pNext = &cb;
        }
    }
    VkSampler s; VkResult sr = vkCreateSampler(V.dev, &ci, NULL, &s);
    if (sr) { VKRED_ONCE(99, "vkCreateSampler failed (%d): minf %d magf %d lod %g..%g aniso %g", sr, p->minf, p->magf, p->lod_min, p->lod_max, p->aniso); return VK_NULL_HANDLE; }
    return s;
}
volatile int g_vk_samp_log;   // DM_VK_SAMP_LOG=<n> (live, gfx_vk_exec.c x_read): the next n sampler registrations, in time order with the replay's lines
void mtl_unreg_samp_range(int base, int count) {
    if (base < 0) { count += base; base = 0; }
    if (count <= 0) return;
    pthread_mutex_lock(&g_rmu);
    int end = base + count;
    if (end > g_nsreg) end = g_nsreg;
    if (base < end && g_sreg_occ) {
        int changed = 0;
        int w0 = base >> 6, w1 = (end - 1) >> 6;
        for (int w = w0; w <= w1; w++) {
            uint64_t mask = ~0ull;
            if (w == w0) mask &= (~0ull << (base & 63));
            if (w == w1 && (end & 63)) mask &= (1ull << (end & 63)) - 1ull;
            uint64_t bits = g_sreg_occ[w] & mask;
            if (!bits) continue;
            g_sreg_occ[w] &= ~bits;
            while (bits) {
                int b = __builtin_ctzll(bits);
                bits &= bits - 1;
                int sid = (w << 6) + b;
                if (g_sreg_ok[sid]) {
                    sreg_ver *o = g_sold + (size_t)sid * SREG_OLD;
                    memmove(o + 1, o, sizeof *o * (SREG_OLD - 1));
                    o[0] = (sreg_ver){g_sreg[sid], g_sseq[sid]};
                    g_sreg_ok[sid] = 0;
                    g_samp[sid] = VK_NULL_HANDLE;
                    g_sseq[sid] = __atomic_add_fetch(&g_sregs, 1, __ATOMIC_RELEASE);
                    changed = 1;
                }
            }
        }
        if (changed) __atomic_fetch_add(&g_samp_gen, 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_rmu);
}
void mtl_reg_samp(int sid, const samp_par *sp) {
    if (sid < 0) return;
    if (!sp) { mtl_unreg_samp_range(sid, 1); return; }
    if (g_vk_samp_log > 0) { extern uint64_t g_tex_frame; g_vk_samp_log--; LOG("[vk] sampler registered: id %d lod %g..%g min %d (present %llu, thread %d)", sid, sp->lod_min, sp->lod_max, sp->minf, (unsigned long long)g_tex_frame, (int)gettid()); }
    pthread_mutex_lock(&g_rmu);
    if (sid >= g_nsreg) { int n = sid + 256; g_sreg = realloc(g_sreg, n * sizeof *g_sreg); g_sreg_ok = realloc(g_sreg_ok, n); g_samp = realloc(g_samp, n * sizeof *g_samp);
        g_sseq = realloc(g_sseq, n * sizeof *g_sseq); g_sold = realloc(g_sold, (size_t)n * SREG_OLD * sizeof *g_sold);
        memset(g_sreg_ok + g_nsreg, 0, n - g_nsreg); memset(g_samp + g_nsreg, 0, (n - g_nsreg) * sizeof *g_samp); memset(g_sseq + g_nsreg, 0, (n - g_nsreg) * sizeof *g_sseq);
        memset(g_sold + (size_t)g_nsreg * SREG_OLD, 0, (size_t)(n - g_nsreg) * SREG_OLD * sizeof *g_sold); g_nsreg = n; occ_grow(&g_sreg_occ, &g_nsreg_occ, n); }
    if (!g_sreg_ok[sid] || memcmp(&g_sreg[sid], sp, sizeof *sp)) {
        sreg_ver *o = g_sold + (size_t)sid * SREG_OLD;
        if (g_sreg_ok[sid]) { memmove(o + 1, o, sizeof *o * (SREG_OLD - 1)); o[0] = (sreg_ver){g_sreg[sid], g_sseq[sid]}; }
        g_sreg[sid] = *sp; g_sreg_ok[sid] = 1; occ_set(g_sreg_occ, sid, 1); g_samp[sid] = VK_NULL_HANDLE; g_sseq[sid] = __atomic_add_fetch(&g_sregs, 1, __ATOMIC_RELEASE); __atomic_fetch_add(&g_samp_gen, 1, __ATOMIC_RELEASE); }   // samplers are cached by parameters below
    pthread_mutex_unlock(&g_rmu);
}
static nvn_hmap g_samp_cache = {.klen = sizeof(samp_par)};   // samp_par → VkSampler (VkSamplers are never destroyed: few distinct parameter sets)
static const samp_par *samp_at(int sid, uint64_t seq);
void vk_samp_describe_at(int sid, uint64_t seq, char *out, size_t n) {   // the registered parameters a bind made after seq registrations sees (traces; 0: the newest)
    pthread_mutex_lock(&g_rmu);
    if (sid > 0 && sid < g_nsreg && g_sreg_ok[sid]) { const samp_par *p = samp_at(sid, seq); snprintf(out, n, "sampler %d: wrap %d %d %d min %d mag %d lod %g..%g bias %g aniso %g cmp %d/%d red %d border %g %g %g %g", sid, p->ws, p->wt, p->wr,
        p->minf, p->magf, p->lod_min, p->lod_max, p->lod_bias, p->aniso, p->cmp_mode, p->cmp_func, p->reduction, p->border[0], p->border[1], p->border[2], p->border[3]); }
    else snprintf(out, n, "sampler %d: not registered (dummy)", sid);
    pthread_mutex_unlock(&g_rmu);
}
void vk_samp_describe(int sid, char *out, size_t n) { vk_samp_describe_at(sid, 0, out, n); }
static const samp_par *samp_at(int sid, uint64_t seq) {   // under g_rmu: the version a bind made after seq registrations sees; NULL when not registered
    if (sid <= 0 || sid >= g_nsreg || !g_sreg_ok[sid]) return NULL;
    if (!seq || g_sseq[sid] <= seq) return &g_sreg[sid];
    const sreg_ver *o = g_sold + (size_t)sid * SREG_OLD;
    for (int k = 0; k < SREG_OLD; k++) if (o[k].seq && o[k].seq <= seq) return &o[k].p;
    return &g_sreg[sid];   // older than what is kept: the newest
}
VkSampler vk_samp_at(int sid, uint64_t seq, int nearest) {   // the sampler a bind made after seq registrations sees (gfx_vk_exec.c samp_for)
    pthread_mutex_lock(&g_rmu);
    VkSampler s = VK_NULL_HANDLE; const samp_par *q = samp_at(sid, seq);
    if (q) { samp_par p = *q;
        if (nearest) { p.magf = 0; p.minf = p.minf == 1 ? 0 : p.minf == 3 || p.minf == 4 || p.minf == 5 ? 2 : p.minf; p.aniso = 1; p.reduction = 0; }
        if (!(s = nvn_hm_get(&g_samp_cache, &p)) && (s = make_sampler(&p))) nvn_hm_put(&g_samp_cache, &p, s); }
    pthread_mutex_unlock(&g_rmu);
    return s;
}
VkSampler vk_samp_by_id(int sid) {
    pthread_mutex_lock(&g_rmu);
    VkSampler s = VK_NULL_HANDLE;
    if (sid > 0 && sid < g_nsreg && g_sreg_ok[sid]) {
        s = g_samp[sid];
        if (!s) { s = nvn_hm_get(&g_samp_cache, &g_sreg[sid]); if (!s) { s = make_sampler(&g_sreg[sid]); if (s) nvn_hm_put(&g_samp_cache, &g_sreg[sid], s); } g_samp[sid] = s; }
    }
    pthread_mutex_unlock(&g_rmu);
    return s;
}
// The same sampler without filtering, for integer views: Maxwell reads integer texels unfiltered whatever the sampler says, while Vulkan forbids linear filtering of
// formats without SAMPLED_IMAGE_FILTER_LINEAR (Pokémon Legends: Arceus samples R8_UINT and R32_UINT views with trilinear samplers; the validation layer named them)
VkSampler vk_samp_by_id_nearest(int sid) {   // cached by its parameters, as the samplers themselves
    pthread_mutex_lock(&g_rmu);
    VkSampler s = VK_NULL_HANDLE;
    if (sid > 0 && sid < g_nsreg && g_sreg_ok[sid]) {
        samp_par p = g_sreg[sid]; p.magf = 0; p.minf = p.minf == 1 ? 0 : p.minf == 3 || p.minf == 4 || p.minf == 5 ? 2 : p.minf; p.aniso = 1; p.reduction = 0;
        if (!(s = nvn_hm_get(&g_samp_cache, &p)) && (s = make_sampler(&p))) nvn_hm_put(&g_samp_cache, &p, s);
    }
    pthread_mutex_unlock(&g_rmu);
    return s;
}
VkSampler vk_dummy_sampler(void) {
    static VkSampler s; if (s) return s;
    samp_par p = {0}; p.magf = 1; p.minf = 1; p.lod_max = 1000; p.aniso = 1; s = make_sampler(&p); return s;
}
// ---------------- dummies: what an unbound slot reads (zeros) ----------------
VkImageView vk_dummy_view(int dim, int arrayed, int ms, int storage, int is_int) {
    static VkImageView cache[4][2][2][2][2]; static vkimg_t *imgs[4][2][2][2]; static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    int d = dim == 0 ? 0 : dim == 2 ? 2 : dim == 3 ? 3 : 1; arrayed = !!arrayed; ms = !!ms && d == 1; storage = !!storage; is_int = !!is_int;
    pthread_mutex_lock(&mu);
    VkImageView v = cache[d][arrayed][ms][storage][is_int];
    if (!v) {
        vkimg_t **pi = &imgs[d][ms][storage][is_int];
        if (!*pi) {
            tex_t t; memset(&t, 0, sizeof t); t.magic = MAGIC('T', 'E', 'X', 0); t.serial = 1;
            t.d.format = is_int ? 0x27 : 0x25; t.d.width = t.d.height = 1; t.d.depth = d == 3 ? 12 : 6; t.d.levels = 1; t.d.samples = ms ? 4 : 0;
            t.d.target = d == 0 ? 3 : d == 2 ? 2 : d == 3 ? 9 : ms ? 6 : 4; t.d.flags = storage ? NVN_TEXTURE_FLAGS_IMAGE : 0;
            if (d == 2) t.d.depth = 1;
            *pi = img_new(&t, vk_fmt(t.d.format));
            VkCommandBuffer cb = vk_upload_cmd(); vk_tex_prepare(cb, *pi);
            VkClearColorValue z = {{0}}; VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS};
            if (!ms) vkCmdClearColorImage(cb, (*pi)->img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &rg);
        }
        vkimg_t *im = *pi;
        VkImageViewType type = d == 0 ? (arrayed ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D) : d == 2 ? VK_IMAGE_VIEW_TYPE_3D : d == 3 ? (arrayed ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE) : (arrayed ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D);
        uint32_t nly = type == VK_IMAGE_VIEW_TYPE_CUBE ? 6 : type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY ? 12 : arrayed ? im->layers : 1;
        VkImageViewCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, im->img, type, im->fmt, {0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, nly}};
        VKCHK(vkCreateImageView(V.dev, &ci, NULL, &v)); cache[d][arrayed][ms][storage][is_int] = v;
    }
    pthread_mutex_unlock(&mu);
    return v;
}
VkBufferView vk_dummy_tbuf(int storage) {
    static VkBufferView v[2]; static VkBuffer b; static VkDeviceMemory m; storage = !!storage;
    if (v[storage]) return v[storage];
    if (!b) {
        VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 65536, VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE};
        VKCHK(vkCreateBuffer(V.dev, &bi, NULL, &b)); VkMemoryRequirements req; vkGetBufferMemoryRequirements(V.dev, b, &req);
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size, vk_mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0)};
        VKCHK(vkAllocateMemory(V.dev, &ai, NULL, &m)); VKCHK(vkBindBufferMemory(V.dev, b, m, 0));
        void *p; VKCHK(vkMapMemory(V.dev, m, 0, VK_WHOLE_SIZE, 0, &p)); memset(p, 0, 65536);
    }
    VkBufferViewCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, NULL, 0, b, VK_FORMAT_R32_UINT, 0, 65536};
    VKCHK(vkCreateBufferView(V.dev, &ci, NULL, &v[storage]));
    return v[storage];
}
// a buffer texture's texel buffer view over its pool (cached by texture contents: the registered copy)
VkBufferView vk_tbuf_view(const tex_t *t) {
    static nvn_hmap cache = {.klen = 24}; static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    // keyed by the pool too: a pool finalized and another made at the same address has a new VkBuffer, and the old one's memory is freed once the GPU is past it. Keyed by address
    // alone, the view over the old buffer was handed out again and shaders read and wrote freed memory, which the kernel gives to newer buffers (Xenoblade Chronicles 3: the
    // allocator kept inside one of its memory pools had its tree bins overwritten during the opening movie, and malloc crashed at the next scene)
    vkpool_t *pl = t->mem ? vk_pool_of((uint64_t)(uintptr_t)t->mem, 1) : NULL;
    struct { uint64_t mem, pool; uint32_t fmt, n; } k = {(uint64_t)(uintptr_t)t->mem, pl ? pl->serial : 0, (uint32_t)t->d.format, t->d.width};
    pthread_mutex_lock(&mu);
    VkBufferView v = nvn_hm_get(&cache, &k);
    if (!v) {
        const vkfmt_t *f = vk_fmt(t->d.format); VkBuffer b; VkDeviceSize off;
        if (f && t->mem && vk_buf_at((uint64_t)(uintptr_t)t->mem, (uint64_t)t->d.width * f->bpb, &b, &off) && off % V.props.limits.minTexelBufferOffsetAlignment == 0) {
            VkBufferViewCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, NULL, 0, b, f->vk, off, (VkDeviceSize)t->d.width * f->bpb};
            if (vkCreateBufferView(V.dev, &ci, NULL, &v)) v = VK_NULL_HANDLE; else nvn_hm_put(&cache, &k, v);
        } else VKRED_ONCE(16, "buffer texture not in a pool or misaligned (format %#x, %u elements)", t->d.format, t->d.width);
    }
    pthread_mutex_unlock(&mu);
    return v;
}
// ReadTexels from guest storage, undoing block-linear layout (handles CPU-decoded BCn textures and tex_dirty_upload textures read off the submit thread)
static void read_texels_storage(const tex_t *t, unsigned level, unsigned layer0, const NVNcopyRegion *r, uint8_t *dst, size_t row, size_t img) {
    int nvn_sparse_pool(const void *pool);
    uint64_t nvn_sparse_copy(const void *pool, void *dst, uint64_t a, uint64_t n);
    int bw, bh, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    size_t wb = (size_t)((r->width + bw - 1) / bw) * (size_t)bpb, hb = (size_t)((r->height + bh - 1) / bh);
    size_t x0 = (size_t)(r->xoffset / bw) * (size_t)bpb, y0 = (size_t)(r->yoffset / bh);
    size_t nz = r->depth ? (size_t)r->depth : 1;
    int is3d = t->d.target == NVN_TEXTURE_TARGET_3D;
    size_t cp = wb < row ? wb : row;
    const uint8_t *mem = t->mem; uint8_t *part = NULL;
    if (t->pool && nvn_sparse_pool(t->pool)) {
        part = malloc(t->L.size ? t->L.size : 1);
        if (!part) { for (size_t z = 0; z < nz; z++) for (size_t y = 0; y < hb; y++) memset(dst + z * img + y * row, 0, cp); return; }
        nvn_sparse_copy(t->pool, part, (uint64_t)(uintptr_t)t->mem, t->L.size);
        mem = part;
    }
    uint32_t lw = t->d.width >> level; if (!lw) lw = 1;
    uint32_t lh = t->d.height >> level; if (!lh) lh = 1;
    uint32_t lz = is3d ? (t->d.depth >> level ? t->d.depth >> level : 1) : 1;
    size_t lp = (size_t)((lw + bw - 1) / bw) * (size_t)bpb, lr = (size_t)((lh + bh - 1) / bh);
    uint8_t *lin = malloc(lp * lr * lz);
    if (!lin) { free(part); for (size_t z = 0; z < nz; z++) for (size_t y = 0; y < hb; y++) memset(dst + z * img + y * row, 0, cp); return; }
    for (size_t z = 0; z < nz; z++) {
        unsigned layer = is3d ? 0 : layer0 + (unsigned)r->zoffset + (unsigned)z;
        if ((is3d && z == 0) || !is3d) if (nvn_deswizzle(&t->d, level, layer, mem, lin, lp)) { VKRED_ONCE(18, "ReadTexels deswizzle failed (format %#x target %d)", t->d.format, t->d.target); break; }
        const uint8_t *src = lin + (is3d ? ((size_t)r->zoffset + z) * lp * lr : 0);
        for (size_t y = 0; y < hb; y++) memcpy(dst + z * img + y * row, src + (y0 + y) * lp + x0, cp);
    }
    free(lin); free(part);
}
#if defined(DM_OHOS)
uint64_t vk_tex_write_fence(const tex_t *t) {
    if (!t || !t->serial || t->magic != MAGIC('T', 'E', 'X', 0) || t->d.target == NVN_TEXTURE_TARGET_BUFFER) return 0;
    const vkfmt_t *f = vk_fmt(t->d.format);
    if (!f) return 0;
    akey k; memset(&k, 0, sizeof k); k.pool = (uint64_t)(uintptr_t)t->pool; k.off = t->off; k.d = t->d;
    k.d.flags &= NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_SPARSE | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET | NVN_TEXTURE_FLAGS_MINIMAL_LAYOUT | (f->depth || f->stencil ? 0 : NVN_TEXTURE_FLAGS_IMAGE);
    if (k.d.format == 0x38) k.d.format = 0x25;
    else if (k.d.format == 0x9B) k.d.format = 0x99;
    else if (k.d.format == 0x9C) k.d.format = 0x9A;
    pthread_mutex_lock(&g_img_mu);
    vkimg_t *im = t->pool ? nvn_hm_get(&g_by_key, &k) : nvn_hm_get(&g_by_serial, &t->serial);
    uint64_t wf = im ? im->write_fence : 0;
    pthread_mutex_unlock(&g_img_mu);
    return wf;
}
#endif
// CPU readback of texels (ReadTexels): for CPU-written/packaged textures read directly from guest storage; the rest are copied from the GPU image to scratch memory
void mtl_read_texels(const tex_t *t, unsigned level, unsigned layer0, const NVNcopyRegion *r, uint8_t *dst, size_t row, size_t img) {
    if (t && t->mem && !linear_tex(t) && t->d.samples <= 1 && (packaged_tex(t) || nvn_ft_written(t))) {
        const vkfmt_t *f = vk_fmt(t->d.format);
        int gpu_w = 0;
        if (f && !f->dec) {
            akey k; memset(&k, 0, sizeof k); k.pool = (uint64_t)(uintptr_t)t->pool; k.off = t->off; k.d = t->d;
            k.d.flags &= NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_SPARSE | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET | NVN_TEXTURE_FLAGS_MINIMAL_LAYOUT | (f->depth || f->stencil ? 0 : NVN_TEXTURE_FLAGS_IMAGE);
    // UNORM / sRGB twins (uncompressed RGBA8/RGBX8/BGRA8/BGRX8, BC1/2/3/7, and 14 ASTC pairs) over the same memory share
    // one mutable VkImage; vk_tex_view supplies the requested format view (prevents stale sRGB copies after GPU writes).
    k.d.format = nvn_srgb_canonical(k.d.format);
            pthread_mutex_lock(&g_img_mu);
            vkimg_t *im = t->pool ? nvn_hm_get(&g_by_key, &k) : nvn_hm_get(&g_by_serial, &t->serial);
            gpu_w = im && im->gpu_w;
            pthread_mutex_unlock(&g_img_mu);
        }
        if (!gpu_w) { read_texels_storage(t, level, layer0, r, dst, row, img); return; }
    }
    void mtl_sub_begin(void); uint64_t mtl_sub_commit(void); int mtl_wait(uint64_t, uint64_t);
    mtl_sub_begin();
    vkimg_t *im = vk_tex(t); const vkfmt_t *f = vk_fmt(t->d.format);
    size_t depth = r->depth ? r->depth : 1;
    if (!im || !f) { mtl_sub_commit(); for (size_t z = 0; z < depth; z++) for (int y = 0; y < r->height; y++) memset(dst + z * img + (size_t)y * row, 0, row); return; }
    if (f->dec) { VKRED_ONCE(17, "ReadTexels of a BC texture decoded on the CPU: zeros returned"); mtl_sub_commit(); for (size_t z = 0; z < depth; z++) for (int y = 0; y < (r->height + 3) / 4; y++) memset(dst + z * img + (size_t)y * row, 0, row); return; }
    unsigned bw = f->bw ? f->bw : 1, bh = f->bh ? f->bh : 1;
    size_t pitch = (size_t)((r->width + bw - 1) / bw) * f->bpb, rows = (r->height + bh - 1) / bh;
    VkBuffer sb; VkDeviceSize so; uint8_t *p = vk_scratch(pitch * rows * depth, 16, &sb, &so);
    VkCommandBuffer cb = vk_cmd(); vk_tex_prepare(cb, im); vk_img_barrier_all(cb);
    int is3d = im->d > 1;
    VkBufferImageCopy c = {so, 0, 0, {im->aspect & VK_IMAGE_ASPECT_COLOR_BIT ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_DEPTH_BIT, level, is3d ? 0 : layer0 + (uint32_t)r->zoffset, is3d ? 1 : (uint32_t)depth},
                           {r->xoffset, r->yoffset, is3d ? r->zoffset : 0}, {(uint32_t)r->width, (uint32_t)r->height, is3d ? (uint32_t)depth : 1}};
    vkCmdCopyImageToBuffer(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, sb, 1, &c);
    mtl_wait(mtl_sub_commit(), ~0ull);
    for (size_t z = 0; z < depth; z++) for (size_t y = 0; y < rows; y++) memcpy(dst + z * img + y * row, p + (z * rows + y) * pitch, pitch < row ? pitch : row);
}
