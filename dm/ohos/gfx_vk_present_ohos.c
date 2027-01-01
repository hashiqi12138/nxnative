// The window side of the Vulkan backend on HarmonyOS (the counterpart of dm/android/gfx_vk_present.c): an OHNativeWindow from the
// XComponent → VkSurfaceOHOS → swapchain, a present thread that blits the game's window texture into the swapchain image and presents
// (aspect-fit, no crop stretch), and the mtl_* entry points the NVN layer calls.
// Not here yet, and not needed for a first picture: the touch-gamepad overlay, the FPS counter, display-timing pacing (the FIFO swapchain
// paces instead), frame shots. Their callers are stubbed below so the shared code links unchanged.
#include <qos/qos.h>   // OH_QoS_SetThreadQoS: the present thread's scheduling class
#include "gfx_vk.h"
#include "nvn_mtl.h"
#include <native_window/external_window.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

uint64_t dm_guest_frame(void);   // hle_os.c: presented guest frames (what DM_KEYS timestamps)
extern pthread_mutex_t g_vk_queue_mu;   // gfx_vk_core.c: the one queue
extern void dm_ohos_surface_size(int *, int *);   // front_ohos.c: the XComponent's surface size (OHOS has no ANativeWindow)
void dm_perf_frame(double period); void dm_perf_frame_cost(int64_t replay_ns, int64_t gpu_ns); void dm_perf_pin_replay(void);

static VkSurfaceKHR g_surf; static VkSwapchainKHR g_swap;
static VkExtent2D g_sext; static VkFormat g_sfmt;
static uint32_t g_ni; static VkImage g_simg[8]; static VkImageView g_sview[8];
static VkFormat g_want;
static VkCommandPool g_ppool;
static VkSemaphore g_acq[8], g_done_sem[8]; static VkFence g_pfence[8]; static VkCommandBuffer g_pcb[8];
static uint32_t g_pi; static uint64_t g_presents;
static pthread_mutex_t g_present_mu = PTHREAD_MUTEX_INITIALIZER;   // the swapchain against the window going away
static _Atomic int g_lost;                                          // the window was destroyed: rebuild the swapchain on the next present
// The present thread's scheduling class, reported by mtl_present_qos for the "[nvn] thread policy" line. The host's
// frame threads raise themselves through compat's thread_policy_set, but the present thread is this port's own
// (present_thread) and was never raised: it ran at QoS 0, so each frame's blit competed with background work and the
// present path's time swung between 9 and 31 ms. Measured on the device (2026-11-16): the replay thread reported
// "demoted in 301 of 301 frames" while "present QoS 0".
// P3.3: OpenGTX tells the platform this is a game (opengtx_ohos.c). Declared here because the present path is
// where the frame count lives; the implementation is a no-op when the library is absent.
int dm_opengtx_init(const char *package, const char *app_version, int target_fps, int vulkan);
void dm_opengtx_frame(uint64_t frames_presented);
void dm_opengtx_shutdown(void);
void dm_gameperf_sample(void);   // DM_GAMEPERF=1: read the GPU's real clock/load back (opengtx_ohos.c)
static _Atomic uint32_t g_present_qos;

// ---- XEngine spatial upscale (DM_VK_XEG_UPSCALE=1, default off) -------------------------------------------------
// Replaces the present NEAREST blit with XEngine Kit's GPU upscale (XEG_spatial_upscale, libxengine.so, dlopen/dlsym:
// the NDK ships no import library). The game's window texture stays its own size (BOTW: 1920x1080; DM_RENDER_SCALE
// lowers the 3D views inside it, not the window), so this is the final window→screen upscale, letterbox kept through
// the input/output regions. Structures and layouts as xeg_vulkan_spatial_upscale.h and its demo: no sType/pNext,
// input SHADER_READ_ONLY_OPTIMAL and output COLOR_ATTACHMENT_OPTIMAL at the CmdRender call, both restored after.
// Any refusal (library, symbols, extension, format mismatch, create failure) falls back to the blit, frame by frame.
typedef struct { VkExtent2D inputSize; VkRect2D inputRegion; VkExtent2D outputSize; VkRect2D outputRegion; VkFormat format; float sharpness; } xeg_up_info;
typedef struct { VkImageView inputImage; VkImageView outputImage; } xeg_up_desc;
typedef void *xeg_up_t;   // VK_DEFINE_HANDLE(XEG_SpatialUpscale): an opaque pointer
typedef VkResult (*PFN_xeg_create)(VkDevice, const xeg_up_info *, xeg_up_t *);
typedef void (*PFN_xeg_cmd)(VkCommandBuffer, xeg_up_t, xeg_up_desc *);
typedef void (*PFN_xeg_destroy)(xeg_up_t);
typedef VkResult (*PFN_xeg_enum)(VkPhysicalDevice, uint32_t *, VkExtensionProperties *);
static void barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to);
static int xeg_on(void) { static int on = -1; if (on < 0) { const char *e = getenv("DM_VK_XEG_UPSCALE"); on = e && atoi(e); } return on; }
static struct {
    int tried, ok, dead;
    PFN_xeg_create create; PFN_xeg_cmd cmd; PFN_xeg_destroy destroy;
    xeg_up_t up; xeg_up_info ci;   // the live object and the parameters it was created with (recreated when they change)
    float sharp; uint64_t n;
} g_xeg;
static int g_swap_sampled;   // the live swapchain carries SAMPLED usage (XEG wants it on both images; the surface may refuse it)
static VkImageView g_xeg_sv[8];   // per present slot: the window-image view of that slot's last XEG submit (the slot's fence is waited before reuse)
_Static_assert(sizeof(xeg_up_info) == 56, "xeg_up_info: all members 4-byte aligned, no padding (memcmp compares it)");
static int xeg_init(void) {
    if (g_xeg.tried) return g_xeg.ok;
    g_xeg.tried = 1;
    const char *s = getenv("DM_VK_XEG_SHARP"); g_xeg.sharp = s ? (float)atof(s) : 0.25f;
    if (!(g_xeg.sharp >= 0.0f)) g_xeg.sharp = 0.0f; if (g_xeg.sharp > 1.0f) g_xeg.sharp = 1.0f;
    void *lib = dlopen("libxengine.so", RTLD_NOW | RTLD_LOCAL);   // kept open: the symbols stay in use
    if (!lib) { VKLOG("XEG upscale: libxengine.so absent (%s)", dlerror()); return 0; }
    g_xeg.create = (PFN_xeg_create)dlsym(lib, "HMS_XEG_CreateSpatialUpscale");
    g_xeg.cmd = (PFN_xeg_cmd)dlsym(lib, "HMS_XEG_CmdRenderSpatialUpscale");
    g_xeg.destroy = (PFN_xeg_destroy)dlsym(lib, "HMS_XEG_DestroySpatialUpscale");
    PFN_xeg_enum en = (PFN_xeg_enum)dlsym(lib, "HMS_XEG_EnumerateDeviceExtensionProperties");
    if (!g_xeg.create || !g_xeg.cmd || !g_xeg.destroy || !en) { VKLOG("XEG upscale: symbols missing in libxengine.so"); return 0; }
    uint32_t n = 0; en(V.pd, &n, NULL);
    int found = 0;
    if (n && n < 64) { VkExtensionProperties *p = malloc(n * sizeof *p);
        if (p && en(V.pd, &n, p) == VK_SUCCESS) for (uint32_t i = 0; i < n; i++) if (!strcmp(p[i].extensionName, "XEG_spatial_upscale")) found = 1;
        free(p); }
    if (!found) { VKLOG("XEG upscale: XEG_spatial_upscale not exposed (%u extensions)", n); return 0; }
    g_xeg.ok = 1; VKLOG("XEG upscale: available (sharpness %.2f)", g_xeg.sharp);
    return 1;
}
// Record the upscale instead of the blit. Called after the presented image was cleared in TRANSFER_DST; on success the
// output is left in COLOR_ATTACHMENT (the caller barriers it to PRESENT_SRC) and the window image back in GENERAL.
// On any refusal nothing was recorded and both images keep their layouts, so the caller's blit runs unchanged.
static int xeg_record(VkCommandBuffer cb, vkimg_t *im, uint32_t idx, uint32_t slot, int cx, int cy, int cw, int ch, int dw, int dh, int dx, int dy) {
    if (!xeg_on() || g_xeg.dead || !g_swap_sampled || !xeg_init()) return 0;
    // XEG wants one format on both images, a plain single-sample 2D colour image, and SAMPLED|COLOR_ATTACHMENT usage
    if (im->fmt != g_sfmt || im->aspect != VK_IMAGE_ASPECT_COLOR_BIT || im->samples != 1 || im->levels != 1 || im->layers != 1 || im->d != 1) return 0;
    if (!(im->usage & VK_IMAGE_USAGE_SAMPLED_BIT) || !(im->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) return 0;
    if (vk_window_bottom_up()) return 0;   // the regions cannot flip the picture; the blit does
    if (cw <= 0 || ch <= 0 || dw <= 0 || dh <= 0 || cx < 0 || cy < 0 || dx < 0 || dy < 0) return 0;
    if ((uint32_t)(cx + cw) > im->w || (uint32_t)(cy + ch) > im->h || (uint32_t)(dx + dw) > g_sext.width || (uint32_t)(dy + dh) > g_sext.height) return 0;
    xeg_up_info ci = {{im->w, im->h}, {{cx, cy}, {(uint32_t)cw, (uint32_t)ch}}, {g_sext.width, g_sext.height}, {{dx, dy}, {(uint32_t)dw, (uint32_t)dh}}, g_sfmt, g_xeg.sharp};
    // other slots' in-flight submits still reference the object: drain the queue before replacing it (a rare path —
    // the parameters change only with the window size or the swapchain, not frame to frame)
    if (g_xeg.up && memcmp(&ci, &g_xeg.ci, sizeof ci)) { vkDeviceWaitIdle(V.dev); g_xeg.destroy(g_xeg.up); g_xeg.up = NULL; }
    if (!g_xeg.up) {
        VkResult r = g_xeg.create(V.dev, &ci, &g_xeg.up);
        if (r != VK_SUCCESS || !g_xeg.up) { g_xeg.up = NULL; g_xeg.dead = 1; VKLOG("XEG upscale: create failed (%d), fmt %d %ux%u → %ux%u — keeping the blit", r, g_sfmt, im->w, im->h, g_sext.width, g_sext.height); return 0; }
        g_xeg.ci = ci;
        VKLOG("XEG upscale: created %ux%u → %ux%u, region (%d,%d %dx%d) → (%d,%d %dx%d), fmt %d, sharpness %.2f",
              im->w, im->h, g_sext.width, g_sext.height, cx, cy, cw, ch, dx, dy, dw, dh, g_sfmt, g_xeg.sharp);
    }
    // the slot's previous submit was fence-waited by present_window before this record: its view is safe to destroy.
    // A view is a standalone object: destroying one whose image was already dropped (the texture cache frees images
    // only after the GPU passed them) is valid — vkDestroyImageView asks only that submitted commands using it are done.
    if (g_xeg_sv[slot]) { vkDestroyImageView(V.dev, g_xeg_sv[slot], NULL); g_xeg_sv[slot] = VK_NULL_HANDLE; }
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, im->img, VK_IMAGE_VIEW_TYPE_2D, im->fmt,
                                {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY},
                                {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    if (vkCreateImageView(V.dev, &vi, NULL, &g_xeg_sv[slot])) { g_xeg_sv[slot] = VK_NULL_HANDLE; return 0; }
    barrier(cb, g_simg[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    barrier(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    xeg_up_desc d = {g_xeg_sv[slot], g_sview[idx]};
    g_xeg.cmd(cb, g_xeg.up, &d);
    barrier(cb, im->img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);   // the game draws into it again next frame
    if (++g_xeg.n % 600 == 1) VKLOG("XEG upscale: %llu frames upscaled", (unsigned long long)g_xeg.n);
    return 1;
}

static void swap_destroy(void) {
    if (g_swap) { vkDeviceWaitIdle(V.dev); for (uint32_t i = 0; i < g_ni; i++) { if (g_sview[i]) vkDestroyImageView(V.dev, g_sview[i], NULL); g_sview[i] = VK_NULL_HANDLE; g_simg[i] = VK_NULL_HANDLE; }
        for (uint32_t i = 0; i < 8; i++) { if (g_xeg_sv[i]) vkDestroyImageView(V.dev, g_xeg_sv[i], NULL); g_xeg_sv[i] = VK_NULL_HANDLE; }   // the queue is idle: every slot's XEG view is done
        vkDestroySwapchainKHR(V.dev, g_swap, NULL); g_swap = VK_NULL_HANDLE; g_ni = 0; }
    g_swap_sampled = 0;
    if (g_surf) { vkDestroySurfaceKHR(V.inst, g_surf, NULL); g_surf = VK_NULL_HANDLE; }
    g_sext = (VkExtent2D){0, 0};
}

static int swap_make(void) {
    if (g_swap && !atomic_load(&g_lost)) return 1;
    swap_destroy(); atomic_store(&g_lost, 0);
    OHNativeWindow *win = dm_front_window();
    if (!win) return 0;
    VkSurfaceCreateInfoOHOS si = {VK_STRUCTURE_TYPE_SURFACE_CREATE_INFO_OHOS, NULL, 0, win};
    VkResult r = vkCreateSurfaceOHOS(V.inst, &si, NULL, &g_surf);
    if (r < 0) { VKRED_ONCE(70, "vkCreateSurfaceOHOS: %d", r); return 0; }
    VkSurfaceCapabilitiesKHR caps;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(V.pd, g_surf, &caps) < 0) { VKRED_ONCE(71, "surface capabilities failed"); swap_destroy(); return 0; }
    uint32_t nf = 0; vkGetPhysicalDeviceSurfaceFormatsKHR(V.pd, g_surf, &nf, NULL);
    VkSurfaceFormatKHR fs[32]; if (nf > 32) nf = 32;
    if (!nf || vkGetPhysicalDeviceSurfaceFormatsKHR(V.pd, g_surf, &nf, fs) < 0) { VKRED_ONCE(72, "surface formats failed"); swap_destroy(); return 0; }
    // The format and its colour space are one pair the surface reports: asking for SRGB_NONLINEAR with a format that came with another colour space is a
    // request the Maleoon driver answers with abort(), not an error (measured by the demo, dm/ohos/demo_ohos.c), so take the pair as given.
    VkFormat want = g_want ? g_want : VK_FORMAT_R8G8B8A8_UNORM;
    g_sfmt = fs[0].format; VkColorSpaceKHR cs = fs[0].colorSpace;
    for (uint32_t i = 0; i < nf; i++) if (fs[i].format == want) { g_sfmt = want; cs = fs[i].colorSpace; }
    // Identity only: the present below is a straight blit with no rotation of its own, so a pre-rotated swapchain would show the frame on its
    // side. The device offers identity (0x1ff); anything else is refused loudly instead of presented wrongly.
    VkSurfaceTransformFlagBitsKHR tr = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    if (!(caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)) {
        VKRED_ONCE(80, "surface has no IDENTITY transform (0x%x): the present has no rotation of its own", caps.supportedTransforms);
        swap_destroy(); return 0;
    }
    int ww = 0, wh = 0; dm_ohos_surface_size(&ww, &wh);   // the XComponent's own size: OHOS has no ANativeWindow
    g_sext = caps.currentExtent.width != UINT32_MAX ? caps.currentExtent : (VkExtent2D){(uint32_t)ww, (uint32_t)wh};
    if (!g_sext.width || !g_sext.height) { VKRED_ONCE(73, "window has no size yet"); swap_destroy(); return 0; }
    // clamp into what the surface allows (the demo hit a 1x1 currentExtent on the first frame after the window appeared)
    if (g_sext.width < caps.minImageExtent.width) g_sext.width = caps.minImageExtent.width;
    if (g_sext.height < caps.minImageExtent.height) g_sext.height = caps.minImageExtent.height;
    if (g_sext.width > caps.maxImageExtent.width) g_sext.width = caps.maxImageExtent.width;
    if (g_sext.height > caps.maxImageExtent.height) g_sext.height = caps.maxImageExtent.height;
    // The XComponent's native window may not have its buffer geometry when the surface is handed over; without this the device reports SURFACE_LOST
    // and stops handing out images after the first frame (the M0 probe's finding, reproduced by demo_ohos.c).
    OH_NativeWindow_NativeWindowHandleOpt(win, SET_BUFFER_GEOMETRY, (int32_t)g_sext.width, (int32_t)g_sext.height);
    uint32_t nmodes = 0; vkGetPhysicalDeviceSurfacePresentModesKHR(V.pd, g_surf, &nmodes, NULL);
    VkPresentModeKHR pm[16]; if (nmodes > 16) nmodes = 16;
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    if (nmodes && vkGetPhysicalDeviceSurfacePresentModesKHR(V.pd, g_surf, &nmodes, pm) >= 0) {
        mode = pm[0];
        for (uint32_t i = 0; i < nmodes; i++) if (pm[i] == VK_PRESENT_MODE_FIFO_KHR) mode = pm[i];   // vsync: the refresh rate paces the game
    }
    // Ask for more images than the minimum. minImageCount is 3 here, so +1 gave 4, and at 30 fps a 4-deep swapchain
    // has the present thread waiting on the compositor for the image it needs: measured on the device
    // (2026-11-16), NVN submit+present was p50 18.3 ms while the GPU took 14.1 ms, so most of that was the acquire
    // wait, not work. Six images keep a frame or two in hand for the compositor to drain.
    uint32_t n = caps.minImageCount + 3; if (caps.maxImageCount && n > caps.maxImageCount) n = caps.maxImageCount;
    VkCompositeAlphaFlagBitsKHR alpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
        ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;   // the device reports INHERIT only (alpha 0x8)
    // every frame clears and blits into the presented image, so a surface without TRANSFER_DST cannot be presented to at all
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        VKRED_ONCE(78, "surface cannot be a transfer destination (usage 0x%x): no way to blit the frame", caps.supportedUsageFlags);
        swap_destroy(); return 0;
    }
    VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    // XEG's image requirements list SAMPLED on both images; ask for it on the swapchain only when the upscale is gated
    // on and the surface allows it, so the default present path keeps exactly the usage it had
    if (xeg_on() && (caps.supportedUsageFlags & VK_IMAGE_USAGE_SAMPLED_BIT)) usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
    g_swap_sampled = (usage & VK_IMAGE_USAGE_SAMPLED_BIT) != 0;
    VkSwapchainCreateInfoKHR sc = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, NULL, 0, g_surf, n, g_sfmt, cs,
                                   g_sext, 1, usage,
                                   VK_SHARING_MODE_EXCLUSIVE, 0, NULL, tr, alpha, mode, VK_TRUE, VK_NULL_HANDLE};
    r = vkCreateSwapchainKHR(V.dev, &sc, NULL, &g_swap);
    if (r < 0) { VKRED_ONCE(74, "vkCreateSwapchainKHR: %d (%ux%u)", r, g_sext.width, g_sext.height); g_swap = VK_NULL_HANDLE; swap_destroy(); return 0; }
    vkGetSwapchainImagesKHR(V.dev, g_swap, &g_ni, NULL); if (g_ni > 8) g_ni = 8;
    vkGetSwapchainImagesKHR(V.dev, g_swap, &g_ni, g_simg);
    for (uint32_t i = 0; i < g_ni; i++) {
        VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, g_simg[i], VK_IMAGE_VIEW_TYPE_2D, g_sfmt,
                                    {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY},
                                    {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VKCHK(vkCreateImageView(V.dev, &vi, NULL, &g_sview[i]));
    }
    // The present slot objects live as long as the device, not the swapchain: made once, on the first swapchain. (The Android file makes them in the same
    // place for the same reason.) Without them vkQueueSubmit gets a NULL command buffer and the Maleoon driver faults on it — the frame's first submit.
    if (!g_ppool) {
        VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, V.qf};
        VKCHK(vkCreateCommandPool(V.dev, &pci, NULL, &g_ppool));
        VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, g_ppool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 8};
        VKCHK(vkAllocateCommandBuffers(V.dev, &ai, g_pcb));
        for (int i = 0; i < 8; i++) {
            VkSemaphoreCreateInfo s = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            VKCHK(vkCreateSemaphore(V.dev, &s, NULL, &g_acq[i]));
            VKCHK(vkCreateSemaphore(V.dev, &s, NULL, &g_done_sem[i]));
            VkFenceCreateInfo f = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, VK_FENCE_CREATE_SIGNALED_BIT};
            VKCHK(vkCreateFence(V.dev, &f, NULL, &g_pfence[i]));
        }
    }
    VKLOG("window: %ux%u, %u images, format %d, present mode %d", g_sext.width, g_sext.height, g_ni, g_sfmt, mode);
    return 1;
}

// DM_VK_SHOT=<dir>: the game's own window texture, written as a PPM for the first three presents. A black screen then has one meaning instead of two: the
// frame the game produced (this file) is black, or it is not and the present path is at fault.
static VkBuffer g_sb; static VkDeviceMemory g_sbm; static void *g_sbp; static int g_shot_n, g_shot_total; static int g_shot_w, g_shot_h;
static int shot_on(void) {
    // DM_VK_SHOTS=N (a DM_CTL "env" line): grab each of the next N presents, at any point in a
    // run, so a frame-by-frame A/B is possible. Without it the first frames and then one every
    // DM_VK_SHOT_EVERY presents are kept; the cap keeps the sandbox from filling with PPMs.
    const char *d = getenv("DM_VK_SHOT"); if (!d || !*d) return 0;
    static uint64_t until; const char *k = getenv("DM_VK_SHOTS");
    if (k && atoi(k) > 0) { until = (uint64_t)g_shot_total + (uint64_t)atoi(k); setenv("DM_VK_SHOTS", "0", 1); }
    if ((uint64_t)g_shot_total < until) return 1;
    if (g_shot_n >= 96) return 0;
    const char *e = getenv("DM_VK_SHOT_EVERY"); int every = e && atoi(e) > 0 ? atoi(e) : 600;
    return g_shot_total <= 3 || (g_shot_total && g_shot_total % every == 0);   // the first frames and then one every N presents (default 600)
}
static void shot_setup(int w, int h) {
    if (g_sb) return;
    VkDeviceSize n = (VkDeviceSize)w * (VkDeviceSize)h * 4;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, n, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE};
    VkMemoryRequirements rq; VkMemoryAllocateInfo ai;
    if (vkCreateBuffer(V.dev, &bi, NULL, &g_sb)) { g_sb = VK_NULL_HANDLE; return; }
    vkGetBufferMemoryRequirements(V.dev, g_sb, &rq);
    ai = (VkMemoryAllocateInfo){VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, rq.size,
        vk_mem_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0)};
    if (vkAllocateMemory(V.dev, &ai, NULL, &g_sbm) || vkBindBufferMemory(V.dev, g_sb, g_sbm, 0) ||
        vkMapMemory(V.dev, g_sbm, 0, VK_WHOLE_SIZE, 0, &g_sbp)) { g_sb = VK_NULL_HANDLE; return; }
    g_shot_w = w; g_shot_h = h;
}
static void shot_write(void) {
    const char *d = getenv("DM_VK_SHOT"); if (!d || g_shot_n >= 96) return;
    char p[600]; snprintf(p, sizeof p, "%s/frame%d.ppm", d, g_shot_n);
    FILE *f = fopen(p, "wb"); if (!f) { VKLOG("shot: cannot open %s", p); return; }
    fprintf(f, "P6\n%d %d\n255\n", g_shot_w, g_shot_h);
    const unsigned char *s = (const unsigned char *)g_sbp;
    for (long i = 0; i < (long)g_shot_w * g_shot_h; i++) fwrite(s + i * 4, 1, 3, f);   // RGBA/BGRA → RGB (the channel order is read off the dump)
    fclose(f); VKLOG("shot: %s (%dx%d)", p, g_shot_w, g_shot_h); g_shot_n++;
}

// DM_VK_SHOT_STAT=N (a DM_CTL "env" line, live): the next N presents (-1: every present until it is set to 0) copy the window texture into their
// own present slot's buffer; the statistics are taken when that slot's fence is waited on its next use (present_window), so the present never
// waits for them and nothing is written to disk. One line a present: mean brightness, the share of pixels that are not black and a 4x4 grid of
// means, which tells a dark frame from a bright one without an eye on the screen. Samples that read 0x5a5a5a never had their copy run.
static VkBuffer g_ssb[8]; static VkDeviceMemory g_ssbm[8]; static void *g_ssbp[8]; static int g_ssw[8], g_ssh[8];
static uint8_t g_ss_pend[8]; static uint64_t g_ss_frame[8], g_ss_off[8]; static int64_t g_ss_left;
static int64_t shot_stat_arm(void) {   // presents still to record; the environment is re-read every present
    const char *e = getenv("DM_VK_SHOT_STAT"); if (e && *e && atol(e) != 0) { g_ss_left = atol(e); setenv("DM_VK_SHOT_STAT", "0", 1); VKLOG("shotstat: armed for %lld presents", (long long)g_ss_left); }
    return g_ss_left;
}
static int shot_stat_setup(uint32_t k, int w, int h) {
    if (g_ssb[k]) return g_ssw[k] == w && g_ssh[k] == h;
    VkDeviceSize n = (VkDeviceSize)w * (VkDeviceSize)h * 4;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, n, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE};
    VkMemoryRequirements rq; VkMemoryAllocateInfo ai;
    if (vkCreateBuffer(V.dev, &bi, NULL, &g_ssb[k])) { g_ssb[k] = VK_NULL_HANDLE; return 0; }
    vkGetBufferMemoryRequirements(V.dev, g_ssb[k], &rq);
    ai = (VkMemoryAllocateInfo){VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, rq.size, vk_mem_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0)};
    if (vkAllocateMemory(V.dev, &ai, NULL, &g_ssbm[k]) || vkBindBufferMemory(V.dev, g_ssb[k], g_ssbm[k], 0) || vkMapMemory(V.dev, g_ssbm[k], 0, VK_WHOLE_SIZE, 0, &g_ssbp[k])) {
        vkDestroyBuffer(V.dev, g_ssb[k], NULL); if (g_ssbm[k]) vkFreeMemory(V.dev, g_ssbm[k], NULL); g_ssb[k] = VK_NULL_HANDLE; g_ssbm[k] = VK_NULL_HANDLE; return 0; }
    g_ssw[k] = w; g_ssh[k] = h; return 1;
}
static void shot_stat_read(uint32_t k) {   // the slot's fence was waited: its last copy is complete
    if (!g_ss_pend[k]) return; g_ss_pend[k] = 0;
    const unsigned char *s = (const unsigned char *)g_ssbp[k]; if (!s) return;
    long n = (long)g_ssw[k] * g_ssh[k], step = 7;   // every 7th pixel: 7 divides neither the line width nor the stride, so the samples spread over the rows
    double sum = 0; long cnt = 0, nb = 0, unf = 0; double grid[16] = {0}; long gcnt[16] = {0};
    for (long i = 0; i < n; i += step) {
        const unsigned char *p = s + i * 4; unsigned v0 = p[0], v1 = p[1], v2 = p[2];
        if (v0 == 0x5a && v1 == 0x5a && v2 == 0x5a) unf++;
        double l = (v0 + v1 + v2) / 3.0; sum += l; cnt++;
        if (v0 > 24 || v1 > 24 || v2 > 24) nb++;
        int gx = (int)((i % g_ssw[k]) * 4 / g_ssw[k]), gy = (int)((i / g_ssw[k]) * 4 / g_ssh[k]), g = gy * 4 + gx; grid[g] += l; gcnt[g]++;
    }
    char gs[160]; int o = 0;
    for (int g = 0; g < 16; g++) o += snprintf(gs + o, sizeof gs - (size_t)o, "%s%.0f", g ? "," : "", gcnt[g] ? grid[g] / gcnt[g] : -1.0);
    VKLOG("shotstat: present=%llu slot=%u wtoff=%#llx %dx%d mean=%.1f nonblack=%.4f grid=[%s]%s", (unsigned long long)g_ss_frame[k], k,
          (unsigned long long)g_ss_off[k], g_ssw[k], g_ssh[k], sum / (cnt ? cnt : 1), cnt ? (double)nb / cnt : 0.0, gs, unf ? " COPY-NEVER-RAN" : "");
}

// ---- run capture: a timeline on disk, and a rolling ring in GPU memory -----------------------------
// The report needs the frames *between* the moments a person remembers, not only the one on screen when
// they tap the button. DM_FRAMES=0 turns this off; otherwise every present feeds two histories:
//   timeline  one frame a second, 320x180 RGB PPM in <DM_ROOT>/frames_tl, the newest
//             DM_FRAMES_TL_SECS seconds (default 1800) kept. The readback is written when that present
//             slot's fence is waited on its next reuse, so the present thread never waits for it.
//   ring      the last DM_FRAMES_RING_SECS seconds (default 20) at DM_FRAMES_RING_HZ (default 10),
//             640x360 RGBA, the layers of one GPU image. Nothing is read back until a report asks:
//             a 10 fps history therefore costs no CPU and no disk on the hot path.
// dm_ohos_frames_dump(dir) moves the timeline into <dir>/timeline and writes the ring as <dir>/ring.rgba
// plus <dir>/index.json; <dir>/frames.json is written last, the same completeness marker as state.json.
enum { CAP_TL_W = 320, CAP_TL_H = 180, CAP_RING_W = 640, CAP_RING_H = 360, CAP_RING_MAX = 240, CAP_SLOTS = 8 };
static struct {
    int init, on, failed;
    char tl_dir[600];
    int tl_hz, tl_keep, tl_n, tl_head;
    uint64_t *tl_hist;                       // presented frame of each PPM still on disk, oldest first
    double tl_last;
    VkImage tl_img[CAP_SLOTS]; VkDeviceMemory tl_mem[CAP_SLOTS];
    VkBuffer tl_buf[CAP_SLOTS]; VkDeviceMemory tl_bmem[CAP_SLOTS]; void *tl_map[CAP_SLOTS];
    int tl_ready[CAP_SLOTS], tl_pend[CAP_SLOTS]; uint64_t tl_pend_frame[CAP_SLOTS];
    int ring_hz, ring_layers, ring_ready; uint32_t ring_head; uint64_t ring_seq; double ring_last;
    VkImage ring_img; VkDeviceMemory ring_mem;
    uint64_t ring_present[CAP_RING_MAX]; double ring_ms[CAP_RING_MAX];
    VkCommandBuffer dump_cb; VkFence dump_fence;
    pthread_mutex_t dump_mu;
} g_cap = {.dump_mu = PTHREAD_MUTEX_INITIALIZER};
static pthread_mutex_t g_cap_init_mu = PTHREAD_MUTEX_INITIALIZER;
static double cap_now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6; }
static int cap_env_int(const char *name, int def, int lo, int hi) {
    const char *e = getenv(name); int v = e && *e ? atoi(e) : def;
    return v < lo ? lo : v > hi ? hi : v;
}
static int cap_image(uint32_t w, uint32_t h, uint32_t layers, VkFormat fmt, VkImage *img, VkDeviceMemory *mem) {
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, fmt, {w, h, 1}, 1, layers,
                            VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
                            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                            VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
    if (vkCreateImage(V.dev, &ci, NULL, img)) { *img = VK_NULL_HANDLE; return 0; }
    VkMemoryRequirements rq; vkGetImageMemoryRequirements(V.dev, *img, &rq);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, rq.size,
        vk_mem_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0)};
    if (vkAllocateMemory(V.dev, &ai, NULL, mem) || vkBindImageMemory(V.dev, *img, *mem, 0)) {
        vkDestroyImage(V.dev, *img, NULL); *img = VK_NULL_HANDLE;
        if (*mem) { vkFreeMemory(V.dev, *mem, NULL); *mem = VK_NULL_HANDLE; }
        return 0;
    }
    return 1;
}
static int cap_buffer(VkDeviceSize n, VkBuffer *buf, VkDeviceMemory *mem, void **map) {
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, n, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE};
    if (vkCreateBuffer(V.dev, &bi, NULL, buf)) { *buf = VK_NULL_HANDLE; return 0; }
    VkMemoryRequirements rq; vkGetBufferMemoryRequirements(V.dev, *buf, &rq);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, rq.size,
        vk_mem_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0)};
    if (vkAllocateMemory(V.dev, &ai, NULL, mem) || vkBindBufferMemory(V.dev, *buf, *mem, 0) ||
        vkMapMemory(V.dev, *mem, 0, VK_WHOLE_SIZE, 0, map)) {
        vkDestroyBuffer(V.dev, *buf, NULL); *buf = VK_NULL_HANDLE;
        if (*mem) { vkFreeMemory(V.dev, *mem, NULL); *mem = VK_NULL_HANDLE; }
        return 0;
    }
    return 1;
}
static void cap_ring_barrier(VkCommandBuffer cb, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
        VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, from, to,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, g_cap.ring_img,
        {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, (uint32_t)g_cap.ring_layers}};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}
static void cap_init(void) {
    pthread_mutex_lock(&g_cap_init_mu);
    if (g_cap.init) { pthread_mutex_unlock(&g_cap_init_mu); return; }
    g_cap.init = 1;
    const char *e = getenv("DM_FRAMES");
    if (e && (!strcmp(e, "0") || !strcmp(e, "off"))) { pthread_mutex_unlock(&g_cap_init_mu); return; }
    const char *root = getenv("DM_ROOT");
    if (!root || !*root) { pthread_mutex_unlock(&g_cap_init_mu); return; }
    g_cap.on = 1;
    g_cap.tl_hz = cap_env_int("DM_FRAMES_TL_HZ", 1, 1, 10);
    g_cap.tl_keep = cap_env_int("DM_FRAMES_TL_SECS", 1800, 30, 7200);
    g_cap.ring_hz = cap_env_int("DM_FRAMES_RING_HZ", 5, 1, 30);
    int ring_secs = cap_env_int("DM_FRAMES_RING_SECS", 10, 2, 60);
    int layers = g_cap.ring_hz * ring_secs; if (layers > CAP_RING_MAX) layers = CAP_RING_MAX;
    if ((uint32_t)layers > V.props.limits.maxImageArrayLayers) layers = (int)V.props.limits.maxImageArrayLayers;
    snprintf(g_cap.tl_dir, sizeof g_cap.tl_dir, "%s/frames_tl", root);
    mkdir(g_cap.tl_dir, 0755);
    {   // a previous run's timeline names restart at present 0: drop them, one run's history per launch
        DIR *d = opendir(g_cap.tl_dir);
        if (d) { struct dirent *de; char old[800];
            while ((de = readdir(d))) if (!strncmp(de->d_name, "tl_", 3)) {
                snprintf(old, sizeof old, "%s/%s", g_cap.tl_dir, de->d_name); unlink(old);
            }
            closedir(d);
        }
    }
    g_cap.tl_hist = calloc((size_t)g_cap.tl_keep, sizeof *g_cap.tl_hist);
    int tl_ok = g_cap.tl_hist != NULL;
    for (int k = 0; k < CAP_SLOTS && tl_ok; k++) {
        tl_ok = cap_image(CAP_TL_W, CAP_TL_H, 1, VK_FORMAT_R8G8B8A8_UNORM, &g_cap.tl_img[k], &g_cap.tl_mem[k]) &&
                cap_buffer((VkDeviceSize)CAP_TL_W * CAP_TL_H * 4, &g_cap.tl_buf[k], &g_cap.tl_bmem[k], &g_cap.tl_map[k]);
        if (!tl_ok) VKLOG("[RED] frames: timeline slot %d could not be created; the timeline is off", k);
    }
    if (!tl_ok) g_cap.tl_hz = 0;
    if (layers >= 2) {
        VkDeviceSize mb = (VkDeviceSize)CAP_RING_W * CAP_RING_H * 4 * layers >> 20;
        if (cap_image(CAP_RING_W, CAP_RING_H, (uint32_t)layers, VK_FORMAT_R8G8B8A8_UNORM, &g_cap.ring_img, &g_cap.ring_mem)) {
            g_cap.ring_layers = layers;
            VKLOG("frames: timeline %d fps %dx%d in %s (last %d s); ring %d fps %dx%d, last %d s in GPU memory (%llu MB)",
                  g_cap.tl_hz, CAP_TL_W, CAP_TL_H, g_cap.tl_dir, g_cap.tl_keep, g_cap.ring_hz, CAP_RING_W, CAP_RING_H,
                  ring_secs, (unsigned long long)mb);
        } else {
            VKLOG("[RED] frames: ring image (%ux%u x %d layers, %llu MB) could not be allocated; the ring is off",
                  CAP_RING_W, CAP_RING_H, layers, (unsigned long long)mb);
        }
    }
    if (g_ppool) {
        VkCommandBufferAllocateInfo ai2 = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, g_ppool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vkAllocateCommandBuffers(V.dev, &ai2, &g_cap.dump_cb) || vkCreateFence(V.dev, &fi, NULL, &g_cap.dump_fence)) {
            g_cap.dump_cb = VK_NULL_HANDLE; g_cap.dump_fence = VK_NULL_HANDLE;
            VKLOG("[RED] frames: no dump command buffer; the ring cannot be exported");
        }
    }
    pthread_mutex_unlock(&g_cap_init_mu);
}
// A frame's history for this present. Recorded into the present's own command buffer: the timeline copy
// is read back after that slot's fence is waited (cap_tl_write), the ring copy never leaves the GPU.
static void cap_record(VkCommandBuffer cb, vkimg_t *im, uint32_t slot, int cx, int cy, int cw, int ch) {
    double now = cap_now_ms();
    int sx0 = cx > 0 ? cx : 0, sy0 = cy > 0 ? cy : 0;
    int sw = cw > 0 ? cw : (int)im->w, sh = ch > 0 ? ch : (int)im->h;
    if (sx0 + sw > (int)im->w) sw = (int)im->w - sx0;
    if (sy0 + sh > (int)im->h) sh = (int)im->h - sy0;
    if (sw <= 0 || sh <= 0) return;
    int sx1 = sx0 + sw, sy1 = sy0 + sh;
    if (g_cap.tl_hz && g_cap.tl_img[slot] && !g_cap.tl_pend[slot] && now - g_cap.tl_last >= 1000.0 / g_cap.tl_hz) {
        int k = (int)slot;
        barrier(cb, g_cap.tl_img[k], g_cap.tl_ready[k] ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        g_cap.tl_ready[k] = 1;
        VkImageBlit b = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{sx0, sy0, 0}, {sx1, sy1, 1}},
                         {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {CAP_TL_W, CAP_TL_H, 1}}};
        if (vk_window_bottom_up()) { b.srcOffsets[0].y = sy1; b.srcOffsets[1].y = sy0; }
        vkCmdBlitImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, g_cap.tl_img[k], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_NEAREST);
        barrier(cb, g_cap.tl_img[k], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy rc = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {CAP_TL_W, CAP_TL_H, 1}};
        vkCmdCopyImageToBuffer(cb, g_cap.tl_img[k], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_cap.tl_buf[k], 1, &rc);
        barrier(cb, g_cap.tl_img[k], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        g_cap.tl_pend[k] = 1; g_cap.tl_pend_frame[k] = g_shot_total; g_cap.tl_last = now;
    }
    if (g_cap.ring_img && g_cap.ring_layers && now - g_cap.ring_last >= 1000.0 / g_cap.ring_hz) {
        uint32_t layer = g_cap.ring_head;
        if (!g_cap.ring_ready) {   // one transition for the whole array; later writes are ordered by the queue and the dump's barrier back
            cap_ring_barrier(cb, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            g_cap.ring_ready = 1;
        }
        VkImageBlit b = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{sx0, sy0, 0}, {sx1, sy1, 1}},
                         {VK_IMAGE_ASPECT_COLOR_BIT, 0, layer, 1}, {{0, 0, 0}, {CAP_RING_W, CAP_RING_H, 1}}};
        if (vk_window_bottom_up()) { b.srcOffsets[0].y = sy1; b.srcOffsets[1].y = sy0; }
        vkCmdBlitImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, g_cap.ring_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_NEAREST);
        g_cap.ring_present[layer] = ++g_cap.ring_seq; g_cap.ring_ms[layer] = now; g_cap.ring_last = now;
        g_cap.ring_head = (layer + 1) % (uint32_t)g_cap.ring_layers;
    }
}
// The slot's fence was just waited: its timeline readback is complete. 320x180 RGB, one row buffer.
static void cap_tl_write(int slot) {
    if (!g_cap.tl_pend[slot] || !g_cap.tl_map[slot]) return;
    g_cap.tl_pend[slot] = 0;
    uint64_t frame = g_cap.tl_pend_frame[slot];
    char p[700]; snprintf(p, sizeof p, "%s/tl_%010llu.ppm", g_cap.tl_dir, (unsigned long long)frame);
    FILE *f = fopen(p, "wb");
    if (!f) { VKLOG("frames: cannot write %s (errno %d)", p, errno); return; }
    fprintf(f, "P6\n%d %d\n255\n", CAP_TL_W, CAP_TL_H);
    const unsigned char *s = (const unsigned char *)g_cap.tl_map[slot];
    unsigned char line[CAP_TL_W * 3];
    for (int y = 0; y < CAP_TL_H; y++) {
        const unsigned char *src = s + (size_t)y * CAP_TL_W * 4;
        for (int x = 0; x < CAP_TL_W; x++) { line[x * 3] = src[x * 4]; line[x * 3 + 1] = src[x * 4 + 1]; line[x * 3 + 2] = src[x * 4 + 2]; }
        fwrite(line, 1, sizeof line, f);
    }
    fclose(f);
    if (g_cap.tl_n < g_cap.tl_keep) { g_cap.tl_hist[(g_cap.tl_head + g_cap.tl_n) % g_cap.tl_keep] = frame; g_cap.tl_n++; return; }
    uint64_t old = g_cap.tl_hist[g_cap.tl_head];
    char q[700]; snprintf(q, sizeof q, "%s/tl_%010llu.ppm", g_cap.tl_dir, (unsigned long long)old);
    unlink(q);
    g_cap.tl_hist[g_cap.tl_head] = frame; g_cap.tl_head = (g_cap.tl_head + 1) % g_cap.tl_keep;
}
// Move the timeline into the report folder. Called with g_present_mu held: no writer can add a file here.
static int cap_timeline_export(const char *dir) {
    if (!g_cap.tl_hist || !g_cap.tl_n) return 0;
    char sub[700]; snprintf(sub, sizeof sub, "%s/timeline", dir); mkdir(sub, 0755);
    int moved = 0;
    for (int i = 0; i < g_cap.tl_n; i++) {
        uint64_t frame = g_cap.tl_hist[(g_cap.tl_head + i) % g_cap.tl_keep];
        char from[700], to[800];
        snprintf(from, sizeof from, "%s/tl_%010llu.ppm", g_cap.tl_dir, (unsigned long long)frame);
        snprintf(to, sizeof to, "%s/tl_%010llu.ppm", sub, (unsigned long long)frame);
        if (!rename(from, to)) { moved++; continue; }
        FILE *a = fopen(from, "rb");
        if (!a) continue;
        FILE *b = fopen(to, "wb");
        if (b) {
            char buf[65536]; size_t n;
            while ((n = fread(buf, 1, sizeof buf, a)) > 0) fwrite(buf, 1, n, b);
            fclose(b); moved++;
        }
        fclose(a); unlink(from);
    }
    g_cap.tl_n = 0; g_cap.tl_head = 0;
    return moved;
}
// The ring, read back after the queue is drained. 640x360 RGBA per layer, one contiguous file; the
// PC side converts and judges the frames, so a flash (a bright or torn frame between two normal ones)
// is measurable instead of guessed. Returns the number of layers written, -1 on failure.
static int cap_ring_export(const char *dir) {
    if (!g_cap.ring_img || !g_cap.ring_layers || !g_cap.ring_ready) return 0;
    VkDeviceSize frame_bytes = (VkDeviceSize)CAP_RING_W * CAP_RING_H * 4;
    VkDeviceSize total = frame_bytes * (VkDeviceSize)g_cap.ring_layers;
    VkBuffer buf = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE; void *map = NULL;
    if (!cap_buffer(total, &buf, &mem, &map)) { VKLOG("[RED] frames: cannot allocate %llu MB for the ring readback", (unsigned long long)(total >> 20)); return -1; }
    int ok = 0;
    pthread_mutex_lock(&g_present_mu);
    pthread_mutex_lock(&g_vk_queue_mu);
    vkDeviceWaitIdle(V.dev);
    if (g_cap.dump_cb && g_cap.dump_fence) {
        VkCommandBuffer cb = g_cap.dump_cb;
        vkResetCommandBuffer(cb, 0);
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        vkBeginCommandBuffer(cb, &bi);
        cap_ring_barrier(cb, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        for (uint32_t i = 0; i < (uint32_t)g_cap.ring_layers; i++) {
            VkBufferImageCopy rc = {frame_bytes * i, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, i, 1}, {0, 0, 0}, {CAP_RING_W, CAP_RING_H, 1}};
            vkCmdCopyImageToBuffer(cb, g_cap.ring_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &rc);
        }
        cap_ring_barrier(cb, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkEndCommandBuffer(cb);
        vkResetFences(V.dev, 1, &g_cap.dump_fence);
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
        ok = vkQueueSubmit(V.q, 1, &si, g_cap.dump_fence) == VK_SUCCESS;
        pthread_mutex_unlock(&g_vk_queue_mu);
        if (ok) ok = vkWaitForFences(V.dev, 1, &g_cap.dump_fence, VK_TRUE, 1000ULL * 1000 * 1000) == VK_SUCCESS;
    } else {
        pthread_mutex_unlock(&g_vk_queue_mu);
    }
    pthread_mutex_unlock(&g_present_mu);   // the game runs again; the staging buffer is ours
    int written = -1;
    if (ok) {
        char p[800]; snprintf(p, sizeof p, "%s/ring.rgba", dir);
        FILE *f = fopen(p, "wb");
        if (f) {
            size_t n = fwrite(map, 1, (size_t)total, f);
            fclose(f);
            if (n == (size_t)total) written = g_cap.ring_layers;
            else VKLOG("[RED] frames: ring.rgba short write (%zu of %llu)", n, (unsigned long long)total);
        }
    }
    // the mapping dies with the memory: vkFreeMemory unbinds nothing, but no command references this buffer now
    vkDestroyBuffer(V.dev, buf, NULL); vkFreeMemory(V.dev, mem, NULL);
    return written;
}
static void cap_write_index(const char *dir, int moved, int ring) {
    char p[800]; snprintf(p, sizeof p, "%s/index.json", dir);
    FILE *f = fopen(p, "wb");
    if (!f) return;
    fprintf(f, "{\n  \"format\": \"nxohos.frames.v1\",\n  \"present\": %llu,\n  \"guest_frame\": %llu,\n",
            (unsigned long long)g_shot_total, (unsigned long long)dm_guest_frame());
    fprintf(f, "  \"timeline\": {\"dir\": \"timeline\", \"count\": %d, \"width\": %d, \"height\": %d, \"hz\": %d},\n",
            moved, CAP_TL_W, CAP_TL_H, g_cap.tl_hz);
    fprintf(f, "  \"ring\": {\"file\": \"ring.rgba\", \"count\": %d, \"width\": %d, \"height\": %d, \"hz\": %d, \"frames\": [", ring, CAP_RING_W, CAP_RING_H, g_cap.ring_hz);
    // chronological order (ring_seq), one entry per slot that has been written
    int idx[CAP_RING_MAX], n = 0;
    for (int i = 0; i < g_cap.ring_layers; i++) if (g_cap.ring_present[i]) {
        int j = n++;
        while (j > 0 && g_cap.ring_present[idx[j - 1]] > g_cap.ring_present[i]) { idx[j] = idx[j - 1]; j--; }
        idx[j] = i;
    }
    for (int i = 0; i < n; i++) {
        int s = idx[i];
        fprintf(f, "%s{\"slot\": %d, \"present\": %llu, \"ms\": %.1f}", i ? ", " : "",
                s, (unsigned long long)g_cap.ring_present[s], g_cap.ring_ms[s]);
    }
    fprintf(f, "]}\n}\n");
    fclose(f);
}
// Export both histories into `dir`. Called from a worker thread (napi dumpFrames): the ring readback is
// hundreds of MB, which must not run on the UI thread. frames.json is written last.
int dm_ohos_frames_dump(const char *dir) {
    if (!dir || !*dir) return 0;
    cap_init();
    if (!g_cap.on) return 0;
    pthread_mutex_lock(&g_cap.dump_mu);
    mkdir(dir, 0755);
    char pending[800]; snprintf(pending, sizeof pending, "%s/.frames-pending", dir);
    FILE *pf = fopen(pending, "wb"); if (pf) fclose(pf);
    int moved;
    pthread_mutex_lock(&g_present_mu);
    moved = cap_timeline_export(dir);
    pthread_mutex_unlock(&g_present_mu);
    int ring = cap_ring_export(dir);
    cap_write_index(dir, moved, ring > 0 ? ring : 0);
    char done[800]; snprintf(done, sizeof done, "%s/frames.json", dir);
    FILE *df = fopen(done, "wb");
    if (df) {
        fprintf(df, "{\"format\": \"nxohos.frames.v1\", \"when\": %.0f, \"timeline\": %d, \"ring\": %d}\n",
                (double)time(NULL), moved, ring > 0 ? ring : 0);
        fclose(df);
    }
    unlink(pending);
    VKLOG("frames: dumped %d timeline frame(s), %d ring layer(s) into %s", moved, ring > 0 ? ring : 0, dir);
    pthread_mutex_unlock(&g_cap.dump_mu);
    return moved + (ring > 0 ? ring : 0);
}

static void barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, from, to,
                              VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

// DM_VK_PASS_TIMES=1 / DM_VK_PROF=1: the present blit's own GPU time — a timestamp pair per slot (the core's g_tsq pattern: 2 queries a slot, reset and
// written in the blit's command buffer). Read back only where the slot's fence has already been waited (present_window): no extra wait, no sync change.
static VkQueryPool g_ptq; static int g_ptq_tried; static uint8_t g_pt_pend[8];   // pend: this slot's last submit carried a pair (a failed submit carries none)
static double g_pt_ms; static uint32_t g_pt_n;
static int present_ts_on(void) { static int on = -1; if (on < 0) { const char *e = getenv("DM_VK_PASS_TIMES"), *p = getenv("DM_VK_PROF"); on = (e && atoi(e)) || (p && atoi(p)); } return on; }
static void present_ts_setup(void) {   // once, on the first present that records: the pool lives as long as the device (as g_ppool)
    if (g_ptq_tried) return; g_ptq_tried = 1;
    if (!present_ts_on() || !V.props.limits.timestampComputeAndGraphics) return;
    VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_TIMESTAMP, 2 * 8};
    if (vkCreateQueryPool(V.dev, &qi, NULL, &g_ptq)) g_ptq = VK_NULL_HANDLE;   // refused (Maleoon): the blit goes untimed, as the core's g_pq
}
static void present_ts_read(uint32_t k) {   // the slot's fence was waited: its last blit's pair is complete. Non-blocking read, never a new wait
    if (!g_ptq || !g_pt_pend[k]) return;
    uint64_t t[2];
    if (vkGetQueryPoolResults(V.dev, g_ptq, 2 * k, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) != VK_SUCCESS || t[1] <= t[0]) return;
    g_pt_pend[k] = 0; g_pt_ms += (double)(t[1] - t[0]) * V.props.limits.timestampPeriod / 1e6; g_pt_n++;
}

// one frame's commands into cb: clear the presented image, upscale the game's frame into it (XEG when gated on and
// able, the NEAREST blit otherwise), hand it to the compositor
static void record_frame(VkCommandBuffer cb, vkimg_t *im, uint32_t idx, uint32_t slot, int cx, int cy, int cw, int ch, int dw, int dh, int dx, int dy) {
    VkImage src = im->img;
    if (g_ptq) { vkCmdResetQueryPool(cb, g_ptq, 2 * slot, 2); vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g_ptq, 2 * slot); }
    vk_img_barrier_all(cb);   // after everything submitted before on this queue
    barrier(cb, g_simg[idx], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkClearColorValue black = {{0, 0, 0, 1}}; VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cb, g_simg[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rg);
    int xeg = xeg_record(cb, im, idx, slot, cx, cy, cw, ch, dw, dh, dx, dy);
    if (!xeg) {
        VkImageBlit b = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{cx, cy, 0}, {cx + cw, cy + ch, 1}}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{dx, dy, 0}, {dx + dw, dy + dh, 1}}};
        if (vk_window_bottom_up()) { b.srcOffsets[0].y = cy + ch; b.srcOffsets[1].y = cy; }
        // NEAREST, not LINEAR: this blit upscales the game's 1920x1080 window texture to the screen (2844x1260 here) every
        // frame, and a linear-filtered upscale of that size is real work on the phone's tile renderer. Measured
        // (2026-11-16): the present path's GPU time stayed at 18-20 ms even when the game rendered at half size, so the
        // cost was this blit, not the scene. NEAREST is a plain sample copy; at 30 fps the price is a slightly harder
        // edge on the upscale.
        vkCmdBlitImage(cb, src, VK_IMAGE_LAYOUT_GENERAL, g_simg[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_NEAREST);
    }
    int stat_rec = g_ss_left != 0;   // shotstat: this frame's copy goes into its slot's buffer
    if ((g_sb && shot_on()) || stat_rec) {   // the game's frame as the game left it, before anything of ours touches it
        barrier(cb, src, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        if (g_sb && shot_on()) {
            vkCmdFillBuffer(cb, g_sb, 0, (VkDeviceSize)g_shot_w * g_shot_h * 4, 0x5a5a5a5au);   // a copy that never ran leaves 0x5a behind, not a frame of zeros
            vk_img_barrier_all(cb);
            VkBufferImageCopy rc = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {(uint32_t)g_shot_w, (uint32_t)g_shot_h, 1}};
            vkCmdCopyImageToBuffer(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_sb, 1, &rc);
        }
        if (stat_rec && g_ssb[slot]) {
            vkCmdFillBuffer(cb, g_ssb[slot], 0, (VkDeviceSize)g_ssw[slot] * g_ssh[slot] * 4, 0x5a5a5a5au);
            vk_img_barrier_all(cb);
            VkBufferImageCopy rc = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {(uint32_t)g_ssw[slot], (uint32_t)g_ssh[slot], 1}};
            vkCmdCopyImageToBuffer(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_ssb[slot], 1, &rc);
            g_ss_pend[slot] = 1; g_ss_frame[slot] = g_shot_total; g_ss_off[slot] = im->off;
            if (g_ss_left > 0) g_ss_left--;
        }
        barrier(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
    }
    if (g_cap.on) cap_record(cb, im, slot, cx, cy, cw, ch);   // timeline + ring, recorded into this frame's own submit
    barrier(cb, g_simg[idx], xeg ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    if (g_ptq) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_ptq, 2 * slot + 1);
}

// one frame: the game's window texture into the swapchain image, letterboxed, then present
// Both waits are bounded: they run under g_present_mu, which the ArkTS thread takes to tear the swapchain down (dm_ohos_front_surface_lost), and the
// compositor stops handing out images as soon as the window goes away — an unbounded acquire would freeze the UI thread with the lock held.
#define PRESENT_WAIT_NS (100 * 1000 * 1000ULL)   // 100 ms: FIFO hands an image every vsync, so a miss means the window is gone
static double ms_since(const struct timespec *a) { struct timespec b; clock_gettime(CLOCK_MONOTONIC, &b); return (double)(b.tv_sec - a->tv_sec) * 1e3 + (double)(b.tv_nsec - a->tv_nsec) / 1e6; }
static void present_slow(const char *what, double a, double s, double p, double t) {
    static int n; if (n >= 30) return; n++;
    VKLOG("present: %s — acquire %.1f ms, submit %.1f, present %.1f, total %.1f", what, a, s, p, t);
}
static void present_window(vkimg_t *im, const int crop[4]) {
    static int dbg;   // the first frames step by step into the log: what a present-path fault would leave behind
    g_shot_total++;
    // Tell the platform this is a game (P3.3). The device's GPU sat at 308 MHz with GpuLoadLevel 1 while the frame
    // work took 33 ms, because a sideloaded HAP carries no store category and the governor had nothing to go on.
    dm_opengtx_frame(g_shot_total);
    struct timespec t0; clock_gettime(CLOCK_MONOTONIC, &t0);
    int cx = crop ? crop[0] : 0, cy = crop ? crop[1] : 0, cw = crop && crop[2] ? crop[2] : (int)im->w, ch = crop && crop[3] ? crop[3] : (int)im->h;
    uint32_t k = g_pi++ % 8;
    VkResult fw = vkWaitForFences(V.dev, 1, &g_pfence[k], VK_TRUE, PRESENT_WAIT_NS);
    if (fw == VK_TIMEOUT) return;   // the previous blit into this slot is still in flight
    if (fw == VK_SUCCESS) { present_ts_read(k);   // the slot's last blit is done: take its GPU span here, where the fence was waited anyway
        shot_stat_read(k);                         // and its shotstat copy
        if (g_cap.on) cap_tl_write((int)k);       // its timeline readback is done too: write the PPM now, off the present's critical path
        if (g_pt_n && g_shot_total % 600 == 0) { VKLOG("present blit GPU %.2f ms avg (%u blits)", g_pt_ms / g_pt_n, g_pt_n); g_pt_ms = 0; g_pt_n = 0; } }
    VkFormat want = (im->fmt == VK_FORMAT_R8G8B8A8_SRGB || im->fmt == VK_FORMAT_B8G8R8A8_SRGB || im->fmt == VK_FORMAT_A8B8G8R8_SRGB_PACK32) ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
    if (want != g_want) { g_want = want; swap_destroy(); if (!swap_make()) return; }
    double s = fmin((double)g_sext.width / cw, (double)g_sext.height / ch);
    int dw = (int)(cw * s), dh = (int)(ch * s), dx = ((int)g_sext.width - dw) / 2, dy = ((int)g_sext.height - dh) / 2;
    uint32_t idx;
    VkResult r = vkAcquireNextImageKHR(V.dev, g_swap, PRESENT_WAIT_NS, g_acq[k], VK_NULL_HANDLE, &idx);
    double acq_ms = ms_since(&t0);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        if (dbg < 6) VKLOG("present step %d: out of date, rebuilding the swapchain", dbg);
        swap_destroy(); atomic_store(&g_lost, 1); if (!swap_make()) return;
        r = vkAcquireNextImageKHR(V.dev, g_swap, PRESENT_WAIT_NS, g_acq[k], VK_NULL_HANDLE, &idx);
    }
    if (r == VK_TIMEOUT || r == VK_NOT_READY) { present_slow("no image from the compositor", acq_ms, 0, 0, ms_since(&t0)); return; }   // no image: drop this frame (the semaphore was not signalled and the fence is untouched)
    if (r < 0) { VKRED_ONCE(75, "vkAcquireNextImageKHR: %d", r); return; }
    if (dbg < 6) { VKLOG("present step %d: acquired r=%d idx=%u of %u, swap %p", dbg, r, idx, g_ni, (void *)g_swap); }
    if (idx >= g_ni) {
        VKRED_ONCE(79, "swapchain image index %u of %u: rebuilding", idx, g_ni);
        // the acquire signalled g_acq[k]; a semaphore may not be waited-acquired twice, so consume it in a command-less submit first
        VkPipelineStageFlags w0 = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        VkSubmitInfo eat = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 1, &g_acq[k], &w0, 0, NULL, 0, NULL};
        pthread_mutex_lock(&g_vk_queue_mu); vkQueueSubmit(V.q, 1, &eat, VK_NULL_HANDLE); pthread_mutex_unlock(&g_vk_queue_mu);
        swap_destroy(); atomic_store(&g_lost, 1); return;
    }
    vkResetFences(V.dev, 1, &g_pfence[k]);
    cap_init();   // once: the timeline slots and the ring image, after the swapchain made the device's pool
    if (shot_on()) shot_setup((int)im->w, (int)im->h);
    if (shot_stat_arm() != 0 && !shot_stat_setup(k, (int)im->w, (int)im->h)) g_ss_left = 0;   // shotstat: armed by a DM_CTL env line since the last present
    present_ts_setup();
    VkCommandBuffer cb = g_pcb[k];
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if (dbg < 4) VKLOG("step %d: begin", dbg);
    vkBeginCommandBuffer(cb, &bi);
    record_frame(cb, im, idx, k, cx, cy, cw, ch, dw, dh, dx, dy);
    vkEndCommandBuffer(cb);
    if (dbg < 4) VKLOG("step %d: recorded", dbg);
    VkPipelineStageFlags ws = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 1, &g_acq[k], &ws, 1, &cb, 1, &g_done_sem[k]};
    pthread_mutex_lock(&g_vk_queue_mu);
    if (dbg < 4) VKLOG("step %d: submitting", dbg);
    struct timespec tq; clock_gettime(CLOCK_MONOTONIC, &tq);
    if (vkQueueSubmit(V.q, 1, &si, g_pfence[k])) {
        // A failed submit consumed neither the acquire semaphore nor the fence. One command-less submit that waits the semaphore and signals the
        // fence puts both back into a usable state; without it the next frame waits forever on this fence and re-acquires a signalled semaphore.
        VkSubmitInfo fix = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 1, &g_acq[k], &ws, 0, NULL, 0, NULL};
        vkQueueSubmit(V.q, 1, &fix, g_pfence[k]);
        pthread_mutex_unlock(&g_vk_queue_mu); VKRED_ONCE(76, "present submit failed"); swap_destroy(); atomic_store(&g_lost, 1); return;
    }
    if (g_ptq) g_pt_pend[k] = 1;   // the blit (with its timestamp pair) is on the queue; the failed-submit path above carries none
    VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, NULL, 1, &g_done_sem[k], 1, &g_swap, &idx, NULL};
    double sub_ms = ms_since(&tq);
    if (dbg < 6) VKLOG("present step %d: submitted", dbg);
    r = vkQueuePresentKHR(V.q, &pi);
    { extern void dm_crash_ensure_installed(void) __attribute__((weak)); if (dm_crash_ensure_installed) dm_crash_ensure_installed(); }
    { double prs_ms = ms_since(&tq) - sub_ms, tot = ms_since(&t0);
      if (tot > 50.0) present_slow(r == 0 ? "slow" : "present failed", acq_ms, sub_ms, prs_ms, tot); }
    if (dbg < 6) { VKLOG("present step %d: presented r=%d", dbg, r); dbg++; }
    if (g_sb && shot_on() && vkWaitForFences(V.dev, 1, &g_pfence[k], VK_TRUE, PRESENT_WAIT_NS) == VK_SUCCESS) shot_write();
    pthread_mutex_unlock(&g_vk_queue_mu);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) { atomic_store(&g_lost, 1); }
}

// ---- frame-rate measurement -----------------------------------------------------------------------------------
// The game ran with no way to tell 60 fps from 20: the only output was a slow-frame warning. This counts at
// present_enqueue, which the GAME thread calls once per frame - that is the number the user means by "fps". The
// present thread can drop or repeat a frame; counting there would measure the compositor, not the game.
//   fps:  game frames submitted in the last completed second
//   avg/max: the mean and worst gap between submissions in that second (ms)
//   slow: how many gaps exceeded 33.3 ms - a frame that missed the 30 fps deadline
static struct {
    pthread_mutex_t mu;
    struct timespec win, last;
    int frames, slow;
    double sum_ms, max_ms;
} g_fps = {PTHREAD_MUTEX_INITIALIZER};

// The on-screen readout reads these, not the struct above: the UI thread polls getFps() twice a second, and the
// counter's lock belongs to the game thread (present_enqueue). Atomics make the handoff cheap and correct; the
// last-1s and last-10s rates are computed here too, so the UI never has to accumulate anything.
//   now:  frames in the window that is closing (the live number, moves every frame)
//   avg:  mean frame time over the last 10 s, as the stable figure next to the live one
static _Atomic int g_fps_now;          // the second that just closed: frames
static _Atomic double g_fps_avg_ms;     // the second that just closed: mean gap (ms)
static _Atomic int g_fps_avg10;         // 10-second mean: frames per second (sum of the last 10 seconds / 10)
static double g_fps_hist[10]; static int g_fps_hist_n;   // per-second fps history, one entry a second

static void fps_frame(void) {
    const double DEADLINE_MS = 1000.0 / 30.0;   // a gap over this is a missed 30 fps deadline
    int report = 0, f = 0, s = 0;
    double avg = 0, mx = 0;
    struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
    pthread_mutex_lock(&g_fps.mu);
    if (g_fps.win.tv_sec == 0) { g_fps.win = now; g_fps.last = now; }
    // The gap since the previous submission is this frame's time; the first frame of a run has none.
    double gap = (double)(now.tv_sec - g_fps.last.tv_sec) * 1e3 + (double)(now.tv_nsec - g_fps.last.tv_nsec) / 1e6;
    g_fps.last = now;
    g_fps.frames++;
    if (gap > 0 && gap < 10000) {   // a paused game can leave a huge gap; it is not a slow frame
        g_fps.sum_ms += gap;
        if (gap > g_fps.max_ms) g_fps.max_ms = gap;
        if (gap > DEADLINE_MS) g_fps.slow++;
    }
    double elapsed = (double)(now.tv_sec - g_fps.win.tv_sec) + (double)(now.tv_nsec - g_fps.win.tv_nsec) / 1e9;
    if (elapsed >= 1.0) {
        report = 1;
        f = g_fps.frames; s = g_fps.slow;
        avg = f > 1 ? g_fps.sum_ms / (f - 1) : 0.0; mx = g_fps.max_ms;
        g_fps.frames = g_fps.slow = 0;
        g_fps.sum_ms = g_fps.max_ms = 0.0;
        g_fps.win = now;
        // The 10 s mean: a ring of per-second rates, so one bad second (a shader compile, a pool copy-back)
        // fades out over ten seconds instead of tilting the average the whole run.
        g_fps_hist[g_fps_hist_n % 10] = (double)f; g_fps_hist_n++;
        double sum = 0; int n = g_fps_hist_n < 10 ? g_fps_hist_n : 10;
        for (int i = 0; i < n; i++) sum += g_fps_hist[i];
        atomic_store(&g_fps_avg10, (int)(sum / n));
    }
    pthread_mutex_unlock(&g_fps.mu);
    if (report) {
        atomic_store(&g_fps_now, f);
        atomic_store(&g_fps_avg_ms, avg);
        // Outside the lock: a log line can block on the logger, and holding the counter lock through it would make
        // the measurement perturb what it measures.
        VKLOG("fps: %d frames/s, avg %.1f ms, max %.1f ms, %d slow (>%.1f ms)", f, avg, mx, s, DEADLINE_MS);
    }
}

// The present thread: mtl_present only queues a frame and returns, so the game thread never waits for a vsync inside the swapchain.
#define PQ_N 4
static struct { vkimg_t *im; int crop[4], has_crop; uint64_t n; } g_pq[PQ_N];
static uint64_t g_pq_head, g_pq_tail, g_pq_done;
static pthread_mutex_t g_pq_mu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_pq_cv = PTHREAD_COND_INITIALIZER;
static _Atomic int g_redraw;
static _Atomic int g_present_suspended;   // dm_gfx_suspend: the graphics gate is closed, stop putting frames on screen
void dm_overlay_redraw(void) { atomic_store(&g_redraw, 1); pthread_mutex_lock(&g_pq_mu); pthread_cond_broadcast(&g_pq_cv); pthread_mutex_unlock(&g_pq_mu); }
static void *present_thread(void *arg) {
    (void)arg; pthread_setname_np(pthread_self(), "vk present");
    // Raise this thread's scheduling class once, at the top: presenting is a deadline job (one blit and one present
    // per display period) and at the default class the OS was demoting it every frame. See g_present_qos above.
    {
        // USER_INTERACTIVE, not DEADLINE_REQUEST: P3.1 measured DEADLINE_REQUEST as demoted in 300 of 300 frames on
// this device, and P3.3 caught the present thread still asking for it ("present QoS 0x5", the fifth level).
// darwin_compat.c already uses USER_INTERACTIVE for the same job, so the two disagreed.
int rc = OH_QoS_SetThreadQoS(QOS_USER_INTERACTIVE);
        atomic_store(&g_present_qos, rc == 0 ? (uint32_t)QOS_USER_INTERACTIVE + 1u : 0u);
        if (rc != 0) VKLOG("present thread: QoS not raised (%d); it runs at the default class", rc);
    }
    typeof(g_pq[0]) last = {0};
    for (;;) {
        pthread_mutex_lock(&g_pq_mu);
        while (g_pq_tail == g_pq_head && !atomic_load(&g_redraw)) pthread_cond_wait(&g_pq_cv, &g_pq_mu);
        atomic_store(&g_redraw, 0);
        if (g_pq_tail == g_pq_head) {   // a redraw of the last frame (the pause menu), no new one
            pthread_mutex_unlock(&g_pq_mu);
            if (last.im) { pthread_mutex_lock(&g_present_mu); if (swap_make()) present_window(last.im, last.has_crop ? last.crop : NULL); pthread_mutex_unlock(&g_present_mu); }
            continue;
        }
        typeof(g_pq[0]) e = g_pq[g_pq_tail % PQ_N];
        pthread_mutex_unlock(&g_pq_mu);
        // While the graphics gate is closed (dm_gfx_suspend) consume the frame so acquire waits release, but put nothing on screen.
        if (e.im && !atomic_load(&g_present_suspended)) { last = e; pthread_mutex_lock(&g_present_mu); if (swap_make()) present_window(e.im, e.has_crop ? e.crop : NULL); pthread_mutex_unlock(&g_present_mu); }
        pthread_mutex_lock(&g_pq_mu); g_pq_tail++; g_pq_done = e.n; pthread_cond_broadcast(&g_pq_cv); pthread_mutex_unlock(&g_pq_mu);
    }
    return NULL;
}
static void present_thread_start(void) {
    // The platform's frame governor has no idea a sideloaded HAP is a game: P3.3 measured the GPU sitting at 308 MHz
    // (GpuLoadLevel 1) while frame work took 33 ms. OpenGTX is how the app says otherwise. It needs the app's own
    // bundle name, which is the template's - the pack records the game's package separately.
    {
        const char *fps = getenv("DM_FPS_TARGET");
        int target = fps ? atoi(fps) : 60;
        if (target <= 0) target = 60;
        dm_opengtx_init("dev.eden_emu.ohos", "1.0.0", target, 1);
    }
    pthread_t t; pthread_create(&t, NULL, present_thread, NULL); pthread_detach(t);
}
static uint64_t present_enqueue(vkimg_t *im, const int crop[4], uint64_t n) {
    static int sync = -1; static pthread_once_t once = PTHREAD_ONCE_INIT;
    if (sync < 0) sync = getenv("DM_VK_SYNC_PRESENT") != NULL;
    // One game frame, counted where the game hands it over: the gap between these calls is the frame time the
    // player feels. Nothing below can drop a frame from this count.
    fps_frame();
    if (sync || !dm_front_window()) {   // headless (nothing to show) or presenting on this thread
        if (sync && im) { pthread_mutex_lock(&g_present_mu); if (swap_make()) present_window(im, crop); pthread_mutex_unlock(&g_present_mu); }
        pthread_mutex_lock(&g_pq_mu); if (g_pq_tail == g_pq_head) g_pq_done = n; pthread_mutex_unlock(&g_pq_mu);
        return n;
    }
    pthread_once(&once, present_thread_start);
    pthread_mutex_lock(&g_pq_mu);
    while (g_pq_head - g_pq_tail >= PQ_N) pthread_cond_wait(&g_pq_cv, &g_pq_mu);
    typeof(g_pq[0]) *e = &g_pq[g_pq_head % PQ_N]; e->im = im; e->n = n; e->has_crop = crop != NULL; if (crop) memcpy(e->crop, crop, sizeof e->crop);
    g_pq_head++; pthread_cond_broadcast(&g_pq_cv);
    pthread_mutex_unlock(&g_pq_mu);
    return n;
}

void vk_window_lost(void) { pthread_mutex_lock(&g_present_mu); swap_destroy(); atomic_store(&g_lost, 1); pthread_mutex_unlock(&g_present_mu); }

// The on-screen readout's data (napi_bridge.c js_get_fps): the last completed second's frame count and mean frame
// time, and the 10-second mean rate. Atomics written once a second by fps_frame; reading them is safe from any thread.
void dm_fps_read(int *now, double *avg_ms, int *avg10) {
    if (now) *now = atomic_load(&g_fps_now);
    if (avg_ms) *avg_ms = atomic_load(&g_fps_avg_ms);
    if (avg10) *avg10 = atomic_load(&g_fps_avg10);
}
// the XComponent's surface changed size (or was recreated): rebuild the swapchain on the next present
void dm_ohos_window_resized(void) { atomic_store(&g_lost, 1); pthread_mutex_lock(&g_present_mu); swap_destroy(); pthread_mutex_unlock(&g_present_mu); }

uint64_t mtl_present(const tex_t *t, double period, const int crop[4], unsigned flags, uint64_t *copy) {
    (void)flags;   // PRESENT_VI_HDR and PRESENT_ORIGIN_LL: no HDR output on this port (vi reports SDR) and the window
                   // origin is the Vulkan swapchain's own (nvn_obj.h mtl_present; upstream packed both into flags)
    if (copy) *copy = 0;   // no present snapshot on this port: mtl_present_wait_texture falls back to mtl_present_wait
    vk_init();
    { uint64_t vk_replay_ns(void); double vk_gpu_ms_recent(void);
      static uint64_t last_exec; uint64_t ex = vk_replay_ns(), rp = ex - last_exec; last_exec = ex;
      double g = vk_gpu_ms_recent(); dm_perf_frame_cost((int64_t)rp, g > 0 ? (int64_t)(g * 1e6) : 0); }
    dm_perf_frame(period);
    dm_perf_pin_replay();   // once: DM_PIN_REPLAY
    dm_gameperf_sample();   // throttled to 3 s inside; verifies the LTPO hint actually raised the GPU clock
    uint64_t n = ++g_presents;
    vkimg_t *im = vk_tex(t);
    const char *pt = getenv("DM_VK_PRESENT_TID");   // debug: bypass the game's final fragment and present a registered source directly
    if (pt && *pt) { const view_t *v = NULL; const tex_t *st = NULL; if (vk_tex_by_id(atoi(pt), &v, &st) && st) { vkimg_t *sim = vk_tex(st);
        VkFormatProperties fp; vkGetPhysicalDeviceFormatProperties(V.pd, sim ? sim->fmt : VK_FORMAT_UNDEFINED, &fp);
        if (sim && sim->aspect == VK_IMAGE_ASPECT_COLOR_BIT && sim->samples == 1 && !vk_fmt(sim->nvn_format)->is_int &&
            (fp.optimalTilingFeatures & (VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)) == (VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)) { im = sim; crop = NULL; } } }
    if (n % 600 == 0 && im) {   // on the replay/present caller, not the asynchronous window thread: g_vkst is plain replay-thread state
        extern struct { uint64_t draws, skip_prog, skip_rt, skip_pipe, passes, folded, dispatches, pipes_built, rt_kept, ns_exec, ns_desc, ns_pipe, max_pass_draws; } g_vkst;
        void vk_pass_report(void); vk_pass_report();   // the per-pass GPU times, same cadence as the replay counters (nothing called it on this port)
        VkFormatProperties wfp; vkGetPhysicalDeviceFormatProperties(V.pd, im->fmt, &wfp);
        VKLOG("replay up to present %llu: draws %llu, skipped (no program %llu, no target %llu, no pipeline %llu), passes %llu, dispatches %llu; window texture %ux%u fmt %d layout %d pool %#llx+%#llx image %p features %#x",
              (unsigned long long)n, (unsigned long long)g_vkst.draws, (unsigned long long)g_vkst.skip_prog, (unsigned long long)g_vkst.skip_rt, (unsigned long long)g_vkst.skip_pipe,
              (unsigned long long)g_vkst.passes, (unsigned long long)g_vkst.dispatches, im->w, im->h, im->fmt, im->layout, (unsigned long long)im->pool, (unsigned long long)im->off, (const void *)im, wfp.optimalTilingFeatures);
        VKLOG("descriptor limits: maxBoundDescriptorSets %u, maxDescriptorSetUniformBuffersDynamic %u, maxUniformBufferRange %u", V.props.limits.maxBoundDescriptorSets, V.props.limits.maxDescriptorSetUniformBuffersDynamic, V.props.limits.maxUniformBufferRange);
    }
    { void vk_pass_dump_poll(uint64_t done); uint64_t vk_fence_done(void); vk_pass_dump_poll(vk_fence_done()); }   // same present-side dump lifecycle as gfx_vk_present.c
    if (!im) { VKRED_ONCE(77, "present: no image for the window texture"); return present_enqueue(NULL, NULL, n); }
    if (im->layout != VK_IMAGE_LAYOUT_GENERAL) return present_enqueue(NULL, NULL, n);   // not drawn into yet, as on Android
    // Advance the shared replay frame lifecycle on the caller, never on the
    // asynchronous window thread. Depth-variant age and texture retirement
    // both depend on the frame counter advanced by vk_tex_sweep().
    { void vk_pass_frame(void); void vk_tex_sweep(void); vk_pass_frame(); vk_tex_sweep(); }
    return present_enqueue(im, crop, n);
}
void mtl_present_wait(uint64_t tk) {   // NVN acquire: the window texture's last present has been blitted, the game may draw into it again
    if (!tk) return;
    pthread_mutex_lock(&g_pq_mu);
    while (g_pq_done < tk) pthread_cond_wait(&g_pq_cv, &g_pq_mu);
    pthread_mutex_unlock(&g_pq_mu);
}
int mtl_present_wait_timeout(uint64_t tk, uint64_t timeout_ns) {
    if (!tk) return 1;
    pthread_mutex_lock(&g_pq_mu);
    if (g_pq_done >= tk) { pthread_mutex_unlock(&g_pq_mu); return 1; }
    if (!timeout_ns) { pthread_mutex_unlock(&g_pq_mu); return 0; }
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t add_s = timeout_ns / 1000000000ull, add_ns = timeout_ns % 1000000000ull;
    ts.tv_nsec += (long)add_ns;
    if (ts.tv_nsec >= 1000000000l) { ts.tv_sec++; ts.tv_nsec -= 1000000000l; }
    ts.tv_sec += (time_t)(add_s > 86400ull ? 86400ull : add_s);
    while (g_pq_done < tk) {
        if (pthread_cond_timedwait(&g_pq_cv, &g_pq_mu, &ts) == ETIMEDOUT) break;
    }
    int ready = g_pq_done >= tk;
    pthread_mutex_unlock(&g_pq_mu);
    return ready;
}
// dm_gfx_suspend (hle_nvn.c): stop admitting display work while the graphics gate is closed, then release the frames
// already queued without waiting for the GPU. The present thread keeps consuming the queue (so mtl_present_wait
// releases) but blits nothing while suspended; resume clears the flag and the next frame goes on screen again.
void mtl_set_present_suspended(int on) { atomic_store(&g_present_suspended, on != 0); }
void mtl_drop_queued_presents(void) {
    pthread_mutex_lock(&g_pq_mu);
    if (g_pq_head != g_pq_tail) g_pq_done = g_pq[(g_pq_head - 1) % PQ_N].n;   // newest enqueued frame: every acquire wait up to it releases
    g_pq_tail = g_pq_head;
    pthread_cond_broadcast(&g_pq_cv);
    pthread_mutex_unlock(&g_pq_mu);
}
double mtl_presented_time(uint64_t n) { (void)n; return 0; }   // no display timing here; the governor's late check stays off
int mtl_link_active(void) { return 0; }
int mtl_link_wait_tick(int vsyncs, uint64_t timeout_ns) { (void)vsyncs; (void)timeout_ns; return 0; }
int mtl_has_window(void) { return dm_front_window() != NULL; }
int mtl_display_hz(void) { return 60; }
int mtl_fps_target(void) { return DM_GAME_FPS_TARGET > 0 ? DM_GAME_FPS_TARGET : 60; }
void mtl_xv_window_tex(uint64_t serial) { (void)serial; }
void mtl_prog_release(prog_t *p) { (void)p; }
uint32_t mtl_present_qos(void) { return atomic_load(&g_present_qos); }

// ---- no overlay on this port yet: the shared code's overlay hooks answer "nothing to draw" ----
int dm_overlay_visible(void) { return 0; }
int dm_overlay_fps(void) { return 0; }
int dm_menu_state(void) { return -1; }
void dm_save_note(const char *s) { (void)s; }

void vk_present_progress(uint64_t *queued, uint64_t *done) { pthread_mutex_lock(&g_pq_mu); if (queued) *queued = g_pq_head; if (done) *done = g_pq_done; pthread_mutex_unlock(&g_pq_mu); }
