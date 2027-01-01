// Android port, Vulkan backend: device, memory pools, submissions, completion (see gfx_vk.h).
//   Memory pools: NVN gives the GPU the game's own memory (GPU address = CPU address). Each pool's pages are replaced by an AHardwareBuffer mapped at the same
//   address (its dma-buf mmapped MAP_FIXED, contents copied over), and the same AHardwareBuffer is imported as a VkBuffer: the game's pointer is GPU memory,
//   CPU-cached and coherent on Adreno (measured: probes/vkzc.c). A pool the allocator refuses keeps its anonymous pages and gets a GPU copy refreshed before
//   every submission (vk_pools_sync), correct but slow, reported once.
//   Submissions: a ring of slots, each with a command pool (upload + main command buffers), descriptor pools, scratch memory and objects freed once the GPU has
//   passed it. A submission signals a timeline semaphore with its fence; a completion thread waits for it and then applies what the CPU may see of its work
//   (event writes, counter reports), as nvn_mtl.m does in its completion handler.
#define _GNU_SOURCE
#include "gfx_vk.h"
#include "dmsh_abi.h"
#include "nvn_gmem_map.h"
#include "nvn_hmap.h"
#include "nvn_dirty.h"
#include <android/hardware_buffer.h>
#include <dlfcn.h>
#include <errno.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define VK_DEF(f) PFN_##f f;
VK_FNS(VK_DEF) VK_DEV_FNS(VK_DEF)
static PFN_vkGetInstanceProcAddr p_vkGetInstanceProcAddr;
vkdev_t V;
pthread_mutex_t g_vk_queue_mu = PTHREAD_MUTEX_INITIALIZER;   // VkQueue access is externally synchronized: submissions and presents

uint32_t vk_mem_type(uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags avoid) {
    for (uint32_t i = 0; i < V.mem.memoryTypeCount; i++)
        if ((bits >> i & 1) && (V.mem.memoryTypes[i].propertyFlags & want) == want && !(V.mem.memoryTypes[i].propertyFlags & avoid)) return i;
    for (uint32_t i = 0; i < V.mem.memoryTypeCount; i++) if ((bits >> i & 1) && (V.mem.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

static int has_ext(const VkExtensionProperties *e, uint32_t n, const char *name) { for (uint32_t i = 0; i < n; i++) if (!strcmp(e[i].extensionName, name)) return 1; return 0; }
static int is_on(const char *const *on, uint32_t n, const char *name) { for (uint32_t i = 0; i < n; i++) if (!strcmp(on[i], name)) return 1; return 0; }
// a feature struct as vk_init queries it (sType, pNext, then VkBool32s; the largest, descriptor indexing, has 20); featx: its VkBool32s, all off if it is not chained
typedef struct { VkBaseOutStructure h; VkBool32 b[24]; } featx_t;
static VkBool32 *featx(featx_t *x, uint32_t n, VkStructureType s) { static VkBool32 off[24]; for (uint32_t i = 0; i < n; i++) if (x[i].h.sType == s) return x[i].b; return off; }   // (off: only 0 is written to it)

static void completion_start(void);
static void slots_init(void);
static VKAPI_ATTR VkBool32 VKAPI_CALL vk_validation_msg(VkDebugUtilsMessageSeverityFlagBitsEXT sev, VkDebugUtilsMessageTypeFlagsEXT type, const VkDebugUtilsMessengerCallbackDataEXT *d, void *u) {
    (void)type; (void)u;   // each distinct message ID logged its first 3 times
    enum { NID = 512 }; static int32_t ids[NID]; static uint8_t cnt[NID]; static int nid; static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mu); int k = 0; for (; k < nid; k++) if (ids[k] == d->messageIdNumber) break;
    if (k == nid && nid < NID) ids[nid++] = d->messageIdNumber;
    int show = k < NID && cnt[k] < 3; if (k < NID && cnt[k] < 255) cnt[k]++; pthread_mutex_unlock(&mu);
    if (show) VKLOG("[RED] validation %s: %s", sev & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT ? "error" : "warning", d->pMessage);
    return VK_FALSE;
}

void vk_init(void) {
    static int done; if (done) return; done = 1;
    void *lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) die("[vk] libvulkan.so: %s", dlerror());
    p_vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    vkCreateInstance = (PFN_vkCreateInstance)p_vkGetInstanceProcAddr(NULL, "vkCreateInstance");
#if defined(DM_OHOS)
    const char *iext[] = {"VK_KHR_surface", "VK_OHOS_surface", "VK_EXT_debug_utils"};   // OHOS has no VK_KHR_android_surface: asking for it fails vkCreateInstance with -7
#else
    const char *iext[] = {"VK_KHR_surface", "VK_KHR_android_surface", "VK_EXT_debug_utils"};
#endif
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "dmhost", 1, "nxnative", 1, VK_API_VERSION_1_3};
    // DM_VK_VALIDATE=1: Khronos's validation layer, which the APK carries only when built with it (mkapk.py --extra-so); its messages go to the log
    int validate = getenv("DM_VK_VALIDATE") && atoi(getenv("DM_VK_VALIDATE"));
    const char *layers[] = {"VK_LAYER_KHRONOS_validation"};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, validate ? 1u : 0u, layers, validate ? 3u : 2u, iext};
    VkResult ir = vkCreateInstance(&ici, NULL, &V.inst);
    if (ir && validate) { VKLOG("[RED] validation layer not available (%d): running without it", ir); validate = 0; ici.enabledLayerCount = 0; ici.enabledExtensionCount = 2; ir = vkCreateInstance(&ici, NULL, &V.inst); }
    VKCHK(ir);
    if (validate) {
        PFN_vkCreateDebugUtilsMessengerEXT mk = (PFN_vkCreateDebugUtilsMessengerEXT)p_vkGetInstanceProcAddr(V.inst, "vkCreateDebugUtilsMessengerEXT");
        VkDebugUtilsMessengerCreateInfoEXT mi = {VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT, NULL, 0,
            VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
            VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT, vk_validation_msg, NULL};
        VkDebugUtilsMessengerEXT m; if (mk && !mk(V.inst, &mi, NULL, &m)) VKLOG("validation layer on");
    }
#define VK_LOADI(f) f = (PFN_##f)p_vkGetInstanceProcAddr(V.inst, #f);
    VK_FNS(VK_LOADI)
    uint32_t n = 1; VKCHK(vkEnumeratePhysicalDevices(V.inst, &n, &V.pd)); if (!n) die("[vk] no GPU");
    vkGetPhysicalDeviceProperties(V.pd, &V.props); vkGetPhysicalDeviceMemoryProperties(V.pd, &V.mem);
    // the device names itself before any check below can stop: a Moto g 5G 2024's log (Adreno 619) ended at the timeline check with no GPU or driver named.
    // driver: as Qualcomm encodes it (VK_MAKE_VERSION: 512.530.0), with the raw value for other vendors
    { uint32_t d = V.props.driverVersion;
      VKLOG("GPU %s (vendor %#x, device %#x), Vulkan %u.%u.%u, driver %u.%u.%u (%#x)", V.props.deviceName, V.props.vendorID, V.props.deviceID, VK_API_VERSION_MAJOR(V.props.apiVersion),
            VK_API_VERSION_MINOR(V.props.apiVersion), VK_API_VERSION_PATCH(V.props.apiVersion), d >> 22, d >> 12 & 0x3ff, d & 0xfff, d); }
    uint32_t qn = 0; vkGetPhysicalDeviceQueueFamilyProperties(V.pd, &qn, NULL);
    VkQueueFamilyProperties qp[16]; if (qn > 16) qn = 16; vkGetPhysicalDeviceQueueFamilyProperties(V.pd, &qn, qp);
    V.qf = 0; while (V.qf < qn && (qp[V.qf].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) != (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) V.qf++;
    if (V.qf == qn) die("[vk] no graphics + compute queue");
    uint32_t ne = 0; vkEnumerateDeviceExtensionProperties(V.pd, NULL, &ne, NULL);
    VkExtensionProperties *ex = calloc(ne, sizeof *ex); vkEnumerateDeviceExtensionProperties(V.pd, NULL, &ne, ex);
    const char *want[] = {"VK_KHR_swapchain",
#if defined(DM_OHOS)
                          "VK_OHOS_external_memory",          // the pool import (ohos_vk_platform.h; the Android AHB extension does not exist here)
#else
                          "VK_ANDROID_external_memory_android_hardware_buffer",
#endif
                          "VK_EXT_queue_family_foreign", "VK_EXT_custom_border_color",
                          "VK_EXT_robustness2", "VK_EXT_depth_clip_control", "VK_EXT_provoking_vertex", "VK_EXT_index_type_uint8", "VK_EXT_transform_feedback",
                          "VK_GOOGLE_display_timing"};
    const char *on[64]; uint32_t non = 0;
    for (unsigned i = 0; i < sizeof want / sizeof *want; i++) if (has_ext(ex, ne, want[i])) on[non++] = want[i]; else VKLOG("device has no %s", want[i]);
    // A Vulkan 1.1 or 1.2 device (Legion Y700 2023, Adreno 730: its stock driver reports 1.1) has what the replay uses from 1.2 / 1.3 as extensions: they are enabled
    // when present, so the features chained below and the functions loaded by their KHR names are valid there. A 1.3 device needs none of them
    int v12 = V.props.apiVersion >= VK_API_VERSION_1_2, v13 = V.props.apiVersion >= VK_API_VERSION_1_3; uint32_t npromo = 0;
    static const char *promo12[] = {"VK_KHR_create_renderpass2", "VK_KHR_imageless_framebuffer", "VK_KHR_image_format_list", "VK_KHR_depth_stencil_resolve", "VK_KHR_timeline_semaphore",
        "VK_KHR_shader_float16_int8", "VK_KHR_8bit_storage", "VK_EXT_descriptor_indexing", "VK_EXT_scalar_block_layout", "VK_KHR_uniform_buffer_standard_layout",
        "VK_KHR_shader_float_controls", "VK_KHR_spirv_1_4", "VK_KHR_vulkan_memory_model", "VK_KHR_separate_depth_stencil_layouts", "VK_EXT_host_query_reset",
        "VK_KHR_sampler_mirror_clamp_to_edge", "VK_KHR_draw_indirect_count", "VK_KHR_buffer_device_address", "VK_EXT_shader_viewport_index_layer", "VK_EXT_sampler_filter_minmax",
        "VK_KHR_shader_subgroup_extended_types", "VK_KHR_shader_atomic_int64", "VK_KHR_driver_properties"};
    static const char *promo13[] = {"VK_EXT_image_robustness", "VK_KHR_dynamic_rendering", "VK_KHR_synchronization2", "VK_EXT_shader_demote_to_helper_invocation",
        "VK_EXT_subgroup_size_control", "VK_KHR_copy_commands2", "VK_KHR_maintenance4", "VK_KHR_format_feature_flags2", "VK_EXT_extended_dynamic_state",
        "VK_KHR_zero_initialize_workgroup_memory", "VK_KHR_shader_terminate_invocation", "VK_EXT_inline_uniform_block", "VK_EXT_pipeline_creation_cache_control",
        "VK_EXT_texel_buffer_alignment", "VK_EXT_4444_formats", "VK_KHR_shader_integer_dot_product", "VK_EXT_private_data"};
    for (unsigned i = 0; !v12 && i < sizeof promo12 / sizeof *promo12 && non < 64; i++) if (has_ext(ex, ne, promo12[i])) { on[non++] = promo12[i]; npromo++; }
    for (unsigned i = 0; !v13 && i < sizeof promo13 / sizeof *promo13 && non < 64; i++) if (has_ext(ex, ne, promo13[i])) { on[non++] = promo13[i]; npromo++; }
    // features: what the replay uses when the device has it. VkPhysicalDeviceVulkan11/12/13Features are valid only on a 1.2 / 1.3 device (a 1.1 driver ignores
    // them and nothing would be enabled); below that, the same features come through Vulkan 1.1's own structs and those of the extensions enabled above (xf)
    static const struct { const char *ext; VkStructureType s; } XF[] = {   // ext NULL: Vulkan 1.1 core, VkPhysicalDeviceVulkan11Features's members
        {NULL, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES}, {NULL, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES},
        {NULL, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VARIABLE_POINTERS_FEATURES}, {NULL, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROTECTED_MEMORY_FEATURES},
        {NULL, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES}, {NULL, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES},
        {"VK_KHR_imageless_framebuffer", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGELESS_FRAMEBUFFER_FEATURES}, {"VK_KHR_timeline_semaphore", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES},
        {"VK_KHR_shader_float16_int8", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES}, {"VK_KHR_8bit_storage", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES},
        {"VK_EXT_descriptor_indexing", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES}, {"VK_EXT_scalar_block_layout", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES},
        {"VK_KHR_uniform_buffer_standard_layout", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFORM_BUFFER_STANDARD_LAYOUT_FEATURES}, {"VK_KHR_vulkan_memory_model", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_MEMORY_MODEL_FEATURES},
        {"VK_KHR_separate_depth_stencil_layouts", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SEPARATE_DEPTH_STENCIL_LAYOUTS_FEATURES}, {"VK_EXT_host_query_reset", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES},
        {"VK_KHR_buffer_device_address", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES}, {"VK_KHR_shader_subgroup_extended_types", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_EXTENDED_TYPES_FEATURES},
        {"VK_KHR_shader_atomic_int64", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_INT64_FEATURES},   // (mirror clamp, indirect count, minmax, viewport layer: the extension is the feature)
        {"VK_KHR_dynamic_rendering", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES}, {"VK_KHR_synchronization2", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES},
        {"VK_EXT_shader_demote_to_helper_invocation", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES}, {"VK_EXT_subgroup_size_control", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES},
        {"VK_KHR_maintenance4", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES}, {"VK_KHR_zero_initialize_workgroup_memory", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ZERO_INITIALIZE_WORKGROUP_MEMORY_FEATURES},
        {"VK_KHR_shader_terminate_invocation", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_TERMINATE_INVOCATION_FEATURES}, {"VK_EXT_inline_uniform_block", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INLINE_UNIFORM_BLOCK_FEATURES},
        {"VK_EXT_pipeline_creation_cache_control", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES}, {"VK_KHR_shader_integer_dot_product", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES},
        {"VK_EXT_private_data", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIVATE_DATA_FEATURES}};   // (VK_EXT_image_robustness: robustImageAccess stays off, as on 1.3)
    uint32_t nxf = sizeof XF / sizeof *XF; featx_t xf[sizeof XF / sizeof *XF]; memset(xf, 0, sizeof xf); VkBaseOutStructure *xs = NULL;
    for (int i = (int)nxf - 1; i >= 0; i--) if (XF[i].ext ? is_on(on, non, XF[i].ext) : !v12) { xf[i].h.sType = XF[i].s; xf[i].h.pNext = xs; xs = &xf[i].h; }
    VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, xs};
    VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, v13 ? (void *)&f13 : xs};
    VkPhysicalDeviceVulkan11Features f11 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &f12};
    VkPhysicalDeviceFeatures2 ff = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, v12 ? (void *)&f11 : xs};
    vkGetPhysicalDeviceFeatures2(V.pd, &ff);
    // without timeline semaphores (Vulkan 1.1 drivers: the Adreno 618 / 619 of 2021, 512.530) each submission signals a fence of a ring instead (slots_init).
    // DM_VK_X_FENCES=1 (start-up): the fences on a device that has them; with DM_VK_X_BC_CPU=1 below, a device of today stands in for those drivers
    { const char *e = getenv("DM_VK_X_FENCES");
      V.has_timeline = (v12 ? f12.timelineSemaphore : featx(xf, nxf, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES)[0]) && !(e && atoi(e)); }
    if (!V.has_timeline) VKLOG("no timeline semaphores (Vulkan 1.2 or VK_KHR_timeline_semaphore): submissions signal fences");
    // dynamic rendering is 1.3 or its extension with the feature on; a loaded pointer does not tell, since the loader hands out a trampoline for core functions the driver lacks
    V.has_dynrender = v13 ? f13.dynamicRendering : featx(xf, nxf, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES)[0];
    // imageless framebuffers need render pass 2 (gfx_vk_exec.c rp_get): core in 1.2, else its extension
    V.has_imageless = v12 ? f12.imagelessFramebuffer : featx(xf, nxf, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGELESS_FRAMEBUFFER_FEATURES)[0] && is_on(on, non, "VK_KHR_create_renderpass2");
    if (!V.has_imageless && !V.has_dynrender) die("[vk] the device has neither dynamic rendering nor imageless framebuffers with render pass 2: passes cannot be begun");
    if (!v13) VKLOG("Vulkan %u.%u device: %u extensions enabled for the features promoted to 1.2 / 1.3; dynamic rendering %s", VK_API_VERSION_MAJOR(V.props.apiVersion),
                    VK_API_VERSION_MINOR(V.props.apiVersion), npromo, V.has_dynrender ? "yes" : "no (render pass objects only)");
    VkPhysicalDeviceCustomBorderColorFeaturesEXT fcb = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    VkPhysicalDeviceRobustness2FeaturesEXT fr2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT, &fcb};
    VkPhysicalDeviceDepthClipControlFeaturesEXT fdc = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT, &fr2};
    VkPhysicalDeviceIndexTypeUint8FeaturesEXT fu8 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INDEX_TYPE_UINT8_FEATURES_EXT, &fdc};
    VkPhysicalDeviceTransformFeedbackFeaturesEXT fxf = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT, &fu8};
    VkPhysicalDeviceFeatures2 fx = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &fxf};
    vkGetPhysicalDeviceFeatures2(V.pd, &fx);
    // transform feedback (NVN BeginTransformFeedback; gfx_vk_exec.c xfb_*): Xenoblade Chronicles 3 captures particle state with it
    V.has_xfb = fxf.transformFeedback && has_ext(ex, ne, "VK_EXT_transform_feedback"); fxf.geometryStreams = 0;
#if defined(DM_OHOS)
    V.dev_ext_ohos_memory = has_ext(ex, ne, "VK_OHOS_external_memory") && is_on(on, non, "VK_OHOS_external_memory");   // on[] keeps only the extensions the device had
#endif
    fr2.robustBufferAccess2 = 0; fr2.robustImageAccess2 = 0;   // nullDescriptor only: unbound slots read 0 without a dummy
    V.has_custom_border = fcb.customBorderColors && has_ext(ex, ne, "VK_EXT_custom_border_color");
    V.has_robust2 = fr2.nullDescriptor && has_ext(ex, ne, "VK_EXT_robustness2");
    V.has_depth_clip_ctl = fdc.depthClipControl && has_ext(ex, ne, "VK_EXT_depth_clip_control");
    V.has_viewport_index = v12 ? (f12.shaderOutputViewportIndex && f12.shaderOutputLayer) : has_ext(ex, ne, "VK_EXT_shader_viewport_index_layer");
    V.has_u8 = fu8.indexTypeUint8 && has_ext(ex, ne, "VK_EXT_index_type_uint8");
    V.has_depth_bounds = ff.features.depthBounds != 0;
    V.has_wide_lines = ff.features.wideLines != 0;
    V.has_dtiming = has_ext(ex, ne, "VK_GOOGLE_display_timing");   // frame pacing on the display (gfx_vk_present.c pace_*)
    V.has_bc = ff.features.textureCompressionBC; V.has_astc = ff.features.textureCompressionASTC_LDR; V.has_gs = ff.features.geometryShader;
    { const char *e = getenv("DM_VK_X_BC_CPU"); if (e && atoi(e)) V.has_bc = 0; }   // (start-up) BC textures decoded on the CPU as on a device without them (gfx_vk_tex.c bc_decode)
    V.max_aniso = V.props.limits.maxSamplerAnisotropy;
    // enable: everything the shaders may use that the device has
    VkPhysicalDeviceFeatures en = ff.features; en.robustBufferAccess = 0; en.shaderFloat64 = 0;
    f12.bufferDeviceAddressCaptureReplay = 0; f12.bufferDeviceAddressMultiDevice = 0;
    featx(xf, nxf, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES)[1] = featx(xf, nxf, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES)[2] = 0;   // (its extension's: the same two)
    f13.robustImageAccess = 0;
    fcb.pNext = NULL; fr2.pNext = V.has_custom_border ? (void *)&fcb : NULL; fdc.pNext = V.has_robust2 ? (void *)&fr2 : (V.has_custom_border ? (void *)&fcb : NULL);
    fu8.pNext = V.has_depth_clip_ctl ? (void *)&fdc : fdc.pNext;
    VkBaseOutStructure *ext_head = V.has_u8 ? (VkBaseOutStructure *)&fu8 : (VkBaseOutStructure *)fu8.pNext;
    fxf.pNext = ext_head;
    VkBaseOutStructure *t = ff.pNext; while (t->pNext) t = t->pNext;   // the queried chain (core / promoted features), then the extensions'
    t->pNext = V.has_xfb ? (VkBaseOutStructure *)&fxf : ext_head;
    VkPhysicalDeviceFeatures2 enf = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, ff.pNext, en};
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, V.qf, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &enf, 0, 1, &qci, 0, NULL, non, on, NULL};
    VKCHK(vkCreateDevice(V.pd, &dci, NULL, &V.dev));
    vkGetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)p_vkGetInstanceProcAddr(V.inst, "vkGetDeviceProcAddr");
#define VK_LOADD(f) f = (PFN_##f)vkGetDeviceProcAddr(V.dev, #f); if (!f) f = (PFN_##f)vkGetDeviceProcAddr(V.dev, #f "KHR"); if (!f) f = (PFN_##f)p_vkGetInstanceProcAddr(V.inst, #f);   // a promoted function by its extension's name (Vulkan 1.1 / 1.2 devices)
    VK_DEV_FNS(VK_LOADD)
    { const char *no_bda = getenv("DM_VK_NO_BDA");
      V.has_bda = !(no_bda && atoi(no_bda)) &&
                  (v12 ? f12.bufferDeviceAddress : featx(xf, nxf, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES)[0]) &&
                  vkGetBufferDeviceAddress != NULL; }
    vkGetDeviceQueue(V.dev, V.qf, 0, &V.q);
    VkPipelineCacheCreateInfo pci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    char path[1024]; const char *root = getenv("DM_ROOT"); void *data = NULL; size_t dn = 0;
    if (root && !getenv("DM_VK_NOPCACHE")) { snprintf(path, sizeof path, "%s/vk_pipeline_cache.bin", root); FILE *f = fopen(path, "rb");   // DM_VK_NOPCACHE=1: start empty
        if (f) { fseek(f, 0, SEEK_END); dn = (size_t)ftell(f); fseek(f, 0, SEEK_SET); data = malloc(dn); if (fread(data, 1, dn, f) != dn) dn = 0; fclose(f); } }
    pci.initialDataSize = dn; pci.pInitialData = data;
    if (vkCreatePipelineCache(V.dev, &pci, NULL, &V.pcache)) { pci.initialDataSize = 0; pci.pInitialData = NULL; VKCHK(vkCreatePipelineCache(V.dev, &pci, NULL, &V.pcache)); }
    free(data); free(ex);
    VKLOG("%s, Vulkan %u.%u, driver %#x; timeline semaphores %s, BC %s, ASTC %s, geometry shaders %s, nullDescriptor %s, custom border colours %s, depth clip control %s, transform feedback %s, viewport layer %s, u8idx %s, depthBounds %s, wideLines %s; pipeline cache %zu bytes",
          V.props.deviceName, VK_API_VERSION_MAJOR(V.props.apiVersion), VK_API_VERSION_MINOR(V.props.apiVersion), V.props.driverVersion, V.has_timeline ? "yes" : "no (fences)",
          V.has_bc ? "yes" : "no (decoded on the CPU)", V.has_astc ? "yes" : "no", V.has_gs ? "yes" : "no", V.has_robust2 ? "yes" : "no", V.has_custom_border ? "yes" : "no", V.has_depth_clip_ctl ? "yes" : "no", V.has_xfb ? "yes" : "no", V.has_viewport_index ? "yes" : "no", V.has_u8 ? "yes" : "no", V.has_depth_bounds ? "yes" : "no", V.has_wide_lines ? "yes" : "no", dn);
#if defined(DM_OHOS)
    V.has_frag_atomics = ff.features.fragmentStoresAndAtomics != 0;
    V.has_vert_atomics = ff.features.vertexPipelineStoresAndAtomics != 0;
    { const char *no_i64 = getenv("DM_VK_NO_INT64");
      V.has_int64 = !(no_i64 && atoi(no_i64)) && (ff.features.shaderInt64 != 0); }
    if (v12) {
        VkPhysicalDeviceVulkan12Properties p12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
        VkPhysicalDeviceProperties2 pp2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &p12};
        vkGetPhysicalDeviceProperties2(V.pd, &pp2);
        const char *no_di = getenv("DM_VK_NO_DESC_IDX");
        int allow_di = !(no_di && atoi(no_di));
        V.has_desc_idx = allow_di && f12.descriptorIndexing && f12.shaderSampledImageArrayNonUniformIndexing &&
                         V.props.limits.maxPerStageDescriptorSampledImages >= 16384 &&
                         V.props.limits.maxPerStageDescriptorSamplers >= 1024;
        V.has_desc_idx_img = allow_di && f12.descriptorIndexing && f12.shaderStorageImageArrayNonUniformIndexing &&
                             V.props.limits.maxPerStageDescriptorStorageImages >= 4096;
        VKLOG("desc-idx: idx=%u rtArr=%u partBound=%u nonUnif=%u nonUnifImg=%u uabSamp=%u fAtom=%d vAtom=%d bda=%d int64=%d minSSBO=%llu minUBO=%llu -> use=%d/%d | perStage(img=%u samp=%u sto=%u) | cs(inv=%u sz=%u/%u/%u smem=%u woFmt=%u)",
              f12.descriptorIndexing, f12.runtimeDescriptorArray, f12.descriptorBindingPartiallyBound,
              f12.shaderSampledImageArrayNonUniformIndexing, f12.shaderStorageImageArrayNonUniformIndexing,
              f12.descriptorBindingSampledImageUpdateAfterBind, V.has_frag_atomics, V.has_vert_atomics, V.has_bda, V.has_int64,
              (unsigned long long)V.props.limits.minStorageBufferOffsetAlignment, (unsigned long long)V.props.limits.minUniformBufferOffsetAlignment,
              V.has_desc_idx, V.has_desc_idx_img,
              V.props.limits.maxPerStageDescriptorSampledImages, V.props.limits.maxPerStageDescriptorSamplers,
              V.props.limits.maxPerStageDescriptorStorageImages,
              V.props.limits.maxComputeWorkGroupInvocations,
              V.props.limits.maxComputeWorkGroupSize[0], V.props.limits.maxComputeWorkGroupSize[1], V.props.limits.maxComputeWorkGroupSize[2],
              V.props.limits.maxComputeSharedMemorySize, ff.features.shaderStorageImageWriteWithoutFormat);
    }
#endif
    slots_init();
    completion_start();
}
void vk_pipeline_cache_save(void) {
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER; static size_t last;
    const char *root = getenv("DM_ROOT"); if (!root || !V.pcache) return;
    pthread_mutex_lock(&mu);
    size_t n = 0; if (vkGetPipelineCacheData(V.dev, V.pcache, &n, NULL) || !n || n == last) { pthread_mutex_unlock(&mu); return; }   // unchanged since the last save
    last = n; pthread_mutex_unlock(&mu);
    void *d = malloc(n); if (vkGetPipelineCacheData(V.dev, V.pcache, &n, d)) { free(d); return; }
    char path[1024], tmp[1100]; snprintf(path, sizeof path, "%s/vk_pipeline_cache.bin", root); snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb"); if (f) { fwrite(d, 1, n, f); fclose(f); rename(tmp, path); }
    free(d);
}

// ---------------- memory pools ----------------
// Chunked slab storage: blocks are never moved or freed, so vkpool_t* returned by vk_pool_of (and cached in TLS or passed to vk_pool_ensure)
// stays valid memory when another thread adds a pool. Matches upstream nvn_mtl.m's dynamic pool growth (BotW/TotK allocate >4096 small pools).
enum { POOL_BLK_SHIFT = 10, POOL_BLK_SIZE = 1u << POOL_BLK_SHIFT, POOL_MAX_BLKS = 64, POOL_MAX_TOTAL = (int)(POOL_BLK_SIZE * POOL_MAX_BLKS) };
static vkpool_t *g_pool_blk[POOL_MAX_BLKS]; static int g_npool;
static inline vkpool_t *pool_at(int i) { return &g_pool_blk[i >> POOL_BLK_SHIFT][i & (POOL_BLK_SIZE - 1)]; }
#define POOL_AT(i) pool_at(i)
static pthread_rwlock_t g_pool_mu = PTHREAD_RWLOCK_INITIALIZER;
static uint32_t g_pool_gen;   // bumped under the write lock when a pool is added or removed: vk_pool_of's per-thread cache holds while it is unchanged
// g_pool's indices by lo, remade under the write lock whenever a pool is added or removed: vk_pool_of searches it. A linear scan of g_pool behind the per-thread
// cache was 18% of the profiler's samples of Super Mario Bros. Wonder's replay in its first level (a draw looks up more pools than the cache holds); with the
// search its world map's replay took 4.2 ms a frame instead of 4.6-4.9
static uint32_t *g_pool_ord; static int g_pool_ord_cap;
static int pool_ord_cmp(const void *a, const void *b) { uint64_t x = POOL_AT(*(const uint32_t *)a)->lo, y = POOL_AT(*(const uint32_t *)b)->lo; return x < y ? -1 : x > y; }
static void pool_ord_make(void) { for (int i = 0; i < g_npool; i++) g_pool_ord[i] = (uint32_t)i; qsort(g_pool_ord, (size_t)g_npool, sizeof *g_pool_ord, pool_ord_cmp); }
static int recv_fds(int sock, int *fds, int max) {
    char data[4096], ctl[CMSG_SPACE(sizeof(int) * 16)]; struct iovec iov = {data, sizeof data};
    struct msghdr m = {0}; m.msg_iov = &iov; m.msg_iovlen = 1; m.msg_control = ctl; m.msg_controllen = sizeof ctl;
    if (recvmsg(sock, &m, 0) < 0) return -1;
    int n = 0;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c))
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS)
            for (size_t i = 0; i < (c->cmsg_len - CMSG_LEN(0)) / sizeof(int) && n < max; i++) fds[n++] = ((int *)CMSG_DATA(c))[i];
    return n;
}
static const VkBufferUsageFlags POOL_USAGE0 = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT |
    VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
    VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
#define POOL_USAGE (POOL_USAGE0 | (V.has_xfb ? VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT : 0) | (V.has_bda ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0))   // any pool range may be a transform feedback or raw BDA buffer
// Zero copy: the pages of [mem, mem+size) become a native buffer's, imported as a VkBuffer. 0 on success.
// Android: an AHardwareBuffer's dma-buf mapped over the pool with mmap(MAP_FIXED), imported through
// VK_ANDROID_external_memory_android_hardware_buffer. OHOS: the same shape with the system's own objects -
// OH_NativeBuffer_Alloc makes the buffer, OH_NativeBuffer_Map maps it anywhere, mremap(MREMAP_FIXED) moves
// that mapping onto the pool's address (replacing the anonymous pages the game had there), and
// VkImportNativeBufferInfoOHOS imports the same buffer as the VkBuffer's storage through
// VK_OHOS_external_memory (vulkan_ohos.h; its two calls are libvulkan.so globals).
#if defined(DM_OHOS)
static int pool_zero_copy(vkpool_t *p, uint8_t *mem, uint64_t size) {
    if (size > 0xffffffffull || !V.dev_ext_ohos_memory) return -1;
    // The host page is 16 KB here (not 4 KB as on the Android devices this code shaped itself around). mmap with
    // MAP_FIXED replaces whole host pages: a pool that starts or ends inside a 16 KB page would pull its
    // neighbours' anonymous pages into the dma-buf vma - their contents overwritten, and the tracker's later
    // mprotect on them faulting the replay's reads (measured: sig=11 in memcpy from vk_pools_sync, BotW's
    // +0x123000 pool is 4 KB aligned but 0x3000 off the 16 KB edge). Only a 16 KB-aligned pool of whole pages
    // keeps the neighbourhood intact; the rest stay copied, as they were before this path existed.
    // getpagesize() reports 4 KB here while the kernel's mmap granularity on this device is 16 KB (measured: a
    // 4 KB-aligned pool at 0x...22000 failed MAP_FIXED with EINVAL, its 16 KB-aligned neighbour did not). Take the
    // larger of the two so a pool is only claimed when whole 16 KB pages are its own.
    { uintptr_t pg = (uintptr_t)getpagesize(); if (pg < 0x4000) pg = 0x4000;
      if (((uintptr_t)mem | size) & (pg - 1)) return -3; }
    OH_NativeBuffer_Config c = {(int32_t)size, 1, AHARDWAREBUFFER_FORMAT_BLOB,
        (int32_t)(DM_OHOS_NB_USAGE_DMA | DM_OHOS_NB_USAGE_CPU_READ | DM_OHOS_NB_USAGE_CPU_WRITE | DM_OHOS_NB_USAGE_CPU_READ_OFTEN), 0};
    AHardwareBuffer *ahb = OH_NativeBuffer_Alloc(&c);
    if (!ahb) { VKRED_ONCE(90, "[vk] zero-copy: OH_NativeBuffer_Alloc failed (%zu bytes, BLOB, DMA): %s", (size_t)size, strerror(errno)); return -11; }
    // The dma-buf fd: OH_NativeBuffer keeps it private, but a window buffer wrapping the same buffer exposes
    // it through BufferHandle.fd (OH_NativeWindow_GetBufferHandleFromNative). With the fd, the pages go to the
    // pool's address with a plain mmap(MAP_FIXED) - legal for a dma-buf where mremap is not (mremap refuses to
    // move a VM_PFNMAP vma, EINVAL on this device; mmap just builds the vma where it is told to).
    OHNativeWindowBuffer *nwb = OH_NativeWindow_CreateNativeWindowBufferFromNativeBuffer(ahb);
    BufferHandle *h = nwb ? OH_NativeWindow_GetBufferHandleFromNative(nwb) : NULL;
    int fd = h ? h->fd : -1;
    if (fd < 0) { VKRED_ONCE(90, "[vk] zero-copy: no dma-buf fd from the window buffer (handle %p)", (void *)h); if (nwb) OH_NativeWindow_DestroyNativeWindowBuffer(nwb); OH_NativeBuffer_Unreference(ahb); return -13; }
    // copy the pool's current contents in through a throwaway mapping, then put the buffer's pages at the pool's address
    uint8_t *tmp = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    int ok = tmp != MAP_FAILED;
    if (!ok) VKRED_ONCE(90, "[vk] zero-copy: the dma-buf's own mmap failed: %s", strerror(errno));
    if (ok) { memcpy(tmp, mem, size); munmap(tmp, size); }
    void *at = mmap(mem, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
    if (at != mem) VKRED_ONCE(90, "[vk] zero-copy: MAP_FIXED over the pool failed (got %p, errno %s)", at, strerror(errno));
    ok = ok && at == mem;
    if (!ok) { if (nwb) OH_NativeWindow_DestroyNativeWindowBuffer(nwb); OH_NativeBuffer_Unreference(ahb); return -14; }
    // The window buffer stays alive for the pool's life: its handle's fd is what a later remap would need, and
    // destroying it closes nothing (the buffer holds its own reference), but keeping it costs one struct.
    VkNativeBufferUsageOHOS ub = {VK_STRUCTURE_TYPE_NATIVE_BUFFER_USAGE_OHOS, NULL,
        (uint64_t)(DM_OHOS_NB_USAGE_DMA | DM_OHOS_NB_USAGE_CPU_READ | DM_OHOS_NB_USAGE_CPU_WRITE | DM_OHOS_NB_USAGE_CPU_READ_OFTEN)};
    VkNativeBufferPropertiesOHOS ap = {VK_STRUCTURE_TYPE_NATIVE_BUFFER_PROPERTIES_OHOS, &ub, 0, 0};
    if (vkGetNativeBufferPropertiesOHOS(V.dev, ahb, &ap)) { VKRED_ONCE(90, "[vk] zero-copy: vkGetNativeBufferPropertiesOHOS failed"); if (nwb) OH_NativeWindow_DestroyNativeWindowBuffer(nwb); OH_NativeBuffer_Unreference(ahb); return -2; }
    VkImportNativeBufferInfoOHOS imp = {VK_STRUCTURE_TYPE_IMPORT_NATIVE_BUFFER_INFO_OHOS, NULL, ahb};
    VkMemoryDedicatedAllocateInfo ded = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, &imp, VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkMemoryAllocateFlagsInfo af = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, &ded, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0};
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size, POOL_USAGE, VK_SHARING_MODE_EXCLUSIVE};
    if (vkCreateBuffer(V.dev, &bi, NULL, &p->buf)) { if (nwb) OH_NativeWindow_DestroyNativeWindowBuffer(nwb); OH_NativeBuffer_Unreference(ahb); return -2; }
    ded.buffer = p->buf;
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, V.has_bda ? (void *)&af : (void *)&ded, ap.allocationSize, vk_mem_type(ap.memoryTypeBits, 0, 0)};
    if (vkAllocateMemory(V.dev, &ai, NULL, &p->mem) || vkBindBufferMemory(V.dev, p->buf, p->mem, 0)) { vkDestroyBuffer(V.dev, p->buf, NULL); if (nwb) OH_NativeWindow_DestroyNativeWindowBuffer(nwb); OH_NativeBuffer_Unreference(ahb); return -2; }
    if (V.has_bda) { VkBufferDeviceAddressInfo bdai = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, NULL, p->buf}; p->gpu = vkGetBufferDeviceAddress(V.dev, &bdai); }
    p->ahb = ahb; p->zero_copy = 1;
    return 0;
}
#else
static int pool_zero_copy(vkpool_t *p, uint8_t *mem, uint64_t size) {
    AHardwareBuffer_Desc d = {(uint32_t)size, 1, 1, AHARDWAREBUFFER_FORMAT_BLOB,
        AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN | AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER, 0, 0, 0};
    if (size > 0xffffffffull) return -1;
    AHardwareBuffer *ahb; if (AHardwareBuffer_allocate(&d, &ahb)) { VKRED_ONCE(90, "[vk] zero-copy: AHardwareBuffer_allocate failed (%zu bytes, BLOB, GPU_DATA_BUFFER): %s", (size_t)size, strerror(errno)); return -11; }
    int sv[2]; if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv)) { AHardwareBuffer_release(ahb); return -12; }
    int fds[16], nfd = -1;
    if (!AHardwareBuffer_sendHandleToUnixSocket(ahb, sv[0])) nfd = recv_fds(sv[1], fds, 16);
    close(sv[0]); close(sv[1]);
    if (nfd < 1) { VKRED_ONCE(90, "[vk] zero-copy: sendHandleToUnixSocket gave no fd"); AHardwareBuffer_release(ahb); return -13; }
    // copy the pool's current contents into the buffer through a temporary mapping, then put the buffer's pages at the pool's address
    uint8_t *tmp = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fds[0], 0);
    int ok = tmp != MAP_FAILED;
    if (!ok) VKRED_ONCE(90, "[vk] zero-copy: the AHB's own mmap failed: %s", strerror(errno));
    if (ok) { memcpy(tmp, mem, size); munmap(tmp, size); }
    // MAP_FIXED over the pool's address: the one step that fails when the range cannot be replaced (a mapping
    // already there that is not ours, an alignment the dma-buf does not offer). The errno says which.
    void *at = mmap(mem, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fds[0], 0);
    if (at != mem) VKRED_ONCE(90, "[vk] zero-copy: MAP_FIXED over the pool failed (got %p, errno %s): %s", at, strerror(errno),
        "an earlier mapping owns part of the range, or the pool split across chunks it cannot span");
    ok = ok && at == mem;
    for (int i = 0; i < nfd; i++) close(fds[i]);
    if (!ok) { AHardwareBuffer_release(ahb); return -14; }
    VkAndroidHardwareBufferPropertiesANDROID ap = {VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID};
    VkExternalMemoryBufferCreateInfo eb = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, NULL, VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID};
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &eb, 0, size, POOL_USAGE, VK_SHARING_MODE_EXCLUSIVE};
    if (vkGetAndroidHardwareBufferPropertiesANDROID(V.dev, ahb, &ap) || vkCreateBuffer(V.dev, &bi, NULL, &p->buf)) { AHardwareBuffer_release(ahb); return -2; }
    VkMemoryDedicatedAllocateInfo ded = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, NULL, VK_NULL_HANDLE, p->buf};   // the driver requires a dedicated allocation for an imported AHardwareBuffer
    VkImportAndroidHardwareBufferInfoANDROID imp = {VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID, &ded, ahb};
    VkMemoryAllocateFlagsInfo af = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, &imp, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0};
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, V.has_bda ? (void *)&af : (void *)&imp, ap.allocationSize, vk_mem_type(ap.memoryTypeBits, 0, 0)};
    if (vkAllocateMemory(V.dev, &ai, NULL, &p->mem) || vkBindBufferMemory(V.dev, p->buf, p->mem, 0)) { vkDestroyBuffer(V.dev, p->buf, NULL); AHardwareBuffer_release(ahb); return -2; }
    if (V.has_bda) { VkBufferDeviceAddressInfo bdai = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, NULL, p->buf}; p->gpu = vkGetBufferDeviceAddress(V.dev, &bdai); }
    p->ahb = ahb; p->zero_copy = 1;
    return 0;
}
#endif
// A zero-copy pool's dma-buf mapped again over [mem, mem+len) in one piece per chunk, read-only (nvn_dirty_defrag: the mappings its protection split never merge). 0 = done
int vk_pool_remap_ro(void *mem, size_t len) {
    int rc = 0; uint64_t done = 0;
    pthread_rwlock_rdlock(&g_pool_mu);
    for (int i = 0; i < g_npool && !rc; i++) {
        vkpool_t *p = POOL_AT(i); if (p->base != (uint64_t)(uintptr_t)mem || p->end - p->base != len) continue;
        if (!p->zero_copy) { done += p->hi - p->lo; continue; }   // a copied pool (lazy or materialized): nothing to map again (its protection stays as it is), and done, so defrag stops taking its pages busy
#if defined(DM_OHOS)
        // OHOS: the OH_NativeBuffer mapping the pool was given at zero-copy time is still in place (mremap put
        // it at p->lo and nothing has unmapped it); only its protection differs from what defrag wants. Read-only
        // is what it must come back as, and mprotect covers that without a second mapping.
        void *at = (void *)(uintptr_t)p->lo;
        rc = mprotect(at, p->hi - p->lo, PROT_READ) == 0 ? 0 : -1;
#else
        int sv[2], fds[16], nfd = -1; if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv)) { rc = -1; break; }
        if (!AHardwareBuffer_sendHandleToUnixSocket(p->ahb, sv[0])) nfd = recv_fds(sv[1], fds, 16);
        close(sv[0]); close(sv[1]);
        void *at = (void *)(uintptr_t)p->lo; rc = nfd >= 1 && mmap(at, p->hi - p->lo, PROT_READ, MAP_SHARED | MAP_FIXED, fds[0], 0) == at ? 0 : -1;
        for (int k = 0; k < nfd; k++) close(fds[k]);
#endif
        if (!rc) done += p->hi - p->lo;
    }
    pthread_rwlock_unlock(&g_pool_mu);
    return !rc && done == len ? 0 : -1;
}
static void pool_copy_back(vkpool_t *p) {   // the pages go back to anonymous memory with the buffer's contents (the game may reuse the memory)
    uint64_t size = p->hi - p->lo; uint8_t *mem = (uint8_t *)(uintptr_t)p->lo;
    uint8_t *save = malloc(size); if (save) memcpy(save, mem, size);
    mmap(mem, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (save) { memcpy(mem, save, size); free(save); }
}
// Pools over ZC_CHUNK are made of chunks of at most that size, each a pool entry with an AHardwareBuffer of its own: the Adreno 830's gralloc allocator service
// (vendor.qti.hardware.display.allocator-service, snapalloc) aborts on a BLOB of 812 MB ("ubsan: mul-overflow" in SnapConstraintManager::AlignmentToAlignedConstraints),
// and the whole Android UI restarts with it; 400 MB ones work (13 Sentinels: Aegis Rim's 0x32c00000-byte pool). A range across two chunks has no buffer (vk_pool_of)
#define ZC_CHUNK 0x10000000ull
static void pool_add_one(const void *mem, uint64_t size, uint64_t base, uint64_t end);
// DM_VK_ZEROCOPY_MAX_MB=<n>: pools bigger than n MB are copied, not zero-copy, and kept whole (a copied pool takes no hardware buffer, so no chunks). The Legion Y700
// 2023's gralloc aborts the process (no error returned) allocating a hardware buffer for Unicorn Overlord's 860 MB pool, while its pools up to 250 MB are fine
static int zc_over(uint64_t size) { static uint64_t m = 1; if (m == 1) { const char *e = getenv("DM_VK_ZEROCOPY_MAX_MB"); m = e && atoi(e) > 0 ? (uint64_t)atoi(e) << 20 : 0; } return m && size > m; }
static int dm_zc_on(void);
void mtl_pool_add(const void *mem, uint64_t size) {
    vk_init();
    if (!size) return;
    uint64_t a = (uint64_t)(uintptr_t)mem;
#if defined(DM_OHOS)
    uint64_t chunk = dm_zc_on() ? ZC_CHUNK : (64ull << 20);
#else
    uint64_t chunk = ZC_CHUNK;
#endif
    uint64_t c = ((a | size) & 0xfff) || zc_over(size) ? size : chunk;
    for (uint64_t o = 0; o < size; o += c) pool_add_one((const uint8_t *)mem + o, size - o < c ? size - o : c, a, a + size);
    if (size > c) VKLOG("memory pool %p +%#llx: %llu chunks of at most %#llx", mem, (unsigned long long)size, (unsigned long long)((size + c - 1) / c), c);
}
#if defined(DM_OHOS)
// Zero copy is OPT-IN on OHOS (DM_VK_ZEROCOPY=1): the import works and the pages land at the game's addresses,
// but the dirty-page tracker's protection protocol does not hold on a dma-buf vma here - a protected page takes
// writes without a claimable fault, and once one pool's vma is torn down and rebuilt the tracker's per-page state
// and the kernel's protection disagree, which ends in a fault storm (measured: 21 consecutive on_crash entries
// with no report, BotW, 2026-12-06). Off by default, the copied path is what every earlier build ran.
static int dm_zc_on(void) { static int on = -1; if (on < 0) { const char *e = getenv("DM_VK_ZEROCOPY"); on = e && atoi(e) != 0; } return on; }
#else
static int dm_zc_on(void) { return !getenv("DM_VK_NO_ZEROCOPY"); }   // Android: on unless switched off, as before
#endif
static uint64_t g_cp_live;
static uint64_t g_gmem_ver = 1;
static int g_shadow_pools;
static uint32_t vk_pool_mem_type(uint32_t bits, int *coherent_out) {
#if defined(DM_OHOS)
    // Off unless DM_VK_POOL_CACHED=1 asks for it; 0.8.9 preferred a HOST_CACHED type for the pools. The default was turned off while looking for FFT's title
    // flicker (one frame in three black, Maleoon 935) and stayed off: that flicker's cause was vk_pool_ensure's stamp (zfix-stamp), not the memory type
    // (cached and coherent flickered alike before it), so restoring the 0.8.9 default takes an A/B on that device, nothing more. The log lines name the
    // type each pool got
    static int cached = -1;
    if (cached < 0) { const char *e = getenv("DM_VK_POOL_CACHED"); cached = e && atoi(e); }
    if (cached) {
        uint32_t mt = vk_mem_type(bits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0);
        if (mt == UINT32_MAX)
            mt = vk_mem_type(bits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0);
        if (mt != UINT32_MAX) {
            if (coherent_out) *coherent_out = (V.mem.memoryTypes[mt].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
            { static int n; if (n++ < 2) VKLOG("pool memory: type %u flags %#x (cached 1)", mt, V.mem.memoryTypes[mt].propertyFlags); }
            return mt;
        }
    }
#endif
    uint32_t mt = vk_mem_type(bits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
    if (coherent_out) *coherent_out = 1;
    { static int n; if (n++ < 2) VKLOG("pool memory: type %u flags %#x (coherent, not cached)", mt, V.mem.memoryTypes[mt].propertyFlags); }
    return mt;
}
static VkMappedMemoryRange vk_pool_mmr(const vkpool_t *p, VkDeviceSize off, VkDeviceSize len) {
    VkDeviceSize atom = V.props.limits.nonCoherentAtomSize; if (!atom) atom = 1;
    VkDeviceSize a = off & ~(atom - 1);
    VkDeviceSize end = off + len;
    VkDeviceSize b = (end + atom - 1) & ~(atom - 1);
    VkDeviceSize sz = (b >= p->alloc_size || end >= p->alloc_size) ? VK_WHOLE_SIZE : (b - a);
    return (VkMappedMemoryRange){VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, NULL, p->mem, a, sz};
}
void vk_pool_ensure(vkpool_t *p) {
    if (!p || p->zero_copy || __atomic_load_n(&p->buf, __ATOMIC_ACQUIRE)) return;
    pthread_rwlock_wrlock(&g_pool_mu);
    if (!p->zero_copy && !p->buf) {
        uint64_t size = p->hi - p->lo;
        VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size, POOL_USAGE, VK_SHARING_MODE_EXCLUSIVE};
        VkBuffer buf; VkDeviceMemory mem; void *m;
        VKCHK(vkCreateBuffer(V.dev, &bi, NULL, &buf));
        VkMemoryRequirements req; vkGetBufferMemoryRequirements(V.dev, buf, &req);
        VkMemoryAllocateFlagsInfo af = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0};
        int coh = 1;
        uint32_t mt = vk_pool_mem_type(req.memoryTypeBits, &coh);
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, V.has_bda ? &af : NULL, req.size, mt};
        VKCHK(vkAllocateMemory(V.dev, &ai, NULL, &mem));
        VKCHK(vkBindBufferMemory(V.dev, buf, mem, 0));
        VKCHK(vkMapMemory(V.dev, mem, 0, VK_WHOLE_SIZE, 0, &m));
        if (V.has_bda) {
            VkBufferDeviceAddressInfo bdai = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, NULL, buf};
            p->gpu = vkGetBufferDeviceAddress(V.dev, &bdai);
        }
        uint8_t *lo = (uint8_t *)(uintptr_t)p->lo;
        // zfix-stamp: the stamp covers only before protect+memcpy. Taking it after the copy lost any guest write that
        // faulted in while the 64 MB copy ran (gen <= stamp0): its page stayed writable, every later sync skipped it as
        // clean and the GPU kept the pre-write bytes (FFT title: one of the three frame slots stale for the whole run).
        uint64_t st0 = nvn_dirty_now();
        p->span = nvn_dirty_span(lo, size);
        if (p->span) nvn_dirty_protect(lo, size);
        memcpy(m, lo, size);
        p->mem = mem;
        p->alloc_size = req.size;
        p->coherent = (uint8_t)coh;
        if (!p->coherent) {
            VkMappedMemoryRange mr = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, NULL, mem, 0, VK_WHOLE_SIZE};
            vkFlushMappedMemoryRanges(V.dev, 1, &mr);
        }
        p->synced = 1;
        p->stamp0 = p->stamp = st0;
        p->shadow = m;
        __atomic_store_n(&g_shadow_pools, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&p->buf, buf, __ATOMIC_RELEASE);
        __atomic_fetch_add(&g_gmem_ver, 1, __ATOMIC_RELEASE);
        g_cp_live += req.size;
        static int mlog;
        if (mlog++ < 256) VKLOG("memory pool %p +%#llx materialized (copied live %.1f MB)", lo, (unsigned long long)size, g_cp_live / 1048576.0);
    }
    pthread_rwlock_unlock(&g_pool_mu);
}
static void pool_add_one(const void *mem, uint64_t size, uint64_t base, uint64_t end) {
    pthread_rwlock_wrlock(&g_pool_mu);
    if (g_npool >= POOL_MAX_TOTAL) { pthread_rwlock_unlock(&g_pool_mu); die("[vk] too many memory pools (%d)", g_npool); }
    int blk = g_npool >> POOL_BLK_SHIFT;
    if (!g_pool_blk[blk]) {
        g_pool_blk[blk] = calloc(POOL_BLK_SIZE, sizeof(vkpool_t));
        if (!g_pool_blk[blk]) { pthread_rwlock_unlock(&g_pool_mu); die("[vk] memory pool slab OOM"); }
    }
    if (g_npool >= g_pool_ord_cap) {
        int ncap = g_pool_ord_cap ? g_pool_ord_cap * 2 : (int)POOL_BLK_SIZE;
        uint32_t *no = realloc(g_pool_ord, (size_t)ncap * sizeof *g_pool_ord);
        if (!no) { pthread_rwlock_unlock(&g_pool_mu); die("[vk] memory pool order table OOM"); }
        g_pool_ord = no; g_pool_ord_cap = ncap;
    }
    vkpool_t *p = POOL_AT(g_npool); memset(p, 0, sizeof *p);
    p->lo = (uint64_t)(uintptr_t)mem; p->hi = p->lo + size; p->base = base; p->end = end; { static uint64_t ser; p->serial = ++ser; }
    int zc = ((uintptr_t)mem & 0xfff) || (size & 0xfff) ? -3 : !dm_zc_on() ? -4 : zc_over(end - base) ? -5 : pool_zero_copy(p, (uint8_t *)mem, size);
    if (zc) {
        static int said; if (!said++) VKLOG("[RED] memory pool %p +%#llx could not be zero-copy (%d): a GPU copy is refreshed before each submission (slow)", mem, (unsigned long long)size, zc);
#if !defined(DM_OHOS)
        VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size, POOL_USAGE, VK_SHARING_MODE_EXCLUSIVE};
        VKCHK(vkCreateBuffer(V.dev, &bi, NULL, &p->buf));
        VkMemoryRequirements req; vkGetBufferMemoryRequirements(V.dev, p->buf, &req);
        VkMemoryAllocateFlagsInfo af = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0};
        int coh = 1;
        uint32_t mt = vk_pool_mem_type(req.memoryTypeBits, &coh);
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, V.has_bda ? &af : NULL, req.size, mt};
        VKCHK(vkAllocateMemory(V.dev, &ai, NULL, &p->mem)); VKCHK(vkBindBufferMemory(V.dev, p->buf, p->mem, 0));
        p->alloc_size = req.size; p->coherent = (uint8_t)coh;
        if (V.has_bda) { VkBufferDeviceAddressInfo bdai = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, NULL, p->buf}; p->gpu = vkGetBufferDeviceAddress(V.dev, &bdai); }
        void *m; VKCHK(vkMapMemory(V.dev, p->mem, 0, VK_WHOLE_SIZE, 0, &m)); p->shadow = m;
#endif
    }
#if defined(DM_OHOS)
    else {
        // A zero-copy pool's pages are one physical buffer for CPU and GPU: a CPU write is visible to the GPU
        // and a GPU write to the CPU without any host help, so the dirty-page tracker must not manage them. Its
        // mprotect lands on the dma-buf vma and its write fault then reports a page the tracker does not own
        // (state NONE, writable 0) - measured as the in-game crash this guards against (sig=11 in memcpy from
        // mtl_sub_begin's copy-back, 2026-12-06). hle_nvn.c registers every pool before the backend sees it, so
        // the registration is undone here rather than skipped there.
        nvn_dirty_remove_range(mem);
    }
#endif
    g_npool++; pool_ord_make(); __atomic_fetch_add(&g_pool_gen, 1, __ATOMIC_RELEASE); __atomic_fetch_add(&g_gmem_ver, 1, __ATOMIC_RELEASE);
    int np_now = g_npool;
    pthread_rwlock_unlock(&g_pool_mu);
    if (np_now >= 4096 && !(np_now & (np_now - 1))) VKLOG("memory pool count reached %d (copied live %.1f MB)", np_now, g_cp_live / 1048576.0);
    static uint64_t zc_bytes, cp_bytes; if (zc) cp_bytes += size; else zc_bytes += size;
    static int nlog; if (nlog++ < 24) VKLOG("memory pool %p +%#llx: %s (zero-copy %.1f MB, copied %.1f MB)", mem, (unsigned long long)size, zc ? "copied" : "zero-copy", zc_bytes / 1048576.0, cp_bytes / 1048576.0);
}
void mtl_pool_del(const void *mem) {
    for (;;) {   // every chunk of the pool
        pthread_rwlock_wrlock(&g_pool_mu);
        int i = 0; while (i < g_npool && POOL_AT(i)->base != (uint64_t)(uintptr_t)mem) i++;
        if (i == g_npool) { pthread_rwlock_unlock(&g_pool_mu); return; }
        vkpool_t p = *POOL_AT(i);
        int last = --g_npool;
        if (i != last) *POOL_AT(i) = *POOL_AT(last);
        pool_ord_make(); __atomic_fetch_add(&g_pool_gen, 1, __ATOMIC_RELEASE); __atomic_fetch_add(&g_gmem_ver, 1, __ATOMIC_RELEASE);
        pthread_rwlock_unlock(&g_pool_mu);
        // pool_copy_back runs for every zero-copy pool, OHOS included: it saves the contents, replaces the pages
        // with anonymous memory, and restores them. That is what releases the dma-buf vma - skipping it left the
        // range owned by the old buffer, and the game's next pool at the same address could not MAP_FIXED over it
        // (VM_PFNMAP vmas are not split: EINVAL, measured as pools falling back to copied after a while). The
        // VkBuffer goes with vk_defer_free_buffer below, past the fences.
        if (p.zero_copy) pool_copy_back(&p);
        else if (p.buf) { uint64_t sz = p.hi - p.lo; g_cp_live = g_cp_live > sz ? g_cp_live - sz : 0; }
        free(p.hot);
        free(p.hot_cnt);
        if (p.hot_ref) {
            uint64_t npg = ((p.hi - p.lo) + 4095) / 4096;
            for (uint64_t pi = 0; pi < npg; pi++) free(p.hot_ref[pi]);
            free(p.hot_ref);
        }
        free(p.cb_stamp);
        if (p.buf || p.mem) vk_defer_free_buffer(p.buf, p.mem);   // the native buffer goes with the imported memory's last reference
        if (p.ahb) {
#if defined(DM_OHOS)
            nvn_dirty_remove_range(mem);   // in case registration raced this teardown (pool_add_one removes on success)
            OH_NativeBuffer_Unreference((OH_NativeBuffer *)p.ahb);
#else
            AHardwareBuffer_release(p.ahb);
#endif
        }
    }
}
vkpool_t *vk_pool_of(uint64_t addr, uint64_t len) {
    // the last pools this thread found, while none was added or removed: the replay looks up every buffer binding of every draw, and the read lock alone was ~6% of it
    static __thread struct { uint32_t gen; vkpool_t *p[4]; } c;   // gen: g_pool_gen + 1 (0: empty)
    uint32_t g = __atomic_load_n(&g_pool_gen, __ATOMIC_ACQUIRE) + 1;
    if (c.gen == g) for (int i = 0; i < 4; i++) { vkpool_t *p = c.p[i]; if (p && addr >= p->lo && addr + len <= p->hi) return p; }
    vkpool_t *r = NULL; int across = 0;
    pthread_rwlock_rdlock(&g_pool_mu);
    int lo = 0, hi = g_npool;   // the last pool by lo that starts at or below addr
    while (lo < hi) { int m = (lo + hi) / 2; if (POOL_AT(g_pool_ord[m])->lo <= addr) lo = m + 1; else hi = m; }
    if (lo > 0) { vkpool_t *p = POOL_AT(g_pool_ord[lo - 1]); if (addr + len <= p->hi) r = p; }
    if (!r)   // not in that one: the scan as before (pools over the same memory, and the range across two chunks it reports)
    for (int i = 0; i < g_npool; i++) { vkpool_t *q = POOL_AT(i); if (addr >= q->lo && addr + len <= q->hi) { r = q; break; }
                                           else if (addr >= q->lo && addr < q->hi && addr + len <= q->end) across = 1; }
    pthread_rwlock_unlock(&g_pool_mu);
    if (r) { if (c.gen != g) { memset(&c, 0, sizeof c); c.gen = g; } memmove(&c.p[1], &c.p[0], 3 * sizeof *c.p); c.p[0] = r; }
    if (!r && across) { static uint64_t n; uint64_t k = ++n; if (!(k & (k - 1))) LOG("[RED] [vk] %llu ranges across two chunks of a memory pool (ZC_CHUNK; this one %#llx +%#llx): no buffer for them", (unsigned long long)k, (unsigned long long)addr, (unsigned long long)len); }
    return r;
}
uint32_t vk_pool_gen(void) { return __atomic_load_n(&g_pool_gen, __ATOMIC_ACQUIRE); }   // pools added or removed (gfx_vk_exec.c's descriptor set memo: vk_pool_of's results hold while it is unchanged)
int vk_buf_at(uint64_t addr, uint64_t len, VkBuffer *buf, VkDeviceSize *off) {
    vkpool_t *p = vk_pool_of(addr, len ? len : 1);
    if (!p) return 0;
    vk_pool_ensure(p);
    *buf = p->buf; *off = addr - p->lo; return 1;
}
// DM_VK_VDUMP (gfx_vk_exec.c vdump): the host mapping of the GPU copy of a pool range; 0 when it is no copied pool range, 1 coherent, 2 not
int vk_pool_shadow_at(uint64_t addr, uint64_t len, const uint8_t **shadow, VkDeviceSize *off) {
    vkpool_t *p = vk_pool_of(addr, len ? len : 1); if (!p || !p->shadow) return 0;
    *shadow = p->shadow; *off = addr - p->lo; return p->coherent ? 1 : 2;
}
int mtl_addr(uint64_t addr, uint64_t len, void **buf, uint64_t *off) {
    vkpool_t *p = vk_pool_of(addr, len ? len : 1);
    if (!p) return 0;
    if (buf) *buf = (void *)(uintptr_t)p->lo; if (off) *off = addr - p->lo; return 1;
}
int mtl_pool_span(uint64_t addr, uint64_t *lo, uint64_t *hi) {
    vkpool_t *p = vk_pool_of(addr, 1);
    if (!p) return 0;
    if (lo) *lo = p->base ? p->base : p->lo;
    if (hi) *hi = p->end ? p->end : p->hi;
    return 1;
}
void mtl_alias_drop_pool(const void *pool) { void vk_tex_drop_pool(const void *); vk_tex_drop_pool(pool); }
// The NVN flags of the pool at mem (hle_nvn.c, after mtl_pool_add): a copied pool the CPU maps uncached (CPU_UNCACHED, 0x2) is one the game writes and the GPU reads;
// the game reads GPU results from cached memory, so such a pool is not copied back after each submission
void vk_pool_set_flags(const void *mem, int flags) {
    pthread_rwlock_rdlock(&g_pool_mu);
    for (int i = 0; i < g_npool; i++) if (POOL_AT(i)->base == (uint64_t)(uintptr_t)mem) POOL_AT(i)->flags = flags;   // (every chunk of it)
    pthread_rwlock_unlock(&g_pool_mu);
    __atomic_fetch_add(&g_gmem_ver, 1, __ATOMIC_RELEASE);
}

// ---------------- raw global memory (BDA) pool table (DMSH_GMEM_MAP_CB_SLOT = 0xFF, reg 252) ----------------
typedef struct { uint64_t lo, hi; } gmem_rng_t;
typedef struct { const void *obj, *pool; uint64_t lo, hi; } gmem_vbuf_t;
static pthread_mutex_t g_gmem_rng_mu = PTHREAD_MUTEX_INITIALIZER;
static gmem_rng_t *g_gmem_addr; static int g_ngmem_addr, g_cap_gmem_addr;
static gmem_rng_t *g_gmem_vtouch; static int g_ngmem_vtouch, g_cap_gmem_vtouch;
static gmem_vbuf_t *g_gmem_vbuf; static int g_ngmem_vbuf, g_cap_gmem_vbuf;
static int gmem_rng_add(gmem_rng_t **arr, int *n, int *cap, uint64_t lo, uint64_t hi) {
    if (hi <= lo) return 0;
    int i = 0;
    while (i < *n && (*arr)[i].hi < lo) i++;
    if (i < *n && (*arr)[i].lo <= lo && (*arr)[i].hi >= hi) return 0;   // already covered
    uint64_t mlo = lo, mhi = hi;
    int j = i;
    while (j < *n && (*arr)[j].lo <= mhi) {
        if ((*arr)[j].lo < mlo) mlo = (*arr)[j].lo;
        if ((*arr)[j].hi > mhi) mhi = (*arr)[j].hi;
        j++;
    }
    int rem = j - i;
    if (rem == 0) {
        if (*n == *cap) { *cap = *cap ? *cap * 2 : 64; *arr = realloc(*arr, (size_t)*cap * sizeof **arr); }
        memmove(&(*arr)[i + 1], &(*arr)[i], (size_t)(*n - i) * sizeof **arr);
        (*arr)[i] = (gmem_rng_t){mlo, mhi};
        (*n)++;
    } else {
        (*arr)[i] = (gmem_rng_t){mlo, mhi};
        if (rem > 1) {
            memmove(&(*arr)[i + 1], &(*arr)[j], (size_t)(*n - j) * sizeof **arr);
            *n -= (rem - 1);
        }
    }
    return 1;
}
static int gmem_rng_sub(gmem_rng_t **arr, int *n, int *cap, uint64_t lo, uint64_t hi) {
    if (hi <= lo || !*n) return 0;
    int changed = 0;
    for (int i = 0; i < *n;) {
        if ((*arr)[i].hi <= lo || (*arr)[i].lo >= hi) { i++; continue; }
        changed = 1;
        if ((*arr)[i].lo >= lo && (*arr)[i].hi <= hi) {
            memmove(&(*arr)[i], &(*arr)[i + 1], (size_t)(*n - i - 1) * sizeof **arr);
            (*n)--;
        } else if ((*arr)[i].lo < lo && (*arr)[i].hi > hi) {
            uint64_t rhi = (*arr)[i].hi;
            (*arr)[i].hi = lo;
            if (*n == *cap) { *cap = *cap ? *cap * 2 : 64; *arr = realloc(*arr, (size_t)*cap * sizeof **arr); }
            memmove(&(*arr)[i + 2], &(*arr)[i + 1], (size_t)(*n - i - 1) * sizeof **arr);
            (*arr)[i + 1] = (gmem_rng_t){hi, rhi};
            (*n)++;
            i += 2;
        } else if ((*arr)[i].lo < lo) {
            (*arr)[i].hi = lo; i++;
        } else {
            (*arr)[i].lo = hi; i++;
        }
    }
    return changed;
}
static int gmem_rng_overlaps(const gmem_rng_t *arr, int n, uint64_t lo, uint64_t hi) {
    int a = 0, b = n;
    while (a < b) { int m = (a + b) / 2; if (arr[m].hi <= lo) a = m + 1; else b = m; }
    return a < n && arr[a].lo < hi;
}
void vk_pool_mark_addressed(const void *mem, uint64_t size) {
    if (!mem || !size) return;
    uint64_t lo = (uint64_t)(uintptr_t)mem, hi = lo + size;
    pthread_mutex_lock(&g_gmem_rng_mu);
    int ch = gmem_rng_add(&g_gmem_addr, &g_ngmem_addr, &g_cap_gmem_addr, lo, hi);
    pthread_mutex_unlock(&g_gmem_rng_mu);
    if (ch) __atomic_fetch_add(&g_gmem_ver, 1, __ATOMIC_RELEASE);
}
void mtl_pool_unaddress(const void *mem, uint64_t size) {
    if (!mem || !size) return;
    uint64_t lo = (uint64_t)(uintptr_t)mem, hi = lo + size;
    pthread_mutex_lock(&g_gmem_rng_mu);
    int ch = gmem_rng_sub(&g_gmem_addr, &g_ngmem_addr, &g_cap_gmem_addr, lo, hi);
    ch |= gmem_rng_sub(&g_gmem_vtouch, &g_ngmem_vtouch, &g_cap_gmem_vtouch, lo, hi);
    pthread_mutex_unlock(&g_gmem_rng_mu);
    if (ch) __atomic_fetch_add(&g_gmem_ver, 1, __ATOMIC_RELEASE);
}
void mtl_vbuf_add(const void *buf_obj, const void *pool, const void *mem, uint64_t size) {
    if (!mem || !size) return;
    uint64_t lo = (uint64_t)(uintptr_t)mem, hi = lo + size;
    pthread_mutex_lock(&g_gmem_rng_mu);
    for (int i = 0; i < g_ngmem_vbuf; i++) {
        if (g_gmem_vbuf[i].obj == buf_obj) {
            g_gmem_vbuf[i] = (gmem_vbuf_t){buf_obj, pool, lo, hi};
            pthread_mutex_unlock(&g_gmem_rng_mu);
            __atomic_fetch_add(&g_gmem_ver, 1, __ATOMIC_RELEASE);
            return;
        }
    }
    if (g_ngmem_vbuf == g_cap_gmem_vbuf) {
        g_cap_gmem_vbuf = g_cap_gmem_vbuf ? g_cap_gmem_vbuf * 2 : 64;
        g_gmem_vbuf = realloc(g_gmem_vbuf, (size_t)g_cap_gmem_vbuf * sizeof *g_gmem_vbuf);
    }
    g_gmem_vbuf[g_ngmem_vbuf++] = (gmem_vbuf_t){buf_obj, pool, lo, hi};
    pthread_mutex_unlock(&g_gmem_rng_mu);
    __atomic_fetch_add(&g_gmem_ver, 1, __ATOMIC_RELEASE);
}
void mtl_vbuf_del(const void *buf_obj) {
    pthread_mutex_lock(&g_gmem_rng_mu);
    int ch = 0;
    for (int i = 0; i < g_ngmem_vbuf; i++) {
        if (g_gmem_vbuf[i].obj == buf_obj) { g_gmem_vbuf[i] = g_gmem_vbuf[--g_ngmem_vbuf]; ch = 1; break; }
    }
    pthread_mutex_unlock(&g_gmem_rng_mu);
    if (ch) __atomic_fetch_add(&g_gmem_ver, 1, __ATOMIC_RELEASE);
}
void mtl_vbuf_drop_pool(const void *pool) {
    pthread_mutex_lock(&g_gmem_rng_mu);
    int o = 0;
    for (int i = 0; i < g_ngmem_vbuf; i++) if (g_gmem_vbuf[i].pool != pool) g_gmem_vbuf[o++] = g_gmem_vbuf[i];
    int ch = o != g_ngmem_vbuf; g_ngmem_vbuf = o;
    pthread_mutex_unlock(&g_gmem_rng_mu);
    if (ch) __atomic_fetch_add(&g_gmem_ver, 1, __ATOMIC_RELEASE);
}
void mtl_vbuf_drop_range(const void *mem, uint64_t size) {
    if (!mem || !size) return;
    uint64_t lo = (uint64_t)(uintptr_t)mem, hi = lo + size;
    pthread_mutex_lock(&g_gmem_rng_mu);
    int o = 0;
    for (int i = 0; i < g_ngmem_vbuf; i++)
        if (g_gmem_vbuf[i].hi <= lo || g_gmem_vbuf[i].lo >= hi) g_gmem_vbuf[o++] = g_gmem_vbuf[i];
    int ch = o != g_ngmem_vbuf; g_ngmem_vbuf = o;
    pthread_mutex_unlock(&g_gmem_rng_mu);
    if (ch) __atomic_fetch_add(&g_gmem_ver, 1, __ATOMIC_RELEASE);
}
void mtl_vtouch_add(const void *mem, uint64_t size) {
    if (!mem || !size) return;
    uint64_t lo = (uint64_t)(uintptr_t)mem, hi = lo + size;
    pthread_mutex_lock(&g_gmem_rng_mu);
    int ch = gmem_rng_add(&g_gmem_vtouch, &g_ngmem_vtouch, &g_cap_gmem_vtouch, lo, hi);
    pthread_mutex_unlock(&g_gmem_rng_mu);
    if (ch) __atomic_fetch_add(&g_gmem_ver, 1, __ATOMIC_RELEASE);
}
typedef struct { uint64_t lo, size, parent_sz; int flags; } gmem_cand_t;
static int gmem_cand_cmp(const void *a, const void *b) {
    uint64_t x = ((const gmem_cand_t *)a)->parent_sz, y = ((const gmem_cand_t *)b)->parent_sz;
    return x < y ? -1 : x > y;
}
#define VK_GMEM_HINT_SHIFT 21
#define VK_GMEM_LEGACY_ENTRIES 8192
static pthread_mutex_t g_gmem_build_mu = PTHREAD_MUTEX_INITIALIZER;
static VkBuffer g_gmem_buf, g_gmem_log_buf;
static VkDeviceMemory g_gmem_mem, g_gmem_log_mem;
static VkDeviceSize g_gmem_buf_sz;
static uint64_t g_gmem_built_ver;
static uint8_t g_gmem_host_tbl[DMSH_GMEM_MAP_ENTRIES * DMSH_GMEM_MAP_ENTRY];
#ifndef DMSH_GMEM_RADIX_WORD
#define DMSH_GMEM_RADIX_WORD DMSH_GMEM_HDR_WORD
#endif
void vk_gmem_admit_ptr(uint64_t ptr, uint64_t sh_key) {
    if (!V.has_bda || ptr < 0x100000000ull || ptr > 0x0000ffffffffffffull) return;
    static __thread struct { uint32_t gen; uint64_t base[64]; int n; } cache;
    uint32_t g = __atomic_load_n(&g_pool_gen, __ATOMIC_ACQUIRE) + 1;
    vkpool_t *p = vk_pool_of(ptr, 1);
    if (!p) return;
    uint64_t key_base = (p->end - p->base <= (512ull << 20)) ? p->base : p->lo;
    if (cache.gen == g) {
        for (int i = 0; i < cache.n; i++) if (cache.base[i] == key_base) return;
    } else {
        cache.gen = g; cache.n = 0;
    }
    uint64_t mlo = (p->end - p->base <= (512ull << 20)) ? p->base : p->lo;
    uint64_t mhi = (p->end - p->base <= (512ull << 20)) ? p->end : p->hi;
    int had_all = 1, mat_cnt = 0;
    uint64_t cur = mlo;
    while (cur < mhi) {
        vkpool_t *q = vk_pool_of(cur, 1);
        if (!q) { cur += 0x10000; continue; }
        if (!q->zero_copy && !__atomic_load_n(&q->buf, __ATOMIC_ACQUIRE)) {
            had_all = 0;
            vk_pool_ensure(q);
            mat_cnt++;
        }
        if (q->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL) mtl_vtouch_add((const void *)(uintptr_t)q->lo, q->hi - q->lo);
        vk_pool_mark_addressed((const void *)(uintptr_t)q->lo, q->hi - q->lo);
        cur = q->hi;
    }
    if (cache.n < 64) cache.base[cache.n++] = key_base;
    if (!had_all) {
        static int dlog;
        if (dlog++ < 32) VKLOG("[gmem-disc] sh=%016llx ptr=%#llx -> range %#llx+%#llx (mat %d chunks, flags=%#x, gpu=%#llx)",
            (unsigned long long)sh_key, (unsigned long long)ptr, (unsigned long long)mlo, (unsigned long long)(mhi - mlo),
            mat_cnt, p->flags, (unsigned long long)p->gpu);
    }
}
VkBuffer vk_gmem_map(VkDeviceSize *sz_out) {
    const VkDeviceSize ent_bytes = (VkDeviceSize)DMSH_GMEM_MAP_ENTRIES * DMSH_GMEM_MAP_ENTRY;
    if (sz_out) *sz_out = ent_bytes;
    if (!V.has_bda) return VK_NULL_HANDLE;
    uint64_t ver0 = __atomic_load_n(&g_gmem_ver, __ATOMIC_ACQUIRE);
    pthread_mutex_lock(&g_gmem_build_mu);
    if (g_gmem_buf && g_gmem_built_ver == ver0) {
        VkBuffer r = g_gmem_buf;
        if (sz_out) *sz_out = g_gmem_buf_sz;
        pthread_mutex_unlock(&g_gmem_build_mu);
        return r;
    }
    // Pass 1: lazily materialize eligible addressed pools (smallest parent pools first; skip huge >512 MB texture heaps).
    // On !zero_copy (OHOS), each materialized pool duplicates guest RAM in HOST_VISIBLE VkDeviceMemory (counted in RssAnon),
    // and nvnTextureGetTextureAddress marks thousands of streamed texture pools as addressed (~700+ MB in Switch 2 games).
    // Bound buffers are already materialized by vk_buf_at() and raw-pointer targets by vk_gmem_discover()/vk_gmem_admit_ptr(),
    // so cap eager Pass 1 materialization tightly on OHOS and skip compressible/physical/shader-code pools here.
    static int max_mb = -1, allow_huge = -1, eager_mb = -1;
    if (max_mb < 0) { const char *e = getenv("DM_VK_GMEM_MAX_MB"); max_mb = (e && atoi(e) > 0) ? atoi(e) : 2048; }
    if (allow_huge < 0) { const char *e = getenv("DM_VK_GMEM_ALLOW_HUGE"); allow_huge = (e && atoi(e)) ? 1 : 0; }
#if defined(DM_OHOS)
    if (eager_mb < 0) { const char *e = getenv("DM_VK_GMEM_EAGER_MB"); eager_mb = (e && *e) ? atoi(e) : 0; }
    static uint64_t g_gmem_eager_bytes;
    uint64_t eager_cap = eager_mb > 0 ? ((uint64_t)eager_mb << 20) : 0;
#else
    if (eager_mb < 0) eager_mb = max_mb;
#endif
    int ncand = 0, cand_cap = 0, skipped_huge = 0, skipped_cap = 0, skipped_tex = 0, mat_new = 0;
    pthread_rwlock_rdlock(&g_pool_mu);
    gmem_cand_t *cand = g_npool > 0 ? malloc((size_t)g_npool * sizeof *cand) : NULL;
    cand_cap = cand ? g_npool : 0;
    pthread_mutex_lock(&g_gmem_rng_mu);
    for (int i = 0; i < g_npool; i++) {
        vkpool_t *p = POOL_AT(i);
        if (p->zero_copy || __atomic_load_n(&p->buf, __ATOMIC_ACQUIRE)) continue;
        int elig = 0;
        if (p->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL) {
            if (gmem_rng_overlaps(g_gmem_vtouch, g_ngmem_vtouch, p->lo, p->hi)) elig = 1;
            else for (int j = 0; j < g_ngmem_vbuf; j++)
                if (g_gmem_vbuf[j].lo < p->hi && p->lo < g_gmem_vbuf[j].hi) { elig = 1; break; }
        } else {
            elig = gmem_rng_overlaps(g_gmem_addr, g_ngmem_addr, p->lo, p->hi);
        }
        if (!elig) continue;
        uint64_t psz = p->end > p->base ? p->end - p->base : p->hi - p->lo;
#if defined(DM_OHOS)
        if (!allow_huge && (p->flags & (NVN_MEMORY_POOL_FLAGS_COMPRESSIBLE | NVN_MEMORY_POOL_FLAGS_PHYSICAL | NVN_MEMORY_POOL_FLAGS_SHADER_CODE))) {
            skipped_tex++;
            continue;
        }
        if (!allow_huge && psz > (4ull << 20)) {
            skipped_huge++;
            continue;
        }
#endif
        if (!allow_huge && psz > (512ull << 20)) {
            skipped_huge++;
            static int hlog;
            if (hlog < 8) { hlog++; VKLOG("gmem_map: skip huge unmaterialized pool %#llx +%#llx (parent %.0f MB, flags=%#x)",
                (unsigned long long)p->lo, (unsigned long long)(p->hi - p->lo), psz / 1048576.0, p->flags); }
            continue;
        }
        if (ncand < cand_cap) cand[ncand++] = (gmem_cand_t){p->lo, p->hi - p->lo, psz, p->flags};
    }
    pthread_mutex_unlock(&g_gmem_rng_mu);
    pthread_rwlock_unlock(&g_pool_mu);
    if (ncand > 1) qsort(cand, (size_t)ncand, sizeof *cand, gmem_cand_cmp);
    uint64_t cap_bytes = (uint64_t)max_mb << 20;
    for (int i = 0; i < ncand; i++) {
        if (g_cp_live + cand[i].size > cap_bytes) { skipped_cap++; continue; }
#if defined(DM_OHOS)
        if (g_gmem_eager_bytes + cand[i].size > eager_cap) { skipped_cap++; continue; }
#endif
        vkpool_t *p = vk_pool_of(cand[i].lo, cand[i].size);
        if (p && !p->zero_copy && !__atomic_load_n(&p->buf, __ATOMIC_ACQUIRE)) {
            vk_pool_ensure(p);
#if defined(DM_OHOS)
            g_gmem_eager_bytes += cand[i].size;
#endif
            mat_new++;
        }
    }
    free(cand);
    // Pass 2: build gmem_map entries (512 KB) + legacy 8192-entry hints + 4-level radix directory (dmsh_abi.h)
    uint8_t *t = g_gmem_host_tbl;
    memset(t, 0, (size_t)ent_bytes);
    for (int k = 1; k < DMSH_GMEM_MAP_ENTRIES; k++) memset(t + (size_t)k * DMSH_GMEM_MAP_ENTRY, 0xff, 8);
    int n = 1, over = 0; uint64_t end = 0;
    pthread_rwlock_rdlock(&g_pool_mu);
    uint64_t ver1 = __atomic_load_n(&g_gmem_ver, __ATOMIC_ACQUIRE);
    for (int k = 0; k < g_npool; k++) {
        vkpool_t *p = POOL_AT(g_pool_ord[k]);
        if (!p->buf || !p->gpu) continue;
        uint64_t lo = p->lo > end ? p->lo : end, hi = p->hi;
        if (lo >= hi) continue;
        uint64_t delta = p->gpu - p->lo;
        while (lo < hi) {
            if (n == DMSH_GMEM_MAP_ENTRIES) { over++; break; }
            uint64_t sub_hi = hi;
            uint64_t next4g = ((lo >> 32) + 1) << 32;
            if (next4g > lo && next4g < sub_hi) sub_hi = next4g;
            if (sub_hi - lo > UINT32_MAX) sub_hi = lo + (1ull << 31);
            uint8_t *entry = t + (size_t)n++ * DMSH_GMEM_MAP_ENTRY;
            uint64_t e[3] = {lo, sub_hi, delta};
            memcpy(entry, e, sizeof e);
            uint32_t span = (uint32_t)(sub_hi - lo);
            memcpy(entry + 28, &span, sizeof span);
            lo = sub_hi;
        }
        if (lo > end) end = lo;
    }
    pthread_rwlock_unlock(&g_pool_mu);
    // Legacy 8192-entry 2 MiB hint table in byte 24 (reserved in radix ABI) for older shaders.dmsv compatibility
    int n_leg = n < VK_GMEM_LEGACY_ENTRIES ? n : VK_GMEM_LEGACY_ENTRIES;
    for (int k = 1; k < n_leg; k++) {
        uint64_t e0, e1;
        memcpy(&e0, t + (size_t)k * DMSH_GMEM_MAP_ENTRY, 8);
        memcpy(&e1, t + (size_t)k * DMSH_GMEM_MAP_ENTRY + 8, 8);
        if (e1 <= e0) continue;
        uint64_t c0 = e0 >> VK_GMEM_HINT_SHIFT, c1 = (e1 - 1) >> VK_GMEM_HINT_SHIFT;
        if (k > 1) {
            uint64_t prev_end; memcpy(&prev_end, t + (size_t)(k - 1) * DMSH_GMEM_MAP_ENTRY + 8, 8);
            if (prev_end > (c0 << VK_GMEM_HINT_SHIFT)) c0++;
        }
        if (k + 1 < n_leg) {
            uint64_t next_lo; memcpy(&next_lo, t + (size_t)(k + 1) * DMSH_GMEM_MAP_ENTRY, 8);
            if (next_lo < ((c1 + 1) << VK_GMEM_HINT_SHIFT)) { if (c1 == 0) continue; c1--; }
        }
        for (uint64_t c = c0; c <= c1 && c < (1ull << (32 - 13)); c++) {
            uint32_t hint = (uint32_t)((c << 13) | (unsigned)k);
            memcpy(t + (size_t)(c % VK_GMEM_LEGACY_ENTRIES) * DMSH_GMEM_MAP_ENTRY + 24, &hint, sizeof hint);
        }
    }
    // 4-level (9+9+9+9) page-table radix directory appended at DMSH_GMEM_RADIX_WORD (shared helper: nvn_gmem_map.h)
    size_t rlen = 0;
    uint32_t *rad = nvn_gmem_radix_build(t, n, (uint32_t)DMSH_GMEM_RADIX_WORD, &rlen);
    if (!rad) die("raw global memory radix directory OOM");
    VkDeviceSize full_sz = ent_bytes + (VkDeviceSize)(rlen * sizeof(uint32_t));
    VkBuffer b = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, full_sz, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_SHARING_MODE_EXCLUSIVE};
    VKCHK(vkCreateBuffer(V.dev, &bi, NULL, &b));
    VkMemoryRequirements req; vkGetBufferMemoryRequirements(V.dev, b, &req);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size,
        vk_mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0)};
    VKCHK(vkAllocateMemory(V.dev, &ai, NULL, &mem));
    VKCHK(vkBindBufferMemory(V.dev, b, mem, 0));
    void *mp = NULL; VKCHK(vkMapMemory(V.dev, mem, 0, full_sz, 0, &mp));
    memcpy(mp, t, (size_t)ent_bytes);
    memcpy((uint8_t *)mp + ent_bytes, rad, rlen * sizeof(uint32_t));
    free(rad);
    vkUnmapMemory(V.dev, mem);
    if (over) VKRED_ONCE(140, "raw global memory: %d more pools than %d entries", over, DMSH_GMEM_MAP_ENTRIES - 1);
    if (g_gmem_buf) {
        if (vk_sub_open()) vk_defer_free_buffer(g_gmem_buf, g_gmem_mem);
        else { vkDestroyBuffer(V.dev, g_gmem_buf, NULL); vkFreeMemory(V.dev, g_gmem_mem, NULL); }
    }
    g_gmem_buf = b; g_gmem_mem = mem; g_gmem_buf_sz = full_sz; g_gmem_built_ver = ver1;
    if (sz_out) *sz_out = full_sz;
    static int glog;
    if (glog++ < 16) VKLOG("gmem_map: %d ranges (%zu KB radix, mat %d new, skip_tex %d, skip_huge %d, skip_cap %d, copied live %.1f MB, ver %llu)",
        n - 1, (rlen * sizeof(uint32_t)) >> 10, mat_new, skipped_tex, skipped_huge, skipped_cap, g_cp_live / 1048576.0, (unsigned long long)ver1);
    pthread_mutex_unlock(&g_gmem_build_mu);
    return b;
}
VkBuffer vk_gmem_log(VkDeviceSize *sz_out) {
    const VkDeviceSize lsz = DMSH_GMEM_MAP_ENTRIES / 8;
    if (sz_out) *sz_out = lsz;
    if (g_gmem_log_buf) return g_gmem_log_buf;
    pthread_mutex_lock(&g_gmem_build_mu);
    if (!g_gmem_log_buf) {
        VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, lsz,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE};
        VKCHK(vkCreateBuffer(V.dev, &bi, NULL, &g_gmem_log_buf));
        VkMemoryRequirements req; vkGetBufferMemoryRequirements(V.dev, g_gmem_log_buf, &req);
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size,
            vk_mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0)};
        VKCHK(vkAllocateMemory(V.dev, &ai, NULL, &g_gmem_log_mem));
        VKCHK(vkBindBufferMemory(V.dev, g_gmem_log_buf, g_gmem_log_mem, 0));
        void *mp = NULL; VKCHK(vkMapMemory(V.dev, g_gmem_log_mem, 0, lsz, 0, &mp));
        memset(mp, 0, (size_t)lsz);
        vkUnmapMemory(V.dev, g_gmem_log_mem);
    }
    VkBuffer r = g_gmem_log_buf;
    pthread_mutex_unlock(&g_gmem_build_mu);
    return r;
}
static uint64_t g_sub_coalesced, g_brk_w, g_brk_res, g_brk_sh;
static uint64_t g_sync_bytes, g_sync_full, g_sync_ns, g_sync_hot, g_sync_dirty;
// cumulative copy-back time and the number of submissions it covered: the completion thread's share of a frame,
// which the replay's own timers cannot see. Printed beside the pool sync line so one log read gives both.
static uint64_t g_cb_ns, g_cb_n;
// how long mtl_sub_begin waited for the previous submission's copy-back before syncing the pools: the frame's
// pipeline serialises here, so this is the cost of that serialisation, not of the GPU.
static uint64_t g_subwait_ns, g_subwait_n;   // copied pools: bytes copied by the incremental sync, full copies
// Copied pools: the guest's bytes into the GPU copy. The first sync copies the whole pool; later ones copy only the 64 KB blocks with pages the CPU wrote since the last
// sync (nvn_dirty's write-protect tracking: a block is protected again before it is copied, so a write during the copy is caught by the next sync). An 860 MB
// pool copied whole at every submission (Unicorn Overlord on a Legion Y700 2023) ran at a few frames a second
static void vk_pools_sync_(VkCommandBuffer cb);
void vk_pools_sync(VkCommandBuffer cb) { extern int g_prof_on; extern uint64_t g_prof_ns[8]; struct timespec a, b; if (g_prof_on) clock_gettime(CLOCK_MONOTONIC, &a);
    vk_pools_sync_(cb); if (g_prof_on) { clock_gettime(CLOCK_MONOTONIC, &b); g_prof_ns[2] += (uint64_t)((b.tv_sec - a.tv_sec) * 1000000000ll + (b.tv_nsec - a.tv_nsec)); } }
#if defined(DM_OHOS) && defined(__aarch64__)
#include <arm_neon.h>
static inline int page_equal(const uint8_t *a, const uint8_t *b, uint64_t n) {
    if (__builtin_expect((n & 63u) == 0, 1)) {
        uint64x2_t acc = vdupq_n_u64(0);
        for (uint64_t i = 0; i < n; i += 64) {
            uint64x2_t x0 = veorq_u64(vld1q_u64((const uint64_t *)(a + i)), vld1q_u64((const uint64_t *)(b + i)));
            uint64x2_t x1 = veorq_u64(vld1q_u64((const uint64_t *)(a + i + 16)), vld1q_u64((const uint64_t *)(b + i + 16)));
            uint64x2_t x2 = veorq_u64(vld1q_u64((const uint64_t *)(a + i + 32)), vld1q_u64((const uint64_t *)(b + i + 32)));
            uint64x2_t x3 = veorq_u64(vld1q_u64((const uint64_t *)(a + i + 48)), vld1q_u64((const uint64_t *)(b + i + 48)));
            acc = vorrq_u64(acc, vorrq_u64(vorrq_u64(x0, x1), vorrq_u64(x2, x3)));
            if (__builtin_expect((vgetq_lane_u64(acc, 0) | vgetq_lane_u64(acc, 1)) != 0, 0)) return 0;
        }
        return 1;
    }
    return memcmp(a, b, n) == 0;
}
#else
static inline int page_equal(const uint8_t *a, const uint8_t *b, uint64_t n) { return memcmp(a, b, n) == 0; }
#endif
static uint64_t g_sync_skip;
static uint64_t g_last_gw_fence;
static int dm_staged_sync_on(void) {
#if defined(DM_OHOS)
    // read at every submission (zdiag2): a DM_CTL "env" line switches the two paths while the game runs (the memcpy path waits for the GPU, the staged one does not)
    const char *e = getenv("DM_VK_STAGED_SYNC"); return !(e && !atoi(e));
#else
    return 0;
#endif
}
static void vk_pools_sync_(VkCommandBuffer cb) {
    int staged = cb != VK_NULL_HANDLE;
    int up_started = 0;
    enum { BLK = 64 << 10 };
    struct timespec st0, st1; clock_gettime(CLOCK_MONOTONIC, &st0);
    pthread_rwlock_rdlock(&g_pool_mu);
    // DM_VK_HOT, DM_VK_HOT_CMP, DM_VK_HOT_COOL: read at every sync (zdiag2), so DM_CTL "env" lines turn the hot pages, their content compare and their cooling off
    // and on while the game runs (the defaults are the ones there were)
    int use_cmp, cool_after, use_hot;
    { const char *e = getenv("DM_VK_HOT_CMP"); use_cmp = !(e && !atoi(e)); }
    { const char *e = getenv("DM_VK_HOT_COOL"); cool_after = e ? atoi(e) : 200; }
    { const char *e = getenv("DM_VK_HOT"); use_hot = !(e && !atoi(e)); }
    // DM_VK_PAGE_LOG=<address, hex> (live, zdiag2): what every sync decides for the 4 KB page holding that address
    uint64_t pg_log = 0; { const char *e = getenv("DM_VK_PAGE_LOG"); if (e && *e) pg_log = strtoull(e, NULL, 16); }
    for (int i = 0; i < g_npool; i++) {
        vkpool_t *p = POOL_AT(i); if (!p->shadow) continue;
        uint8_t *lo = (uint8_t *)(uintptr_t)p->lo; uint64_t size = p->hi - p->lo, st = nvn_dirty_now();
        if (!p->span && (p->span = nvn_dirty_span(lo, size))) p->synced = 0;   // tracked only now (nvnMemoryPoolInitialize registers the range after the pool): copied whole once more, protected
        if (!p->synced || !p->span) {   // untracked: every sync copies all of it, as before
            if (staged) {
                uint64_t wf = mtl_last_fence();
                if (wf > vk_fence_done()) {
                    pthread_rwlock_unlock(&g_pool_mu);
                    mtl_wait(wf, ~0ull);
                    pthread_rwlock_rdlock(&g_pool_mu);
                    // pool array could change during unlock: restart scan conservatively
                    i = -1; continue;
                }
            }
            if (p->span) nvn_dirty_protect(lo, size);
            memcpy(p->shadow, lo, size); g_sync_bytes += size; g_sync_full++; p->synced = 1; p->stamp0 = p->stamp = st;
            if (!p->coherent) { VkMappedMemoryRange mr = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, NULL, p->mem, 0, VK_WHOLE_SIZE}; vkFlushMappedMemoryRanges(V.dev, 1, &mr); }
            continue; }
        // judged against the sync before the last: a write whose fault took its generation before the last sync's stamp but stored it after that sync looked
        // at its block would otherwise never count (its page is writable from then on, and clean by every later stamp). A dirty block is copied twice
        enum { PG = 4096 };
        uint64_t nblk = (size + BLK - 1) / BLK, npg = (size + PG - 1) / PG;
        if (use_hot && !p->hot) {
            p->hot = calloc((size_t)npg, 1);
            p->hot_cnt = calloc((size_t)nblk, 1);
            p->hot_ref = calloc((size_t)npg, sizeof(uint8_t *));
        }
        p->sync_n++;
        VkMappedMemoryRange fl[64]; uint32_t nfl = 0; uint64_t rlo = 0, rhi = 0;
        for (uint64_t off = 0; off < size; off += BLK) {
            uint64_t n = size - off < BLK ? size - off : BLK;
            uint32_t bi = (uint32_t)(off / BLK);
            int blk_has_hot = use_hot && p->hot_cnt && p->hot_cnt[bi] != 0;
            uint64_t since = (p->cb_stamp && p->cb_stamp[bi] > p->stamp0) ? p->cb_stamp[bi] : p->stamp0;
            uint64_t plo = (uint64_t)(uintptr_t)lo;
            if (!blk_has_hot && !nvn_dirty_since_span(p->span, lo + off, n, since)) {
                if (pg_log >= plo + off && pg_log < plo + off + n) VKLOG("page log %#llx: sync %u: its block %u was not written since %llu and has no hot page: not looked at", (unsigned long long)pg_log, p->sync_n, bi, (unsigned long long)since);
                continue; }
            for (uint64_t pg = 0; pg < n; pg += PG) {
                uint64_t pn = n - pg < PG ? n - pg : PG;
                uint64_t po = off + pg;
                uint32_t pi = (uint32_t)(po / PG);
                int is_hot = use_hot && p->hot && p->hot[pi] >= 2;
                int in_pg = pg_log >= plo + po && pg_log < plo + po + pn;
                if (!is_hot && !nvn_dirty_since_span(p->span, lo + po, pn, since)) {
                    if (in_pg) VKLOG("page log %#llx: sync %u: not hot (%u), not written since %llu: skipped", (unsigned long long)pg_log, p->sync_n, p->hot ? p->hot[pi] : 0, (unsigned long long)since);
                    continue; }
                if (use_hot && p->hot && p->hot_cnt) {
                    if (is_hot) {
                        const uint8_t *ref = (p->hot_ref && p->hot_ref[pi]) ? p->hot_ref[pi] : (p->shadow + po);
                        int same = use_cmp && page_equal(ref, lo + po, pn);
                        if (same) {
                            g_sync_skip++;
                            if (cool_after > 0 && ++p->hot[pi] >= cool_after) {
                                p->hot[pi] = 1;
                                if (p->hot_cnt[bi]) p->hot_cnt[bi]--;
                                nvn_dirty_protect(lo + po, pn);
                            }
                            if (in_pg) VKLOG("page log %#llx: sync %u: hot %u, same as its reference: skipped%s", (unsigned long long)pg_log, p->sync_n, (unsigned)p->hot[pi], p->hot[pi] == 1 ? " (cooled and protected)" : "");
                            continue;
                        }
                        p->hot[pi] = 2;
                        if (p->hot_ref && p->hot_ref[pi]) memcpy(p->hot_ref[pi], lo + po, pn);
                        g_sync_hot++;
                    } else {
                        g_sync_dirty++;
                        if (++p->hot[pi] >= 2) {
                            p->hot_cnt[bi]++;
                            if (p->hot_ref) {
                                if (!p->hot_ref[pi]) p->hot_ref[pi] = malloc((size_t)pn);
                                if (p->hot_ref[pi]) memcpy(p->hot_ref[pi], lo + po, pn);
                            }
                        } else {
                            nvn_dirty_protect(lo + po, pn);
                        }
                    }
                } else {
                    g_sync_dirty++;
                    nvn_dirty_protect(lo + po, pn);
                }
                if (staged) {
                    if (!up_started) { cb = vk_upload_cmd(); vk_img_barrier_all(cb); up_started = 1; }
                    VkBuffer sb; VkDeviceSize so;
                    void *dst = vk_scratch(pn, 16, &sb, &so);
                    memcpy(dst, lo + po, pn);
                    VkBufferCopy cr = {so, po, pn};
                    vkCmdCopyBuffer(cb, sb, p->buf, 1, &cr);
                } else {
                    memcpy(p->shadow + po, lo + po, pn);
                }
                g_sync_bytes += pn;
                if (in_pg) VKLOG("page log %#llx: sync %u: copied (%s); hot now %u", (unsigned long long)pg_log, p->sync_n, staged ? "staged, through the upload buffer" : "memcpy into the shadow", p->hot ? (unsigned)p->hot[pi] : 0);
                if (!staged && !p->coherent) {
                    if (rhi && po == rhi) { rhi = po + pn; }
                    else {
                        if (rhi) { fl[nfl++] = vk_pool_mmr(p, rlo, rhi - rlo); if (nfl == 64) { vkFlushMappedMemoryRanges(V.dev, nfl, fl); nfl = 0; } }
                        rlo = po; rhi = po + pn;
                    }
                }
            }
        }
        if (!staged && !p->coherent) {
            if (rhi) fl[nfl++] = vk_pool_mmr(p, rlo, rhi - rlo);
            if (nfl) vkFlushMappedMemoryRanges(V.dev, nfl, fl);
        }
        p->stamp0 = p->stamp; p->stamp = st;
    }
    pthread_rwlock_unlock(&g_pool_mu);
    clock_gettime(CLOCK_MONOTONIC, &st1);
    g_sync_ns += (uint64_t)((st1.tv_sec - st0.tv_sec) * 1000000000ll + (st1.tv_nsec - st0.tv_nsec));
    static uint64_t n, last, last_c, last_ns, last_h, last_d, last_sk;
    if (++n % 100 == 0) {
        VKLOG("copied pools: %.1f MB synced in the last 100 submissions (%.2f MB each, %.2f ms/sub, hot=%llu dirty=%llu skip=%llu, %llu coalesced), %llu full copies so far; copy-back %.2f ms a submission, sub-begin wait %.2f ms",
              (g_sync_bytes - last) / 1048576.0, (g_sync_bytes - last) / 100.0 / 1048576.0,
              (g_sync_ns - last_ns) / 1e6 / 100.0,
              (unsigned long long)(g_sync_hot - last_h), (unsigned long long)(g_sync_dirty - last_d),
              (unsigned long long)(g_sync_skip - last_sk),
              (unsigned long long)(g_sub_coalesced - last_c),
              (unsigned long long)g_sync_full, g_cb_n ? g_cb_ns / 1e6 / (double)g_cb_n : 0.0, g_subwait_n ? g_subwait_ns / 1e6 / (double)g_subwait_n : 0.0);
        last = g_sync_bytes; last_c = g_sub_coalesced; last_ns = g_sync_ns; last_h = g_sync_hot; last_d = g_sync_dirty; last_sk = g_sync_skip;
    }
}
// Copied pools after a submission: what the GPU wrote, back into the guest's pages. A pool never synced yet is left alone (its copy holds nothing of the game's).
// A CPU-uncached pool (vk_pool_set_flags) takes back only the ranges the submission's GPU writes covered (sub_gpu_wrote):
// copying 860 MB back after every submission held Unicorn Overlord to a few frames a second
struct vksub; static void pools_copy_back(const struct vksub *s);

// ---------------- submission slots ----------------
#define NSLOT 6
#define MAIN_CBS 32   // (allocated as used: DM_VK_PASS_SPLIT cuts inside passes as well)
// GPU time: a timestamp at the start and end of each submission's main command buffer (one queue: their sum is the time the GPU was busy)
static VkQueryPool g_tsq; uint64_t g_gpu_ns;
// Timestamp counters (ReportCounter TIMESTAMP): each writes a GPU timestamp where it is in the command stream (CQ per slot), and at completion it gets the guest
// clock now less how long before the submission's end the GPU passed it. They used to all get the completion time of their submission: a game timing its GPU
// work between two counters read 0 when both were in one submission and the gap between completions (our CPU replay included) when not. Xenoblade Chronicles 3
// sizes its frame by that time (dynamic resolution): its main pass went between 960x544 and 776x440 every few frames while the camera turned; with GPU times
// the size holds steady
enum { CQ = 64 };
static VkQueryPool g_cq;
#define SCRATCH_BLOCK (8u << 20)
typedef struct { VkBuffer b; VkDeviceMemory m; uint8_t *p; VkDeviceSize size, used, alloc_size; } scratch_blk;
typedef struct { int kind; void *a; void *b; uint64_t sz; uint32_t mtype; } dfree_t;   // 0 buffer+memory, 1 image+memory, 2 view, 3 buffer view, 4 suballoc image
typedef struct { int kind; volatile uint32_t *val; uint32_t mode, v; uint64_t addr; uint32_t type; int q; } post_op;   // q: a timestamp counter's query in g_cq, or -1
struct vksub {
    VkCommandPool pool; VkCommandBuffer up, main; int up_used;
    VkCommandBuffer mains[MAIN_CBS]; int nmain_alloc, nmain_used, cb_err;
    VkCommandBuffer ups[MAIN_CBS]; int nup_alloc, nup_used; int nmain_sent;   // upload command buffers in order (one per part sent early), main buffers already submitted   // the submission's main command buffers in order (vk_cmd_split); main = the one being recorded
    uint64_t fence;   // the fence this slot last committed with (0 = never)
    int ncq;          // timestamp counter queries used in this submission (g_cq)
    scratch_blk *blk; int nblk, capblk;
    VkDescriptorPool *dp; int ndp, capdp, dp_cur;
    uint32_t dp_used[10], dp_sets; int dp_counted; int no_ts;   // what pool dp_cur has given out (vk_alloc_set)
    dfree_t *df; int ndf, capdf;
    post_op *post; int npost, cappost;
    struct { uint64_t lo, hi; } *gw; int ngw, capgw;   // exact GPU write ranges into pool memory in this submission (sub_gpu_wrote), for pools_copy_back: only overlapping/adjacent ranges merge so untouched gaps never clobber concurrent guest CPU writes
#if defined(DM_OHOS)
    VkDeviceSize ubd_ring_used;
#endif
};
static vksub_t g_slot[NSLOT]; static int g_cur = -1; uint64_t g_cmd_gen;   // g_cmd_gen: main command buffers begun (gfx_vk_exec.c bind cache)
static void pools_copy_back(const struct vksub *s) {
    if (!s->ngw) return;   // the submission wrote nothing the GPU could have changed: the guest's pages already hold the truth (the sync before it copied them out)
#if defined(DM_OHOS)
    static int cb_all = -1;
    if (cb_all < 0) { const char *e = getenv("DM_VK_CB_ALL"); cb_all = (e && atoi(e)) ? 1 : 0; }
#endif
    uint64_t copied_tot = 0, skipped_tot = 0;
    static int fl_log;
    pthread_rwlock_rdlock(&g_pool_mu);
    for (int i = 0; i < g_npool; i++) { vkpool_t *p = POOL_AT(i); if (!p->shadow || !p->synced) continue;
        int touched = 0;
        for (int k = 0; k < s->ngw && !touched; k++) if (s->gw[k].lo < p->hi && p->lo < s->gw[k].hi) touched = 1;
        if (!touched) continue;   // this submission wrote nothing here: copying the whole pool back would only move bytes that did not change (a 162 MB pool took seconds)
#if defined(DM_OHOS)
        // NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS (0x1) and VIRTUAL cannot be written by guest CPU, so skipping
        // copy-back avoids wasting bandwidth without risking vk_pools_sync clobbering GPU writes.
        // CPU_UNCACHED (0x2) CAN be written by guest CPU alongside GPU UpdateUniformBuffer/CopyBufferToBuffer
        // (e.g. Unity's dynamic UBO pools in Fire Emblem Engage): skipping copy-back lets the next CPU write in
        // the same 64 KB block overwrite GPU-written UBOs with stale zeros. Clean blocks are protected by cb_stamp.
        if (!cb_all && (p->flags & (NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS | NVN_MEMORY_POOL_FLAGS_VIRTUAL))) {
            for (int k = 0; k < s->ngw; k++) { uint64_t lo = s->gw[k].lo > p->lo ? s->gw[k].lo : p->lo, hi = s->gw[k].hi < p->hi ? s->gw[k].hi : p->hi; if (lo < hi) skipped_tot += hi - lo; }
            if (fl_log < 12) { fl_log++; VKLOG("copy-back: skip pool %#llx+%#llx flags=%#x (CPU_NO_ACCESS/VIRTUAL)", (unsigned long long)p->lo, (unsigned long long)(p->hi - p->lo), p->flags); }
            continue;
        }
#endif
        if (fl_log < 12) { fl_log++; VKLOG("copy-back: copy pool %#llx+%#llx flags=%#x", (unsigned long long)p->lo, (unsigned long long)(p->hi - p->lo), p->flags); }
        enum { CB_BLK = 64 << 10 };
        uint64_t psize = p->hi - p->lo;
        uint32_t nblks = (uint32_t)((psize + CB_BLK - 1) / CB_BLK);
        if (p->span && !p->cb_stamp) p->cb_stamp = calloc(nblks, sizeof(uint64_t));
        for (int k = 0; k < s->ngw; k++) { uint64_t lo = s->gw[k].lo > p->lo ? s->gw[k].lo : p->lo, hi = s->gw[k].hi < p->hi ? s->gw[k].hi : p->hi;
            if (lo < hi) {
                copied_tot += hi - lo;
                uint32_t b0 = (uint32_t)((lo - p->lo) / CB_BLK), b1 = (uint32_t)((hi - 1 - p->lo) / CB_BLK);
                uint8_t clean_bm[256];
                int track = p->span && p->cb_stamp && (b1 - b0 + 1) <= 256;
                if (track) {
                    for (uint32_t bi = b0; bi <= b1; bi++) {
                        uint64_t boff = (uint64_t)bi * CB_BLK, bn = psize - boff < CB_BLK ? psize - boff : CB_BLK;
                        uint64_t since = p->cb_stamp[bi] > p->stamp0 ? p->cb_stamp[bi] : p->stamp0;
                        clean_bm[bi - b0] = !nvn_dirty_since_span(p->span, (uint8_t *)(uintptr_t)(p->lo + boff), bn, since);
                    }
                }
                if (!p->coherent) {
                    VkMappedMemoryRange mr = vk_pool_mmr(p, lo - p->lo, hi - lo);
                    vkInvalidateMappedMemoryRanges(V.dev, 1, &mr);
                }
                dm_guest_write_prepare((void *)(uintptr_t)lo, hi - lo);
                memcpy((void *)(uintptr_t)lo, p->shadow + (lo - p->lo), hi - lo);
                if (p->hot_ref) {
                    uint64_t p0 = (lo - p->lo) / 4096, p1 = (hi - 1 - p->lo) / 4096;
                    for (uint64_t pi = p0; pi <= p1; pi++) {
                        if (!p->hot_ref[pi]) continue;
                        uint64_t po = p->lo + pi * 4096, pe = po + 4096;
                        if (pe > p->hi) pe = p->hi;
                        uint64_t a = po > lo ? po : lo, b = pe < hi ? pe : hi;
                        if (a < b) memcpy(p->hot_ref[pi] + (a - po), (const void *)(uintptr_t)a, b - a);
                    }
                }
                if (track) {
                    nvn_dirty_protect((void *)(uintptr_t)lo, hi - lo);
                    uint64_t now = nvn_dirty_now();
                    for (uint32_t bi = b0; bi <= b1; bi++) if (clean_bm[bi - b0]) p->cb_stamp[bi] = now;
                }
            } } }
    pthread_rwlock_unlock(&g_pool_mu);
    { static int n;
        if ((copied_tot > 0 && (n < 3 || copied_tot >= (16u << 20))) || (skipped_tot >= (16u << 20) && n < 3)) { n++; char b[400]; int o = 0;
        for (int k = 0; k < s->ngw; k++) { if (o < 300) o += snprintf(b + o, sizeof b - (size_t)o, " %#llx+%llu", (unsigned long long)s->gw[k].lo, (unsigned long long)(s->gw[k].hi - s->gw[k].lo)); }
        VKLOG("copy-back: %d GPU write ranges, %.1f MB copied (%.1f MB skipped):%s", s->ngw, copied_tot / 1048576.0, skipped_tot / 1048576.0, b); } }
}
static VkCommandBuffer g_slot_main_cb(void) { return g_slot[g_cur].main; }
// DM_VK_PASS_TIMES=1: a timestamp before and after every render pass (the replay's per-frame line then lists the passes that cost the most GPU time)
enum { PASSQ = 128 };   // passes timed per submission
static VkQueryPool g_pq; static int g_pq_on = -1;
typedef struct { uint32_t w, h, fmt, draws, fidx; } pass_meta;   // fidx: the pass's place in its frame (submissions are cut every DM_VK_CB_DRAWS draws)
enum { FPASSQ = 512 }; static int g_fpass;   // passes of the frame so far
void vk_pass_frame(void) { g_fpass = 0; }   // a present: the next pass is the frame's first
static pass_meta g_pmeta[NSLOT][PASSQ]; static int g_npass[NSLOT];
static double g_pacc[FPASSQ]; static uint32_t g_pcnt[FPASSQ]; static pass_meta g_plast[FPASSQ]; static int g_pmax;   // by the pass's place in its frame (the completion thread adds)
static int pass_times_on(void) { if (g_pq_on < 0) { const char *e = getenv("DM_VK_PASS_TIMES"); g_pq_on = e && atoi(e); } return g_pq_on && g_pq; }
void vk_pass_ts(int end, uint32_t w, uint32_t h, uint32_t fmt, uint32_t draws) {
    if (!pass_times_on() || g_cur < 0) return; int *n = &g_npass[g_cur]; if (*n >= PASSQ) return;
    vkCmdWriteTimestamp(g_slot_main_cb(), end ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g_pq, (uint32_t)(g_cur * PASSQ * 2 + *n * 2 + end));
    if (end) { g_pmeta[g_cur][*n] = (pass_meta){w, h, fmt, draws, (uint32_t)(g_fpass < FPASSQ - 1 ? g_fpass : FPASSQ - 1)}; (*n)++; g_fpass++; }
}
void vk_pass_report(void) {   // the most expensive passes since the last report, then the counters start again
    if (!pass_times_on()) return;
    static int idx[FPASSQ]; int m = g_pmax; for (int i = 0; i < m; i++) idx[i] = i;
    for (int i = 0; i < m; i++) for (int j = i + 1; j < m; j++) if (g_pcnt[idx[j]] && (!g_pcnt[idx[i]] || g_pacc[idx[j]] / g_pcnt[idx[j]] > g_pacc[idx[i]] / g_pcnt[idx[i]])) { int t = idx[i]; idx[i] = idx[j]; idx[j] = t; }
    double tot = 0; for (int i = 0; i < m; i++) if (g_pcnt[i]) tot += g_pacc[i] / g_pcnt[i];
    char b[1200]; int o = snprintf(b, sizeof b, "passes by GPU time (%d passes, %.2f ms in passes per frame):", m, tot);
    for (int i = 0; i < m && i < 10 && o < (int)sizeof b - 80; i++) { int k = idx[i]; if (!g_pcnt[k]) continue;
        o += snprintf(b + o, sizeof b - (size_t)o, " #%d %.2f ms (%ux%u fmt %u, %u draws over %u px wide);", k, g_pacc[k] / g_pcnt[k], g_plast[k].w, g_plast[k].h, g_plast[k].fmt, g_plast[k].draws & 0xffff, g_plast[k].draws >> 16); }
    { extern uint64_t g_nvn_discards[2]; static uint64_t pd0, pd1; o += snprintf(b + o, sizeof b - (size_t)o, " discards since: colour %llu, depth %llu", (unsigned long long)(g_nvn_discards[0] - pd0), (unsigned long long)(g_nvn_discards[1] - pd1)); pd0 = g_nvn_discards[0]; pd1 = g_nvn_discards[1]; }
    VKLOG("%s", b);
    memset(g_pacc, 0, sizeof g_pacc); memset(g_pcnt, 0, sizeof g_pcnt); g_pmax = 0;
}
// one submission at a time: the game's (hle_nvn.c holds its own lock around them) and the backend's own (texel readback, present)
static pthread_mutex_t g_sub_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_fence;   // fence of the last commit
static VkSemaphore g_timeline;   // submission f signals the value f (V.has_timeline), else g_fring[f % NFRING]
#define NFRING 16   // more than the submissions in flight (NSLOT: mtl_sub_begin's slot_recycle waits for the slot's last one)
static VkFence g_fring[NFRING];
static pthread_mutex_t g_done_mu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_done_cv = PTHREAD_COND_INITIALIZER;
static uint64_t g_done;
static void slots_init(void) {
    VkSemaphoreTypeCreateInfo ti = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, NULL, VK_SEMAPHORE_TYPE_TIMELINE, 0};
    VkSemaphoreCreateInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &ti};
    if (V.has_timeline) VKCHK(vkCreateSemaphore(V.dev, &si, NULL, &g_timeline));
    else for (int i = 0; i < NFRING; i++) { VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; VKCHK(vkCreateFence(V.dev, &fi, NULL, &g_fring[i])); }
    VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_TIMESTAMP, 2 * NSLOT};
    if (V.props.limits.timestampComputeAndGraphics && vkCreateQueryPool(V.dev, &qi, NULL, &g_tsq)) g_tsq = VK_NULL_HANDLE;
    VkQueryPoolCreateInfo cqi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_TIMESTAMP, NSLOT * CQ};
    if (!g_tsq || vkCreateQueryPool(V.dev, &cqi, NULL, &g_cq)) g_cq = VK_NULL_HANDLE;
    { const char *e = getenv("DM_VK_PASS_TIMES"); if (e && atoi(e)) { VkQueryPoolCreateInfo pq = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_TIMESTAMP, NSLOT * PASSQ * 2}; if (vkCreateQueryPool(V.dev, &pq, NULL, &g_pq)) g_pq = VK_NULL_HANDLE; } }
    for (int i = 0; i < NSLOT; i++) {
        // not TRANSIENT, and reset by command buffer (see slot_recycle)
        VkCommandPoolCreateInfo ci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, V.qf};
        VKCHK(vkCreateCommandPool(V.dev, &ci, NULL, &g_slot[i].pool));
        VkCommandBuffer cb[2]; VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, g_slot[i].pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 2};
        VKCHK(vkAllocateCommandBuffers(V.dev, &ai, cb)); g_slot[i].up = g_slot[i].ups[0] = cb[0]; g_slot[i].main = g_slot[i].mains[0] = cb[1]; g_slot[i].nmain_alloc = 1; g_slot[i].nup_alloc = 1;
    }
}
uint64_t vk_fence_done(void) { return __atomic_load_n(&g_done, __ATOMIC_ACQUIRE); }   // written under g_done_mu (for the waiters) with a release store
int mtl_wait(uint64_t fence, uint64_t timeout_ns);
// Without timeline semaphores only the completion thread waits on the ring's fences, in submission order (a fence tells nothing of the submissions before
// it); everyone else waits for the completion thread to pass the fence (g_done), so a fence is never waited on while the commit resets it for reuse
// DM_VK_POLLWAIT=1: read the timeline counter instead of blocking in vkWaitSemaphores. The Maleoon (Kirin) driver's blocking wait spins and returns seconds
// after the GPU has finished — measured on the OHOS port: every frame's NVN sync wait took 5.5 s for 1 ms of GPU work, with the completion thread at 100% of a
// core the whole time — while the counter itself is current. Only the timeline path can poll here: vkGetFenceStatus is not loaded (VK_DEV_FNS, gfx_vk.h).
static int vk_pollwait(void) { static int on = -1; if (on < 0) { const char *e = getenv("DM_VK_POLLWAIT"); on = e && atoi(e); } return on; }
static void wait_fence(uint64_t f) {
    if (!f) return;
    if (!V.has_timeline) { mtl_wait(f, ~0ull); return; }
    if (vk_pollwait()) {
        for (;;) {
            uint64_t v = 0;
            if (vkGetSemaphoreCounterValue(V.dev, g_timeline, &v) == VK_SUCCESS && v >= f) return;
            usleep(200);
        }
    }
    VkSemaphoreWaitInfo wi = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, NULL, 0, 1, &g_timeline, &f};
    vkWaitSemaphores(V.dev, &wi, UINT64_MAX);
}
// The slot's command buffers are reset on the completion thread once its submission is done (completion_main), not when the replay begins them again: an
// implicit reset at vkBeginCommandBuffer took 7% of Xenoblade Chronicles 3's replay thread at a submission's start and more at every part (its battles
// replay ~3,000 draws a frame on a thread that is the frame's limit). The slot is then taken only after the completion thread has passed it (mtl_wait, g_done)
// rather than as soon as the GPU has. DM_VK_X_NOPRERESET=1 (start-up): reset as they are begun
static int g_prereset = -1;
static uint64_t g_scratch_live, g_img_alloc_live, g_df_pending_live;
// On OHOS/Maleoon (hvgr), vkFreeMemory() does not reliably return device pages to the kernel's
// per-app GPU_OVER_LIMIT accounting (measured: 234 x 8 MB freed scratch blocks and 125+ evicted
// images stayed counted as ~4.2 GB in hvgr). Recycle both scratch blocks and large image
// VkDeviceMemory allocations across submissions instead of churning vkFreeMemory/vkAllocateMemory.
#if defined(DM_OHOS)
enum { SCRATCH_FREE_CAP = 8, BIGIMG_FREE_CAP = 32 };
static uint64_t g_bigimg_free_bytes;
#else
enum { SCRATCH_FREE_CAP = 64, BIGIMG_FREE_CAP = 128 };
#endif
static scratch_blk g_scratch_free[SCRATCH_FREE_CAP]; static int g_nscratch_free;
static pthread_mutex_t g_scratch_free_mu = PTHREAD_MUTEX_INITIALIZER;
typedef struct { VkDeviceMemory m; uint64_t size; uint32_t type; } bigimg_mem_t;
static bigimg_mem_t g_bigimg_free[BIGIMG_FREE_CAP]; static int g_nbigimg_free;
static int bigimg_recycle(VkDeviceMemory m, uint64_t sz, uint32_t type);
static void df_free_one(const dfree_t *d) {
    if (d->kind == 0) { vkDestroyBuffer(V.dev, (VkBuffer)d->a, NULL); if (d->b) vkFreeMemory(V.dev, (VkDeviceMemory)d->b, NULL); }
    else if (d->kind == 1) {
        vkDestroyImage(V.dev, (VkImage)d->a, NULL);
        if (d->b) {
            if (d->sz) __atomic_fetch_sub(&g_img_alloc_live, d->sz, __ATOMIC_RELAXED);
            if (!d->sz || !bigimg_recycle((VkDeviceMemory)d->b, d->sz, d->mtype))
                vkFreeMemory(V.dev, (VkDeviceMemory)d->b, NULL);
        }
    }
    else if (d->kind == 4) { void img_sub_free_(void *); vkDestroyImage(V.dev, (VkImage)d->a, NULL); img_sub_free_(d->b); }
    else if (d->kind == 2) vkDestroyImageView(V.dev, (VkImageView)d->a, NULL);
    else if (d->kind == 3) vkDestroyBufferView(V.dev, (VkBufferView)d->a, NULL);
    else if (d->kind == 5) vkDestroyDescriptorPool(V.dev, (VkDescriptorPool)d->a, NULL);
}
static pthread_mutex_t g_df_mu = PTHREAD_MUTEX_INITIALIZER;
static void df_drain_slot(vksub_t *s) {
    dfree_t stack_buf[64];
    dfree_t *arr = NULL;
    int n = 0;
    pthread_mutex_lock(&g_df_mu);
    if (g_cur < 0 || s != &g_slot[g_cur]) {
        n = s->ndf;
        if (n > 0) {
            arr = n <= 64 ? stack_buf : malloc((size_t)n * sizeof *arr);
            if (arr) { memcpy(arr, s->df, (size_t)n * sizeof *arr); s->ndf = 0; }
        }
    }
    pthread_mutex_unlock(&g_df_mu);
    if (arr) {
        for (int i = 0; i < n; i++) {
            df_free_one(&arr[i]);
            if (arr[i].sz) __atomic_fetch_sub(&g_df_pending_live, arr[i].sz, __ATOMIC_RELAXED);
        }
        if (arr != stack_buf) free(arr);
        return;
    }
    if (n > 0) {   // OOM fallback
        pthread_mutex_lock(&g_df_mu);
        for (int i = 0; i < s->ndf; i++) {
            df_free_one(&s->df[i]);
            if (s->df[i].sz) __atomic_fetch_sub(&g_df_pending_live, s->df[i].sz, __ATOMIC_RELAXED);
        }
        s->ndf = 0;
        pthread_mutex_unlock(&g_df_mu);
    }
}
static void slot_recycle(vksub_t *s) {   // the GPU has passed this slot's last submission: free what it held, rewind its allocators
    if (g_prereset < 0) { const char *e = getenv("DM_VK_X_NOPRERESET"); g_prereset = !(e && atoi(e)); }
    if (g_prereset) mtl_wait(s->fence, ~0ull); else wait_fence(s->fence);
    df_drain_slot(s);
    int keep = 0; VkDeviceSize kept = 0;
    for (int i = 0; i < s->nblk; i++) {
        scratch_blk *b = &s->blk[i];
        b->used = 0;
        if (kept + b->alloc_size <= (16u << 20)) {
            kept += b->alloc_size; s->blk[keep++] = *b;
        } else {
            int pooled = 0;
            if (b->alloc_size <= (16u << 20)) {
                pthread_mutex_lock(&g_scratch_free_mu);
                if (g_nscratch_free < SCRATCH_FREE_CAP) { g_scratch_free[g_nscratch_free++] = *b; pooled = 1; }
                pthread_mutex_unlock(&g_scratch_free_mu);
            }
            if (!pooled) {
                vkUnmapMemory(V.dev, b->m);
                vkDestroyBuffer(V.dev, b->b, NULL); vkFreeMemory(V.dev, b->m, NULL);
                __atomic_fetch_sub(&g_scratch_live, b->alloc_size, __ATOMIC_RELAXED);
            }
        }
    }
    s->nblk = keep;
    for (int i = 0; i < s->ndp; i++) vkResetDescriptorPool(V.dev, s->dp[i], 0);
    s->dp_cur = 0; s->dp_counted = -1;
#if defined(DM_OHOS)
    s->ubd_ring_used = 0;
#endif
    // The pool is not reset: each command buffer is reset as it is begun again (the pool allows it). A reset of the transient pool made Adreno's driver free the
    // command memory and map it again as the next submission grew (ioctl, mmap and munmap): in Xenoblade Chronicles 3's battles the submission's start took 21%
    // of the replay thread, now 9%, and frames went from about 42 to 38 ms
}
static vksub_t *cur(void) { if (g_cur < 0) die("[vk] no open submission"); return &g_slot[g_cur]; }
int vk_sub_open(void) { return g_cur >= 0; }
// A long submission is recorded into several command buffers, submitted together in order: Adreno's driver refuses a command buffer past some size at
// vkEndCommandBuffer (VK_ERROR_OUT_OF_HOST_MEMORY), which NEO's handheld frames reached at about the 712th draw. The caller has ended the render pass.
static void vk_cmd_split_(void);
void vk_cmd_split(void) { extern int g_prof_on; extern uint64_t g_prof_ns[8]; struct timespec a, b; if (g_prof_on) clock_gettime(CLOCK_MONOTONIC, &a);
    vk_cmd_split_(); if (g_prof_on) { clock_gettime(CLOCK_MONOTONIC, &b); g_prof_ns[6] += (uint64_t)((b.tv_sec - a.tv_sec) * 1000000000ll + (b.tv_nsec - a.tv_nsec)); } }
static void vk_cmd_split_(void) {
    vksub_t *s = cur(); if (s->nmain_used == MAIN_CBS || s->nup_used == MAIN_CBS) return;
    if (vkEndCommandBuffer(s->main) < 0) { s->cb_err = 1; static int n; if (n++ < 3) VKLOG("[RED] a part of a long submission was refused at its end (part %d)", s->nmain_used); }
    // what is recorded so far goes to the GPU now, as a submission of its own (with its uploads first): Adreno refuses a single submission past about
    // 700 draws (NEO's handheld frames: VK_ERROR_OUT_OF_HOST_MEMORY at vkEndCommandBuffer whatever the draws were, and in one command buffer or several)
    const char *se = getenv("DM_VK_SUBMIT_SPLIT"); int send = !(se && !atoi(se));   // on unless DM_VK_SUBMIT_SPLIT=0
    if (send && !s->cb_err) {
        VkCommandBuffer cbs[2]; uint32_t n = 0;
        if (s->up_used) { vk_img_barrier_all(s->up); if (vkEndCommandBuffer(s->up) < 0) s->cb_err = 1; cbs[n++] = s->up; }
        cbs[n++] = s->main;
        if (!s->cb_err) {
            VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, n, cbs, 0, NULL};
            pthread_mutex_lock(&g_vk_queue_mu); VkResult r = vkQueueSubmit(V.q, 1, &si, VK_NULL_HANDLE); pthread_mutex_unlock(&g_vk_queue_mu);
            if (r) { void vk_crumbs_report(void); vk_crumbs_report(); die("[vk] vkQueueSubmit (part): %d (device lost?)", r); }
            { static int n; if (n++ < 3) VKLOG("a long submission: part %d sent early", s->nmain_used); }
            s->nmain_sent = s->nmain_used;
            if (s->up_used) {   // the next part records its uploads into a fresh upload buffer
                if (s->nup_used == s->nup_alloc) { VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, s->pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
                    VKCHK(vkAllocateCommandBuffers(V.dev, &ai, &s->ups[s->nup_alloc])); s->nup_alloc++; }
                s->up = s->ups[s->nup_used++]; s->up_used = 0;
            }
        }
    }
    if (s->nmain_used == s->nmain_alloc) { VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, s->pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        VKCHK(vkAllocateCommandBuffers(V.dev, &ai, &s->mains[s->nmain_alloc])); s->nmain_alloc++; }
    s->main = s->mains[s->nmain_used++];
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT}; VKCHK(vkBeginCommandBuffer(s->main, &bi)); g_cmd_gen++;
}   // outside a submission nothing may be recorded (present, a pool finalized between frames)
VkCommandBuffer vk_cmd(void) { return cur()->main; }
int vk_cmd_parts_left(void) { vksub_t *s = cur(); return MAIN_CBS - (s->nmain_used > s->nup_used ? s->nmain_used : s->nup_used); }   // parts vk_cmd_split can still begin (gfx_vk_exec.c pass splits)
uint64_t g_up_gen;   // upload command buffers begun (gfx_vk_tex.c lin_copy: once per upload buffer)
VkCommandBuffer vk_upload_cmd(void) {
    vksub_t *s = cur();
    if (!s->up_used) { VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT}; VKCHK(vkBeginCommandBuffer(s->up, &bi)); s->up_used = 1; g_up_gen++; }
    return s->up;
}
void *vk_scratch(VkDeviceSize n, VkDeviceSize align, VkBuffer *buf, VkDeviceSize *off) {
    vksub_t *s = cur(); if (!align) align = 16;
    for (int i = 0; i < s->nblk; i++) {
        scratch_blk *b = &s->blk[i]; VkDeviceSize o = (b->used + align - 1) & ~(align - 1);
        if (o + n <= b->size) { b->used = o + n; *buf = b->b; *off = o; return b->p + o; }
    }
    if (s->nblk == s->capblk) { s->capblk = s->capblk ? 2 * s->capblk : 8; s->blk = realloc(s->blk, s->capblk * sizeof *s->blk); }
    {
        int found = -1;
        pthread_mutex_lock(&g_scratch_free_mu);
        for (int i = g_nscratch_free - 1; i >= 0; i--) {
            if (g_scratch_free[i].size >= n) { found = i; break; }
        }
        if (found >= 0) {
            scratch_blk reused = g_scratch_free[found];
            g_scratch_free[found] = g_scratch_free[--g_nscratch_free];
            pthread_mutex_unlock(&g_scratch_free_mu);
            reused.used = n;
            s->blk[s->nblk++] = reused;
            *buf = reused.b; *off = 0; return reused.p;
        }
        pthread_mutex_unlock(&g_scratch_free_mu);
    }
    scratch_blk *b = &s->blk[s->nblk++]; memset(b, 0, sizeof *b);
    static VkDeviceSize blk = 0; if (!blk) { const char *e = getenv("DM_VK_SCRATCH_MB"); blk = e && atoi(e) > 0 ? (VkDeviceSize)atoi(e) << 20 : SCRATCH_BLOCK; }
    b->size = n > blk ? (n + 0xffff) & ~0xffffull : blk;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, b->size, POOL_USAGE, VK_SHARING_MODE_EXCLUSIVE};
    VKCHK(vkCreateBuffer(V.dev, &bi, NULL, &b->b));
    VkMemoryRequirements req; vkGetBufferMemoryRequirements(V.dev, b->b, &req);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size, vk_mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0)};
    VKCHK(vkAllocateMemory(V.dev, &ai, NULL, &b->m)); VKCHK(vkBindBufferMemory(V.dev, b->b, b->m, 0));
    b->alloc_size = req.size;
    __atomic_fetch_add(&g_scratch_live, req.size, __ATOMIC_RELAXED);
    void *m; VKCHK(vkMapMemory(V.dev, b->m, 0, VK_WHOLE_SIZE, 0, &m)); b->p = m;
    b->used = n; *buf = b->b; *off = 0; return b->p;
}
static uint64_t g_vk_destroy_gen = 1;
uint64_t vk_destroy_gen(void) { return __atomic_load_n(&g_vk_destroy_gen, __ATOMIC_ACQUIRE); }
static void df_add(int kind, void *a, void *b, uint64_t sz, uint32_t mtype) {
    if (kind >= 0 && kind <= 4) __atomic_fetch_add(&g_vk_destroy_gen, 1, __ATOMIC_RELEASE);
    dfree_t item = {kind, a, b, sz, mtype};
    pthread_mutex_lock(&g_df_mu);
    int ci = g_cur;
    if (ci >= 0) {
        vksub_t *s = &g_slot[ci];
        if (s->ndf == s->capdf) {
            int nc = s->capdf ? 2 * s->capdf : 64;
            dfree_t *nd = realloc(s->df, (size_t)nc * sizeof *nd);
            if (nd) { s->df = nd; s->capdf = nc; }
        }
        if (s->df && s->ndf < s->capdf) {
            s->df[s->ndf++] = item;
            if (sz) __atomic_fetch_add(&g_df_pending_live, sz, __ATOMIC_RELAXED);
            pthread_mutex_unlock(&g_df_mu);
            return;
        }
    }
    uint64_t f = g_fence;
    pthread_mutex_unlock(&g_df_mu);
    wait_fence(f);
    df_free_one(&item);
}
// Image memory. Small images share blocks: each allocation the driver makes is a mapping of the process (Adreno maps them all), and a game with thousands of textures
// ran towards the kernel's per-process mapping limit (Xenoblade Chronicles 3: about 9,400 driver mappings in its first area, 2,216 of them 172 KB). Images up to
// IMG_SLOT_MAX take a slot of a block (64 slots, 2 MB to IMG_BLOCK bytes), in size classes 2^(k/2) x 4 KB apart (a slot is at most 41% larger than the image); larger ones, or
// ones that need more than 4 KB alignment, get memory of their own
enum { IMG_CLASSES = 18, IMG_BLOCK = 32 << 20 };
#define IMG_SLOT_MAX ((VkDeviceSize)2 << 20)
typedef struct imgblk { VkDeviceMemory m; uint32_t type, cls, nslot, nfree; uint64_t bits[128]; struct imgblk *next; } imgblk;   // bits: 1 = slot free
typedef struct { imgblk *b; uint32_t slot; } imgsub;
static imgblk *g_imgblk[IMG_CLASSES]; static pthread_mutex_t g_imgblk_mu = PTHREAD_MUTEX_INITIALIZER;
static int bigimg_recycle(VkDeviceMemory m, uint64_t sz, uint32_t type) {
#if defined(DM_OHOS)
    pthread_mutex_lock(&g_imgblk_mu);
    if (g_nbigimg_free < BIGIMG_FREE_CAP && g_bigimg_free_bytes + sz <= (64ull << 20)) {
        g_bigimg_free[g_nbigimg_free++] = (bigimg_mem_t){m, sz, type};
        g_bigimg_free_bytes += sz;
        pthread_mutex_unlock(&g_imgblk_mu);
        return 1;
    }
    pthread_mutex_unlock(&g_imgblk_mu);
#else
    (void)m; (void)sz; (void)type;
#endif
    return 0;
}
static VkDeviceSize img_class_size(int c) { return (c & 1 ? 6144ull : 4096ull) << (c >> 1); }   // 4K, 6K, 8K, 12K, 16K, 24K, ... 2M
VkDeviceMemory vk_image_memory(const VkMemoryRequirements *req, uint32_t type, VkDeviceSize *off, void **sub, uint64_t *alloc_out) {
    *off = 0; *sub = NULL; if (alloc_out) *alloc_out = req->size;
    int c = 0; while (c < IMG_CLASSES && img_class_size(c) < req->size) c++;
    if (c == IMG_CLASSES || req->size > IMG_SLOT_MAX || req->alignment > 4096) {   // memory of its own
#if defined(DM_OHOS)
        pthread_mutex_lock(&g_imgblk_mu);
        int best = -1; uint64_t best_sz = UINT64_MAX;
        uint64_t max_sz = req->size + (req->size >> 2) + (4ull << 20);
        for (int i = 0; i < g_nbigimg_free; i++) {
            if (g_bigimg_free[i].type == type && g_bigimg_free[i].size >= req->size &&
                g_bigimg_free[i].size <= max_sz && g_bigimg_free[i].size < best_sz) {
                best = i; best_sz = g_bigimg_free[i].size;
            }
        }
        if (best >= 0) {
            bigimg_mem_t reused = g_bigimg_free[best];
            g_bigimg_free[best] = g_bigimg_free[--g_nbigimg_free];
            g_bigimg_free_bytes = g_bigimg_free_bytes > reused.size ? g_bigimg_free_bytes - reused.size : 0;
            pthread_mutex_unlock(&g_imgblk_mu);
            if (alloc_out) *alloc_out = reused.size;
            __atomic_fetch_add(&g_img_alloc_live, reused.size, __ATOMIC_RELAXED);
            return reused.m;
        }
        pthread_mutex_unlock(&g_imgblk_mu);
#endif
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req->size, type}; VkDeviceMemory m;
        if (vkAllocateMemory(V.dev, &ai, NULL, &m)) return VK_NULL_HANDLE;
        __atomic_fetch_add(&g_img_alloc_live, req->size, __ATOMIC_RELAXED);
        return m;
    }
    pthread_mutex_lock(&g_imgblk_mu);
    imgblk *b = g_imgblk[c]; while (b && (b->type != type || !b->nfree)) b = b->next;
    if (!b) {
#if defined(DM_OHOS)
        b = calloc(1, sizeof *b); b->type = type; b->cls = (uint32_t)c; VkDeviceSize bs = img_class_size(c) * 16; if (bs < (1 << 20)) bs = 1 << 20; if (bs > (8 << 20)) bs = 8 << 20; b->nslot = (uint32_t)(bs / img_class_size(c));   // tighter blocks on OHOS to avoid GL fragmentation
#else
        b = calloc(1, sizeof *b); b->type = type; b->cls = (uint32_t)c; VkDeviceSize bs = img_class_size(c) * 64; if (bs < (2 << 20)) bs = 2 << 20; if (bs > IMG_BLOCK) bs = IMG_BLOCK; b->nslot = (uint32_t)(bs / img_class_size(c));   // 64 slots, 2 MB to 32 MB
#endif
        VkDeviceSize alloc_sz = (VkDeviceSize)b->nslot * img_class_size(c);
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, alloc_sz, type};
        if (vkAllocateMemory(V.dev, &ai, NULL, &b->m)) { pthread_mutex_unlock(&g_imgblk_mu); free(b); return VK_NULL_HANDLE; }
        __atomic_fetch_add(&g_img_alloc_live, alloc_sz, __ATOMIC_RELAXED);
        for (uint32_t i = 0; i < b->nslot; i++) b->bits[i >> 6] |= 1ull << (i & 63);
        b->nfree = b->nslot; b->next = g_imgblk[c]; g_imgblk[c] = b;
    }
    uint32_t i = 0; while (!b->bits[i >> 6]) i += 64; i += (uint32_t)__builtin_ctzll(b->bits[i >> 6]);
    b->bits[i >> 6] &= ~(1ull << (i & 63)); b->nfree--;
    pthread_mutex_unlock(&g_imgblk_mu);
    imgsub *s = malloc(sizeof *s); s->b = b; s->slot = i; *sub = s; *off = (VkDeviceSize)i * img_class_size(c);
    return b->m;
}
static void img_sub_free(imgsub *s) {   // the slot is free again; free empty blocks when every slot is returned
    pthread_mutex_lock(&g_imgblk_mu);
    imgblk *b = s->b;
    b->bits[s->slot >> 6] |= 1ull << (s->slot & 63); b->nfree++;
    if (b->nfree == b->nslot) {
        imgblk **pp = &g_imgblk[b->cls];
        while (*pp && *pp != b) pp = &(*pp)->next;
        if (*pp == b) *pp = b->next;
        VkDeviceMemory m = b->m;
        VkDeviceSize alloc_sz = (VkDeviceSize)b->nslot * img_class_size((int)b->cls);
        free(b);
        pthread_mutex_unlock(&g_imgblk_mu);
        vkFreeMemory(V.dev, m, NULL);
        __atomic_fetch_sub(&g_img_alloc_live, alloc_sz, __ATOMIC_RELAXED);
    } else {
        pthread_mutex_unlock(&g_imgblk_mu);
    }
    free(s);
}
void vk_mem_stats(uint64_t *pool_mb, uint64_t *img_mb, uint64_t *scratch_mb) {
    *pool_mb = __atomic_load_n(&g_cp_live, __ATOMIC_RELAXED) >> 20;
    *img_mb = __atomic_load_n(&g_img_alloc_live, __ATOMIC_RELAXED) >> 20;
    *scratch_mb = __atomic_load_n(&g_scratch_live, __ATOMIC_RELAXED) >> 20;
}
uint64_t vk_df_pending_mb(void) { return __atomic_load_n(&g_df_pending_live, __ATOMIC_RELAXED) >> 20; }
void vk_drain_retired_slots(void) {
    int locked = 0;
    if (g_cur < 0) { pthread_mutex_lock(&g_sub_lock); locked = 1; }
    uint64_t done = vk_fence_done();
    for (int k = 0; k < NSLOT; k++) {
        if (k == g_cur) continue;
        vksub_t *s = &g_slot[k];
        if (s->ndf && s->fence && s->fence <= done) df_drain_slot(s);
    }
    if (locked) pthread_mutex_unlock(&g_sub_lock);
}
void vk_defer_free_buffer(VkBuffer b, VkDeviceMemory m) { df_add(0, (void *)b, (void *)m, 0, 0); }
void vk_defer_free_image_sub(VkImage i, void *sub) { df_add(4, (void *)i, sub, 0, 0); }
void img_sub_free_(void *s) { img_sub_free((imgsub *)s); }
void vk_defer_free_image(VkImage i, VkDeviceMemory m) { df_add(1, (void *)i, (void *)m, 0, 0); }
void vk_defer_free_image_sz(VkImage i, VkDeviceMemory m, uint64_t alloc_size, uint32_t mem_type) { df_add(1, (void *)i, (void *)m, alloc_size, mem_type); }
void vk_defer_free_view(VkImageView v) { df_add(2, (void *)v, NULL, 0, 0); }
// Dedicated 8 MB synchronous staging uploader for large 2D texture levels on OHOS: avoids allocating
// hundreds of 8 MB vk_scratch blocks simultaneously inside a single loading submission (measured:
// 226 x 8 MB = 1.8 GB in Fast Fusion's race-entry load, triggering hvgr GPU_OVER_LIMIT).
int vk_upload_sync_2d(vkimg_t *im, const void *src, size_t row_bytes, uint32_t w, uint32_t h, uint32_t bh, uint32_t by, VkImageAspectFlags asp, uint32_t lv, uint32_t ly) {
    enum { UP_CHUNK = 8u << 20 };
    if (!row_bytes || row_bytes > UP_CHUNK) return 0;
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    static VkCommandPool pool; static VkCommandBuffer cb; static VkFence fence;
    static VkBuffer buf; static VkDeviceMemory mem; static uint8_t *ptr;
    static int init_done;
    pthread_mutex_lock(&mu);
    if (!init_done) {
        init_done = 1;
        VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, V.qf};
        if (vkCreateCommandPool(V.dev, &pci, NULL, &pool) == VK_SUCCESS) {
            VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
            VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, 0};
            VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, UP_CHUNK, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_SHARING_MODE_EXCLUSIVE};
            if (vkAllocateCommandBuffers(V.dev, &cai, &cb) == VK_SUCCESS &&
                vkCreateFence(V.dev, &fci, NULL, &fence) == VK_SUCCESS &&
                vkCreateBuffer(V.dev, &bci, NULL, &buf) == VK_SUCCESS) {
                VkMemoryRequirements req; vkGetBufferMemoryRequirements(V.dev, buf, &req);
                VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size,
                    vk_mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0)};
                void *m = NULL;
                if (vkAllocateMemory(V.dev, &mai, NULL, &mem) == VK_SUCCESS &&
                    vkBindBufferMemory(V.dev, buf, mem, 0) == VK_SUCCESS &&
                    vkMapMemory(V.dev, mem, 0, VK_WHOLE_SIZE, 0, &m) == VK_SUCCESS) {
                    ptr = (uint8_t *)m;
                }
            }
        }
    }
    if (!ptr) { pthread_mutex_unlock(&mu); return 0; }
    uint32_t max_rows = (uint32_t)(UP_CHUNK / row_bytes); if (!max_rows) max_rows = 1;
    const uint8_t *base = (const uint8_t *)src;
    for (uint32_t yb = 0; yb < by; yb += max_rows) {
        uint32_t cby = by - yb < max_rows ? by - yb : max_rows;
        uint32_t y0 = yb * bh;
        uint32_t ch = y0 + cby * bh <= h ? cby * bh : h - y0;
        size_t cbytes = (size_t)cby * row_bytes;
        memcpy(ptr, base + (size_t)yb * row_bytes, cbytes);
        VKCHK(vkResetCommandBuffer(cb, 0));
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        VKCHK(vkBeginCommandBuffer(cb, &bi));
        if (im->layout != VK_IMAGE_LAYOUT_GENERAL) vk_tex_prepare(cb, im);
        VkBufferImageCopy r = {0, 0, 0, {asp, lv, ly, 1}, {0, (int32_t)y0, 0}, {w, ch, 1}};
        vkCmdCopyBufferToImage(cb, buf, im->img, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
        vk_img_barrier_all(cb);
        VKCHK(vkEndCommandBuffer(cb));
        VKCHK(vkResetFences(V.dev, 1, &fence));
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
        pthread_mutex_lock(&g_vk_queue_mu);
        VkResult sr = vkQueueSubmit(V.q, 1, &si, fence);
        pthread_mutex_unlock(&g_vk_queue_mu);
        if (sr != VK_SUCCESS) { pthread_mutex_unlock(&mu); die("[vk] vk_upload_sync_2d submit: %d", sr); }
        VKCHK(vkWaitForFences(V.dev, 1, &fence, VK_TRUE, UINT64_MAX));
    }
    pthread_mutex_unlock(&mu);
    return 1;
}
// Descriptor pools: the allocator counts what each set takes and moves to a new pool before any count runs out. Adreno's driver does not refuse an
// allocation past a pool's sizes: it succeeds and the submission then fails as a whole at vkEndCommandBuffer (VK_ERROR_OUT_OF_HOST_MEMORY; NEO's
// handheld frames with 32-slot texture arrays crossed the old 8192 combined-sampler limit at about the 712th draw)
enum { DP_SETS = 4096 };
#if defined(DM_OHOS)
static const uint32_t DP_CAP[10] = {[VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC] = 16384, [VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC] = 8192,
    [VK_DESCRIPTOR_TYPE_SAMPLER] = 32768, [VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER] = 65536, [VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE] = 262144,
    [VK_DESCRIPTOR_TYPE_STORAGE_IMAGE] = 16384, [VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER] = 4096, [VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER] = 2048,
    [VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER] = 32768, [VK_DESCRIPTOR_TYPE_STORAGE_BUFFER] = 4096};
#else
static const uint32_t DP_CAP[10] = {[VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC] = 16384, [VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC] = 8192,
    [VK_DESCRIPTOR_TYPE_SAMPLER] = 8192, [VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER] = 65536, [VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE] = 65536,
    [VK_DESCRIPTOR_TYPE_STORAGE_IMAGE] = 2048, [VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER] = 4096, [VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER] = 2048,
    [VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER] = 32768, [VK_DESCRIPTOR_TYPE_STORAGE_BUFFER] = 4096};
#endif
static nvn_hmap g_dsl_need = {.klen = sizeof(VkDescriptorSetLayout)}; static pthread_mutex_t g_dsl_mu = PTHREAD_MUTEX_INITIALIZER;
void vk_dsl_register(VkDescriptorSetLayout l, const VkDescriptorSetLayoutBinding *b, uint32_t n) {   // what one set of this layout takes, by type
    uint32_t *need = calloc(10, sizeof *need);
    for (uint32_t i = 0; i < n; i++) if ((uint32_t)b[i].descriptorType < 10) need[b[i].descriptorType] += b[i].descriptorCount;
    pthread_mutex_lock(&g_dsl_mu); nvn_hm_put(&g_dsl_need, &l, need); pthread_mutex_unlock(&g_dsl_mu);
}
VkDescriptorSet vk_alloc_set(VkDescriptorSetLayout l) {
    vksub_t *s = cur();
    pthread_mutex_lock(&g_dsl_mu); const uint32_t *need = nvn_hm_get(&g_dsl_need, &l); pthread_mutex_unlock(&g_dsl_mu);
    for (;;) {
        if (s->dp_cur == s->ndp) {
            VkDescriptorPoolSize sz[10]; uint32_t nz = 0;
            for (int t = 0; t < 10; t++) {
                uint32_t cap = DP_CAP[t];
                if (need && need[t] > cap) cap = need[t] * 2;
                if (cap) sz[nz++] = (VkDescriptorPoolSize){(VkDescriptorType)t, cap};
            }
            VkDescriptorPoolCreateInfo pi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, DP_SETS, nz, sz};
            if (s->ndp == s->capdp) { s->capdp = s->capdp ? 2 * s->capdp : 4; s->dp = realloc(s->dp, s->capdp * sizeof *s->dp); }
            VKCHK(vkCreateDescriptorPool(V.dev, &pi, NULL, &s->dp[s->ndp++]));
        }
        if (s->dp_cur != s->dp_counted) { memset(s->dp_used, 0, sizeof s->dp_used); s->dp_sets = 0; s->dp_counted = s->dp_cur; }
        int fits = s->dp_sets < DP_SETS;
        if (need) for (int t = 0; t < 10 && fits; t++) {
            uint32_t lim = need[t] > DP_CAP[t] ? need[t] * 2 : DP_CAP[t];
            if (need[t] && s->dp_used[t] + need[t] > lim) fits = 0;
        }
        if (!fits) { s->dp_cur++; continue; }
        VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, s->dp[s->dp_cur], 1, &l};
        VkDescriptorSet set; VkResult r = vkAllocateDescriptorSets(V.dev, &ai, &set);
        if (r == VK_SUCCESS) { s->dp_sets++; if (need) for (int t = 0; t < 10; t++) s->dp_used[t] += need[t]; return set; }
        if (r != VK_ERROR_OUT_OF_POOL_MEMORY && r != VK_ERROR_FRAGMENTED_POOL) die("[vk] vkAllocateDescriptorSets: %d", r);
        s->dp_cur++;
    }
}
#if defined(DM_OHOS)
// Persistent descriptor pools for split bindless pool sets (cached across submissions/frames while g_tex_gen is steady).
typedef struct { VkDescriptorPool dp; uint32_t used[10], cap[10], sets; } pdp_t;
static pdp_t *g_pdp; static int g_npdp, g_cappdp;
static pthread_mutex_t g_pdp_mu = PTHREAD_MUTEX_INITIALIZER;
VkDescriptorSet vk_alloc_persist_set(VkDescriptorSetLayout l, VkDescriptorPool *dp_out) {
    pthread_mutex_lock(&g_dsl_mu); const uint32_t *need = nvn_hm_get(&g_dsl_need, &l); pthread_mutex_unlock(&g_dsl_mu);
    pthread_mutex_lock(&g_pdp_mu);
    for (int i = 0; i < g_npdp; i++) {
        pdp_t *p = &g_pdp[i];
        if (p->sets >= 256) continue;
        int fits = 1;
        if (need) for (int t = 0; t < 10 && fits; t++) if (need[t] && p->used[t] + need[t] > p->cap[t]) fits = 0;
        if (!fits) continue;
        VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, p->dp, 1, &l};
        VkDescriptorSet set = VK_NULL_HANDLE;
        VkResult r = vkAllocateDescriptorSets(V.dev, &ai, &set);
        if (r == VK_SUCCESS) {
            p->sets++;
            if (need) for (int t = 0; t < 10; t++) p->used[t] += need[t];
            if (dp_out) *dp_out = p->dp;
            pthread_mutex_unlock(&g_pdp_mu);
            return set;
        }
        if (r != VK_ERROR_OUT_OF_POOL_MEMORY && r != VK_ERROR_FRAGMENTED_POOL) { pthread_mutex_unlock(&g_pdp_mu); die("[vk] vk_alloc_persist_set: %d", r); }
    }
    static const uint32_t PCAP[10] = {
        [VK_DESCRIPTOR_TYPE_SAMPLER] = 32768, [VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE] = 262144,
        [VK_DESCRIPTOR_TYPE_STORAGE_IMAGE] = 32768, [VK_DESCRIPTOR_TYPE_STORAGE_BUFFER] = 256
    };
    pdp_t np = {0};
    VkDescriptorPoolSize sz[10]; uint32_t nz = 0;
    for (int t = 0; t < 10; t++) {
        uint32_t c = PCAP[t];
        if (need && need[t] * 4 > c) c = need[t] * 4;
        np.cap[t] = c;
        if (c) sz[nz++] = (VkDescriptorPoolSize){(VkDescriptorType)t, c};
    }
    VkDescriptorPoolCreateInfo pi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT, 256, nz, sz};
    VKCHK(vkCreateDescriptorPool(V.dev, &pi, NULL, &np.dp));
    if (g_npdp == g_cappdp) { g_cappdp = g_cappdp ? g_cappdp * 2 : 4; g_pdp = realloc(g_pdp, (size_t)g_cappdp * sizeof *g_pdp); }
    g_pdp[g_npdp] = np;
    pdp_t *p = &g_pdp[g_npdp++];
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, p->dp, 1, &l};
    VkDescriptorSet set = VK_NULL_HANDLE;
    VKCHK(vkAllocateDescriptorSets(V.dev, &ai, &set));
    p->sets++;
    if (need) for (int t = 0; t < 10; t++) p->used[t] += need[t];
    if (dp_out) *dp_out = p->dp;
    pthread_mutex_unlock(&g_pdp_mu);
    return set;
}
void vk_free_persist_set(VkDescriptorPool dp, VkDescriptorSet set, VkDescriptorSetLayout l) {
    if (!dp || !set) return;
    pthread_mutex_lock(&g_dsl_mu); const uint32_t *need = nvn_hm_get(&g_dsl_need, &l); pthread_mutex_unlock(&g_dsl_mu);
    pthread_mutex_lock(&g_pdp_mu);
    vkFreeDescriptorSets(V.dev, dp, 1, &set);
    for (int i = 0; i < g_npdp; i++) {
        if (g_pdp[i].dp != dp) continue;
        if (g_pdp[i].sets > 0) g_pdp[i].sets--;
        if (need) for (int t = 0; t < 10; t++) g_pdp[i].used[t] = g_pdp[i].used[t] > need[t] ? g_pdp[i].used[t] - need[t] : 0;
        break;
    }
    pthread_mutex_unlock(&g_pdp_mu);
}
// Cross-frame persistent descriptor set pools for graphics stages (replay thread only).
// Invalidated and deferred-destroyed whenever any GPU resource is deferred-freed (vk_destroy_gen changes)
// or total cached sets exceed the cap, so cached sets never reference destroyed views/buffers.
enum { PFDP_MAX = 16, PFDP_SETS_PER_POOL = 2048, PFDP_TOTAL_CAP = 12288 };
static struct { VkDescriptorPool dp; uint32_t used[10], cap[10], sets; } g_pfdp[PFDP_MAX];
static int g_npfdp;
static uint32_t g_pf_total_sets;
static uint64_t g_pf_gen = 1, g_pf_seen_dgen = 0;
uint64_t vk_pframe_set_gen(void) { return g_pf_gen; }
void vk_pframe_set_check(void) {
    uint64_t dg = vk_destroy_gen();
    if (!g_pf_seen_dgen) { g_pf_seen_dgen = dg; return; }
    if (dg == g_pf_seen_dgen && g_pf_total_sets < PFDP_TOTAL_CAP) return;
    for (int i = 0; i < g_npfdp; i++) df_add(5, (void *)g_pfdp[i].dp, NULL, 0, 0);
    g_npfdp = 0; g_pf_total_sets = 0; g_pf_seen_dgen = dg; g_pf_gen++;
}
VkDescriptorSet vk_pframe_set_alloc(VkDescriptorSetLayout l, uint64_t *gen_out) {
    pthread_mutex_lock(&g_dsl_mu); const uint32_t *need = nvn_hm_get(&g_dsl_need, &l); pthread_mutex_unlock(&g_dsl_mu);
    for (int i = g_npfdp - 1; i >= 0; i--) {
        if (g_pfdp[i].sets >= PFDP_SETS_PER_POOL) continue;
        int fits = 1;
        if (need) for (int t = 0; t < 10 && fits; t++) if (need[t] && g_pfdp[i].used[t] + need[t] > g_pfdp[i].cap[t]) fits = 0;
        if (!fits) continue;
        VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, g_pfdp[i].dp, 1, &l};
        VkDescriptorSet set = VK_NULL_HANDLE;
        VkResult r = vkAllocateDescriptorSets(V.dev, &ai, &set);
        if (r == VK_SUCCESS) {
            g_pfdp[i].sets++; g_pf_total_sets++;
            if (need) for (int t = 0; t < 10; t++) g_pfdp[i].used[t] += need[t];
            if (gen_out) *gen_out = g_pf_gen;
            return set;
        }
        if (r != VK_ERROR_OUT_OF_POOL_MEMORY && r != VK_ERROR_FRAGMENTED_POOL) return VK_NULL_HANDLE;
    }
    if (g_npfdp >= PFDP_MAX) return VK_NULL_HANDLE;
    VkDescriptorPoolSize sz[10]; uint32_t nz = 0;
    uint32_t cap[10];
    for (int t = 0; t < 10; t++) {
        uint32_t c = DP_CAP[t];
        if (need && need[t] > c) c = need[t] * 2;
        cap[t] = c;
        if (c) sz[nz++] = (VkDescriptorPoolSize){(VkDescriptorType)t, c};
    }
    VkDescriptorPoolCreateInfo pi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, PFDP_SETS_PER_POOL, nz, sz};
    VkDescriptorPool dp = VK_NULL_HANDLE;
    if (vkCreateDescriptorPool(V.dev, &pi, NULL, &dp) != VK_SUCCESS) return VK_NULL_HANDLE;
    int idx = g_npfdp++;
    memset(&g_pfdp[idx], 0, sizeof g_pfdp[idx]);
    g_pfdp[idx].dp = dp;
    memcpy(g_pfdp[idx].cap, cap, sizeof cap);
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, dp, 1, &l};
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(V.dev, &ai, &set) != VK_SUCCESS) return VK_NULL_HANDLE;
    g_pfdp[idx].sets++; g_pf_total_sets++;
    if (need) for (int t = 0; t < 10; t++) g_pfdp[idx].used[t] += need[t];
    if (gen_out) *gen_out = g_pf_gen;
    return set;
}
#endif

// ---------------- submissions: begin, CPU-visible effects, commit ----------------
static void post(post_op o) { vksub_t *s = cur(); if (s->npost == s->cappost) { s->cappost = s->cappost ? 2 * s->cappost : 64; s->post = realloc(s->post, s->cappost * sizeof *s->post); } s->post[s->npost++] = o; }
void mtl_init(void) { vk_init(); }
void mtl_sub_begin(void) {
#if defined(DM_OHOS)
    { static int pinned; if (!pinned) { pinned = 1; extern void dm_perf_pin_fast(const char *); dm_perf_pin_fast("vk-replay"); } }
#endif
    vk_init();
    pthread_mutex_lock(&g_sub_lock);
    // the next slot of the ring (g_cur is -1 between submissions, so it cannot say where the ring is: every submission took slot 0 and waited in slot_recycle
    // for the one before to finish on the GPU, which kept the replay of a frame from overlapping the GPU work of the last)
    static int next; int idx = next; next = (next + 1) % NSLOT; vksub_t *s = &g_slot[idx];
    slot_recycle(s);
    pthread_mutex_lock(&g_df_mu); g_cur = idx; pthread_mutex_unlock(&g_df_mu);
    s->npost = 0; s->up_used = 0; s->ngw = 0;
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    s->main = s->mains[0]; s->nmain_used = 1; s->cb_err = 0; s->up = s->ups[0]; s->nup_used = 1; s->nmain_sent = 0;
    VKCHK(vkBeginCommandBuffer(s->main, &bi)); g_cmd_gen++;
    // copied pools: what the game wrote before submitting goes into the GPU copy before any part of the submission can reach the GPU (DM_VK_CB_DRAWS sends
    // parts early; synced at the commit, those parts read the copy as the last submission left it), and only once no earlier submission still reads it
    pthread_rwlock_rdlock(&g_pool_mu); int shadow = 0; for (int i = 0; i < g_npool; i++) shadow |= POOL_AT(i)->shadow != NULL; pthread_rwlock_unlock(&g_pool_mu);
    __atomic_store_n(&g_shadow_pools, shadow, __ATOMIC_RELEASE);
    if (shadow) {
        if (dm_staged_sync_on()) {
            uint64_t gwf = __atomic_load_n(&g_last_gw_fence, __ATOMIC_ACQUIRE);
            if (gwf > __atomic_load_n(&g_done, __ATOMIC_ACQUIRE)) {
                struct timespec sw0, sw1; clock_gettime(CLOCK_MONOTONIC, &sw0);
                mtl_wait(gwf, ~0ull);
                clock_gettime(CLOCK_MONOTONIC, &sw1);
                g_subwait_ns += (uint64_t)((sw1.tv_sec - sw0.tv_sec) * 1000000000ll + (sw1.tv_nsec - sw0.tv_nsec));
            }
            g_subwait_n++;
            vk_pools_sync((VkCommandBuffer)(uintptr_t)1);
        } else {
            struct timespec sw0, sw1; clock_gettime(CLOCK_MONOTONIC, &sw0); mtl_wait(g_fence, ~0ull);
            clock_gettime(CLOCK_MONOTONIC, &sw1);
            g_subwait_ns += (uint64_t)((sw1.tv_sec - sw0.tv_sec) * 1000000000ll + (sw1.tv_nsec - sw0.tv_nsec)); g_subwait_n++; vk_pools_sync(NULL);
        }
    }   // (after the completion thread's copy-back of the last submission, not only its GPU work)
    if (g_tsq) { vkCmdResetQueryPool(s->main, g_tsq, 2 * (uint32_t)g_cur, 2); vkCmdWriteTimestamp(s->main, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g_tsq, 2 * (uint32_t)g_cur); }
    if (g_cq) vkCmdResetQueryPool(s->main, g_cq, (uint32_t)g_cur * CQ, CQ);
    s->ncq = 0;
    g_npass[g_cur] = 0; if (pass_times_on()) vkCmdResetQueryPool(s->main, g_pq, (uint32_t)(g_cur * PASSQ * 2), PASSQ * 2);
    vk_exec_reset();
}
void mtl_sub_event(volatile uint32_t *val, uint32_t mode, uint32_t v) { post((post_op){1, val, mode, v, 0, 0, -1}); }
void mtl_sub_counter(uint64_t addr, uint32_t type) {
    vksub_t *s = cur(); int q = -1;
    if (g_cq && (type == 0 || type == 0x10) && s->ncq < CQ) { q = g_cur * CQ + s->ncq++; vkCmdWriteTimestamp(vk_cmd(), VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_cq, (uint32_t)q); }
    post((post_op){2, NULL, 0, 0, addr, type, q});
}
static VkMemoryBarrier2 full_barrier(void) {
    return (VkMemoryBarrier2){VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, NULL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                              VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
}
void vk_img_barrier_all(VkCommandBuffer cb) {
    VkMemoryBarrier b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &b, 0, NULL, 0, NULL);
}
void vk_gpu_wrote(uint64_t a, uint64_t n);
__attribute__((weak)) void nvn_buffer_write_ranges(uint64_t a, uint64_t n, void (*note)(uint64_t, uint64_t));
void mtl_sub_copy(uint64_t src, uint64_t dst, uint64_t n) {
    VkBuffer sb, db; VkDeviceSize so, dof;
    if (!n) return;
    if (!vk_buf_at(src, n, &sb, &so) || !vk_buf_at(dst, n, &db, &dof)) { VKRED_ONCE(1, "buffer copy outside the memory pools (%#llx → %#llx, %llu bytes)", (unsigned long long)src, (unsigned long long)dst, (unsigned long long)n); return; }
    vk_end_pass_land();
    VkCommandBuffer cb = vk_cmd(); vk_img_barrier_all(cb);
    VkBufferCopy r = {so, dof, n}; vkCmdCopyBuffer(cb, sb, db, 1, &r);
    vk_img_barrier_all(cb); vk_gpu_wrote(dst, n);
    if (nvn_buffer_write_ranges) nvn_buffer_write_ranges(dst, n, vk_gpu_wrote);
}
void mtl_sub_fill(uint64_t dst, uint64_t n, uint32_t value) {
    VkBuffer db; VkDeviceSize dof;
    if (!n) return;
    if (!vk_buf_at(dst, n, &db, &dof)) { VKRED_ONCE(2, "buffer fill outside the memory pools"); return; }
    vk_end_pass_land();
    VkCommandBuffer cb = vk_cmd(); vk_img_barrier_all(cb);
    vkCmdFillBuffer(cb, db, dof, n & ~3ull, value);
    vk_img_barrier_all(cb); vk_gpu_wrote(dst, n);
    if (nvn_buffer_write_ranges) nvn_buffer_write_ranges(dst, n, vk_gpu_wrote);
}
// an inline uniform update (UpdateUniformBuffer): the bytes are taken at record time, copied in GPU order from scratch memory
// Inline uniform updates (UpdateUniformBuffer) are deferred instead of ending the render pass (as nvn_mtl.m's ubd_*): a copy cannot run inside a pass, and
// ending it stores every attachment and loads it again in the next pass, which on a tiler is a round trip of the whole tile memory per update (Unity updates
// before nearly every draw: NEO had about 145 passes for 148 draws a frame). NVN applies the update in command order, so a draw after it whose uniform
// binding overlaps it reads a shadow: memory with the deferred updates applied in order (vk_ubd_shadow). The real copies are made in order when a pass
// ends anyway, and at the end of the submission (vk_ubd_land), so later passes, copies, dispatches and the CPU see them as before.
typedef struct { uint64_t lo, hi; VkBuffer sb; VkDeviceSize so; const uint8_t *p; uint64_t seq; } ubd_t;
enum { UBD_MAX = 512 };
static ubd_t g_ubd[UBD_MAX]; static int g_nubd; uint64_t g_ubd_gen = 1, g_ubd_landed, g_ubd_shadows, g_ubd_bytes, g_ns_submit, g_ubd_superseded;
static uint64_t g_ubd_land_gen = 1, g_ubd_seq;   // land_gen: a landing changes every shadow; seq: per-update clock, a shadow only changes with its range's newest update
// overlap queries (vk_ubd_overlaps, per uniform binding of every set) ran a linear scan of g_ubd: with hundreds of deferred updates and thousands of sets a
// frame that was tens of ms. A separate index sorted by lo with a prefix max of hi answers "any interval overlaps [a, a+n)" by bisection; g_ubd itself keeps
// insertion order (vk_ubd_read / vk_ubd_land apply updates in that order). The index stores copies of the ranges, so g_ubd's memmoves never shift it.
typedef struct { uint64_t lo, hi, seq; } ubd_iv_t;
static ubd_iv_t g_ubd_ix[UBD_MAX]; static uint64_t g_ubd_pm[UBD_MAX], g_ubd_ps[UBD_MAX]; static int g_nix;
static void ubd_pm_rebuild(void) { uint64_t m = 0, s = 0; for (int i = 0; i < g_nix; i++) { if (g_ubd_ix[i].hi > m) m = g_ubd_ix[i].hi; if (g_ubd_ix[i].seq > s) s = g_ubd_ix[i].seq; g_ubd_pm[i] = m; g_ubd_ps[i] = s; } }
static void ubd_ix_add(uint64_t lo, uint64_t hi, uint64_t seq) {
    int p = 0; while (p < g_nix && g_ubd_ix[p].lo < lo) p++;
    memmove(&g_ubd_ix[p + 1], &g_ubd_ix[p], (size_t)(g_nix - p) * sizeof *g_ubd_ix); g_ubd_ix[p] = (ubd_iv_t){lo, hi, seq}; g_nix++; ubd_pm_rebuild();
}
static void ubd_ix_del(uint64_t lo, uint64_t hi) {
    for (int i = 0; i < g_nix; i++) if (g_ubd_ix[i].lo == lo && g_ubd_ix[i].hi == hi) {
        memmove(&g_ubd_ix[i], &g_ubd_ix[i + 1], (size_t)(g_nix - i - 1) * sizeof *g_ubd_ix); g_nix--; ubd_pm_rebuild(); return; }
}
void vk_end_pass_land(void);
void vk_sub_update(uint64_t dst, const void *data, uint64_t n) {
    VkBuffer db, sb; VkDeviceSize dof, so;
    if (!n) return;
    if (!vk_buf_at(dst, n, &db, &dof)) { VKRED_ONCE(3, "uniform update outside the memory pools"); return; }
    // an update of exactly the range of a deferred one supersedes it: the older one goes (Unity rewrites the same few constant buffers before every draw,
    // so the list keeps about one entry per buffer region, which keeps the landing to a few copies and the shadows cheap to build)
    for (int i = g_nubd - 1; i >= 0; i--) if (g_ubd[i].lo == dst && g_ubd[i].hi == dst + n) { memmove(&g_ubd[i], &g_ubd[i + 1], sizeof *g_ubd * (size_t)(g_nubd - i - 1)); g_nubd--; g_ubd_superseded++; ubd_ix_del(dst, dst + n); break; }
    if (g_nubd == UBD_MAX) vk_end_pass_land();   // too many distinct ranges: they land now
    uint8_t *p = vk_scratch(n, 4, &sb, &so); memcpy(p, data, n);
    uint64_t sq = ++g_ubd_seq; g_ubd[g_nubd++] = (ubd_t){dst, dst + n, sb, so, p, sq}; ubd_ix_add(dst, dst + n, sq); g_ubd_gen++;
}
// the draw bisection (gfx_vk_exec.c draw_allowed): the outcome of this submission
extern int g_bis_on, g_bis_lo, g_bis_hi, g_bis_trace, g_bis_var; void vk_bisect_reset_count(void);
static void vk_bisect_result(int ok) {
    static int done, draws_seen; extern uint32_t g_sub_ops[64]; int nd = (int)(g_sub_ops[25] + g_sub_ops[26]);
    if (done) {   // the found draw: one change per submission, then the draw is no longer traced
        if (g_bis_trace >= 0) {
            static const char *what[] = {"as recorded", "depth bias values 0", "no depth bias", "dummy textures", "vertex offset 0", "zero vertex buffer", "in a new pass", "skipped alone (the rest drawn)", "without their fragment shader", "with zero uniform buffers", "with their quad draws skipped", "with all but their quad draws skipped"};
            VKLOG("bisection: draws from %d on %s: %s", g_bis_trace, what[g_bis_var], ok ? "ACCEPTED" : "refused");
            if (++g_bis_var > 11) { g_bis_trace = -1; g_bis_var = 0; }
        }
        vk_bisect_reset_count(); return; }
    if (!g_bis_on) { if (!ok) { g_bis_on = 1; g_bis_lo = 0; g_bis_hi = nd + 1; draws_seen = nd; VKLOG("bisecting the refused submission's %d draws", nd); } vk_bisect_reset_count(); return; }
    int mid = (g_bis_lo + g_bis_hi) / 2;
    if (ok) g_bis_lo = mid; else g_bis_hi = mid;
    if (g_bis_hi - g_bis_lo <= 1) { done = 1; g_bis_on = 0; g_bis_trace = g_bis_lo; VKLOG("bisection: draw %d of %d is the first the driver refuses (traced in the next submission)", g_bis_lo, draws_seen); }
    vk_bisect_reset_count();
}
void vk_ubd_land_drop(void) { g_nubd = 0; g_nix = 0; g_ubd_gen++; g_ubd_land_gen++; }
// Landed updates still in flight: their copies are queued but the GPU may not have run them, so memory may not hold them yet; a shadow built on the
// CPU (vk_ubd_read) applies them over memory until their submission completes. Without this a shadow mixed the newest update with the frame before's
// memory (shadows detached from moving characters, far pedestrians flickering).
typedef struct { uint64_t lo, hi, fence; const uint8_t *data; } ubd_infl_t;   // data: the update's bytes in its submission's scratch memory, which is not reused before that submission completes
static ubd_infl_t *g_infl; static int g_ninfl, g_capinfl;
static void infl_prune(void) {
    uint64_t done = vk_fence_done(); int o = 0;
    for (int i = 0; i < g_ninfl; i++) if (g_infl[i].fence > done) g_infl[o++] = g_infl[i];
    g_ninfl = o;
}
static void sub_gpu_wrote(uint64_t a, uint64_t n);
void vk_ubd_land(VkCommandBuffer cb) {   // outside a render pass
    if (!g_nubd) return;
    infl_prune();
    for (int i = 0; i < g_nubd; i++) {
        if (g_ninfl == g_capinfl) { g_capinfl = g_capinfl ? 2 * g_capinfl : 256; g_infl = realloc(g_infl, sizeof *g_infl * (size_t)g_capinfl); }
        // (the bytes used to be copied into the heap here: a malloc, memcpy and free of up to 64 KB per update, for bytes the scratch memory keeps anyway)
        g_infl[g_ninfl++] = (ubd_infl_t){g_ubd[i].lo, g_ubd[i].hi, g_fence + 1, g_ubd[i].p};   // the fence of the submission being recorded
    }
    vk_img_barrier_all(cb);
    for (int i = 0; i < g_nubd; i++) { VkBuffer db; VkDeviceSize dof; if (vk_buf_at(g_ubd[i].lo, g_ubd[i].hi - g_ubd[i].lo, &db, &dof)) {
        VkBufferCopy r = {g_ubd[i].so, dof, g_ubd[i].hi - g_ubd[i].lo}; vkCmdCopyBuffer(cb, g_ubd[i].sb, db, 1, &r); sub_gpu_wrote(g_ubd[i].lo, g_ubd[i].hi - g_ubd[i].lo); } }
    vk_img_barrier_all(cb);
    g_ubd_landed += (uint64_t)g_nubd; g_nubd = 0; g_nix = 0; g_ubd_gen++; g_ubd_land_gen++;
}
int vk_ubd_overlaps(uint64_t a, uint64_t n) {
    if (!g_nix) return 0;
    uint64_t t = a + n; int lo = 0, hi = g_nix;   // first index whose lo >= a+n: the candidates are [0, lo)
    while (lo < hi) { int m = (lo + hi) / 2; if (g_ubd_ix[m].lo < t) lo = m + 1; else hi = m; }
    return lo > 0 && g_ubd_pm[lo - 1] > a;   // any candidate reaches past a iff the prefix max of hi does
}
// GPU writes to pool memory (buffer copies and fills, texture → buffer copies, storage buffers of dispatches) whose submission may not have completed:
// until it has, a CPU read of that memory (vk_ubd_read: a shadow, a handle in a uniform buffer) may see the bytes from before them or after them
typedef struct { uint64_t lo, hi, fence; } gpuw_t; enum { GW_MAX = 1024 };
static gpuw_t g_gw[GW_MAX]; static int g_ngw; uint64_t g_ubd_racy;
static void sub_gpu_wrote(uint64_t a, uint64_t n) {   // into the open submission's list (pools_copy_back)
    if (g_cur < 0 || !n) return;
    vksub_t *s = &g_slot[g_cur]; uint64_t lo = a, hi = a + n;
    // Merge only overlapping or directly adjacent ranges (gap == 0): spanning a gap copies stale p->shadow
    // bytes back over concurrent guest CPU writes in that gap (e.g. Unity's Hidden/VideoDecode UBO).
    for (int k = 0; k < s->ngw; ) {
        if (lo <= s->gw[k].hi && s->gw[k].lo <= hi) {
            if (s->gw[k].lo < lo) lo = s->gw[k].lo;
            if (s->gw[k].hi > hi) hi = s->gw[k].hi;
            s->gw[k] = s->gw[--s->ngw];
        } else {
            k++;
        }
    }
    if (s->ngw == s->capgw) {
        int nc = s->capgw ? s->capgw * 2 : 64;
        void *nw = realloc(s->gw, (size_t)nc * sizeof *s->gw);
        if (!nw) return;
        s->gw = nw; s->capgw = nc;
    }
    s->gw[s->ngw].lo = lo; s->gw[s->ngw].hi = hi; s->ngw++;
}
void vk_gpu_wrote(uint64_t a, uint64_t n) {
    uint64_t f = g_fence + 1;
    for (int i = g_ngw - 1; i >= 0 && g_gw[i].fence == f; i--) if (g_gw[i].lo <= a && a + n <= g_gw[i].hi) return;
    if (g_ngw == GW_MAX) { uint64_t done = vk_fence_done(); int o = 0; for (int i = 0; i < g_ngw; i++) if (g_gw[i].fence > done) g_gw[o++] = g_gw[i]; g_ngw = o; }
    if (g_ngw == GW_MAX) { memmove(g_gw, g_gw + 1, sizeof *g_gw * (GW_MAX - 1)); g_ngw--; }
    g_gw[g_ngw++] = (gpuw_t){a, a + n, f};
    sub_gpu_wrote(a, n);
}
int vk_gpu_pending(uint64_t a, uint64_t n) {
    if (!g_ngw) return 0;
    uint64_t done = vk_fence_done();
    for (int i = g_ngw - 1; i >= 0; i--) if (g_gw[i].fence > done && g_gw[i].lo < a + n && a < g_gw[i].hi) return 1;
    return 0;
}
// what a GPU read of [a, a + n) sees at this point of the command stream, into dst (memory, then the deferred updates in order)
void vk_ubd_read(uint64_t a, uint64_t n, uint8_t *dst) {
    if (vk_gpu_pending(a, n)) { static int k; g_ubd_racy++; if (k < 20) { k++; int cov = 0; for (int i = 0; i < g_nubd; i++) if (g_ubd[i].lo <= a && a + n <= g_ubd[i].hi) cov = 1;
        VKLOG("[RED] a CPU read of %#llx +%llu (%s) overlaps a GPU write not known to be complete", (unsigned long long)a, (unsigned long long)n, cov ? "covered by a deferred update" : "partly from memory"); } }
    memcpy(dst, (const void *)(uintptr_t)a, n);
    if (g_ninfl) { uint64_t done = vk_fence_done();
        for (int i = 0; i < g_ninfl; i++) { if (g_infl[i].fence <= done) continue; uint64_t lo = g_infl[i].lo > a ? g_infl[i].lo : a, hi = g_infl[i].hi < a + n ? g_infl[i].hi : a + n;
            if (lo < hi) memcpy(dst + (lo - a), g_infl[i].data + (lo - g_infl[i].lo), hi - lo); } }
    for (int i = 0; i < g_nubd; i++) { uint64_t lo = g_ubd[i].lo > a ? g_ubd[i].lo : a, hi = g_ubd[i].hi < a + n ? g_ubd[i].hi : a + n;
        if (lo < hi) memcpy(dst + (lo - a), g_ubd[i].p + (lo - g_ubd[i].lo), hi - lo); }
}
#if defined(DM_OHOS)
// Persistent per-slot partitioned ring buffer for vk_ubd_shadow so dynamic UBOs keep a stable VkBuffer handle across frames.
enum { UBD_SLOT_SZ = 4u << 20 };
static VkBuffer g_ubd_ring_buf;
static VkDeviceMemory g_ubd_ring_mem;
static uint8_t *g_ubd_ring_ptr;
static int g_ubd_ring_inited;
static uint8_t *ubd_ring_alloc(VkDeviceSize n, VkDeviceSize align, VkBuffer *buf, VkDeviceSize *off) {
    if (g_cur < 0 || n > UBD_SLOT_SZ) return NULL;
    if (!g_ubd_ring_inited) {
        g_ubd_ring_inited = 1;
        VkDeviceSize sz = (VkDeviceSize)NSLOT * UBD_SLOT_SZ;
        VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, sz, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VK_SHARING_MODE_EXCLUSIVE};
        if (vkCreateBuffer(V.dev, &bi, NULL, &g_ubd_ring_buf) != VK_SUCCESS) { g_ubd_ring_buf = VK_NULL_HANDLE; return NULL; }
        VkMemoryRequirements req; vkGetBufferMemoryRequirements(V.dev, g_ubd_ring_buf, &req);
        uint32_t mt = vk_mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size, mt};
        if (mt == UINT32_MAX || vkAllocateMemory(V.dev, &ai, NULL, &g_ubd_ring_mem) != VK_SUCCESS ||
            vkBindBufferMemory(V.dev, g_ubd_ring_buf, g_ubd_ring_mem, 0) != VK_SUCCESS ||
            vkMapMemory(V.dev, g_ubd_ring_mem, 0, sz, 0, (void **)&g_ubd_ring_ptr) != VK_SUCCESS) {
            if (g_ubd_ring_mem) vkFreeMemory(V.dev, g_ubd_ring_mem, NULL);
            vkDestroyBuffer(V.dev, g_ubd_ring_buf, NULL);
            g_ubd_ring_buf = VK_NULL_HANDLE; g_ubd_ring_mem = VK_NULL_HANDLE; g_ubd_ring_ptr = NULL;
            return NULL;
        }
    }
    if (!g_ubd_ring_buf) return NULL;
    vksub_t *s = &g_slot[g_cur];
    VkDeviceSize o = (s->ubd_ring_used + align - 1) & ~(align - 1);
    if (o + n > UBD_SLOT_SZ) return NULL;
    s->ubd_ring_used = o + n;
    VkDeviceSize base = (VkDeviceSize)g_cur * UBD_SLOT_SZ + o;
    *buf = g_ubd_ring_buf; *off = base;
    return g_ubd_ring_ptr + base;
}
#endif
// a uniform binding [a, a + n) that deferred updates overlap: its shadow (0 when none overlaps; 2 if persistent ring buffer, 1 if transient scratch). Shadows are kept per (address, size) until the next update.
int vk_ubd_shadow(uint64_t a, uint64_t n, VkBuffer *buf, VkDeviceSize *off) {
    if (!g_nix) return 0;   // (a binding no deferred update touches reads memory on the GPU, after the in-flight copies: no shadow needed)
    uint64_t t = a + n; int lo = 0, hi = g_nix;
    while (lo < hi) { int m = (lo + hi) / 2; if (g_ubd_ix[m].lo < t) lo = m + 1; else hi = m; }
    if (!lo || g_ubd_pm[lo - 1] <= a) return 0;
    uint64_t seq = g_ubd_ps[lo - 1];   // the newest update touching the range: the shadow's content only changes when it or a landing does
    enum { NC = 1024 }; static struct { uint64_t a, n, gen, seq, f; VkBuffer b; VkDeviceSize o; uint8_t is_ring; } c[NC];
    unsigned k = (unsigned)((a ^ n * 0x9E3779B97F4A7C15ull) >> 6) % NC;
    extern int g_x_noshc;
    // the cache used to break on any update anywhere (g_ubd_gen): every binding rebuilt its whole range on every draw. Now only an update over the range
    // (seq), a landing or a new submission breaks it. A rebuild always takes fresh scratch: draws of one submission execute after it is committed, so an
    // earlier draw's set must keep its own snapshot (patching a shared buffer in place would rewrite what an earlier draw reads).
    if (c[k].a == a && c[k].n == n && c[k].gen == g_ubd_land_gen && c[k].seq == seq && c[k].f == g_fence && !g_x_noshc) { *buf = c[k].b; *off = c[k].o; return c[k].is_ring ? 2 : 1; }
    uint8_t *d = NULL; uint8_t is_ring = 0;
#if defined(DM_OHOS)
    d = ubd_ring_alloc(n, V.props.limits.minUniformBufferOffsetAlignment, buf, off);
    if (d) is_ring = 1;
#endif
    if (!d) d = vk_scratch(n, V.props.limits.minUniformBufferOffsetAlignment, buf, off);
    vk_ubd_read(a, n, d); g_ubd_bytes += n;
    c[k].a = a; c[k].n = n; c[k].gen = g_ubd_land_gen; c[k].seq = seq; c[k].f = g_fence; c[k].b = *buf; c[k].o = *off; c[k].is_ring = is_ring; g_ubd_shadows++;
    return is_ring ? 2 : 1;
}
#if defined(DM_OHOS)
int vk_sub_can_coalesce(int has_write) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("DM_VK_SUB_COALESCE"); on = !(e && !atoi(e)); }
    if (!on || g_cur < 0) return 0;
    vksub_t *s = &g_slot[g_cur];
    if (s->nmain_used >= MAIN_CBS - 1 || s->ngw >= GW_MAX / 2 || s->npost >= 256) { g_brk_res++; return 0; }
    extern int vk_pass_is_open(void);
    if (has_write && !vk_pass_is_open()) { g_brk_w++; return 0; }
    extern int nvn_shadow_pending(void);
    if (nvn_shadow_pending()) { g_brk_sh++; return 0; }
    return 1;
}
void vk_sub_coalesce_step(void) { g_sub_coalesced++; }
#endif
void mtl_sub_index(const uint64_t *h, int n) { (void)h; (void)n; }
void mtl_exec_rest(const uint64_t *h, int n) { (void)h; (void)n; }

// completion: a queue of committed submissions, each with its CPU-visible effects
typedef struct cpend { uint64_t fence, frame; post_op *ops; int n; int slot, rslot; int npass; pass_meta pmeta[PASSQ]; struct cpend *next; } cpend;
static cpend *g_ch, *g_ct; static pthread_mutex_t g_cmu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_ccv = PTHREAD_COND_INITIALIZER;
uint64_t guest_ns(void);
static uint64_t gpu_ticks(void) { uint64_t g = guest_ns(); if (!g) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); g = (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; } return g * 12 / 625; }
// GPU time per NVN frame (the sum of its submissions' timestamp spans), for the timing line's GPU column: the frame a submission belongs to is the one being replayed
static uint64_t g_cur_frame, g_frame_gpu[64], g_frame_gpu_of[64];
void mtl_set_frame(uint64_t f) { __atomic_store_n(&g_cur_frame, f, __ATOMIC_RELAXED); }
double mtl_gpu_ms(uint64_t f) { return g_frame_gpu_of[f % 64] == f + 1 ? g_frame_gpu[f % 64] / 1e6 : -1; }
double vk_gpu_ms_recent(void) {   // the latest finished frame's GPU time among the last 8 (-1: none known)
    uint64_t f = __atomic_load_n(&g_cur_frame, __ATOMIC_RELAXED);
    for (uint64_t k = 2; k < 8 && k <= f; k++) { double g = mtl_gpu_ms(f - k); if (g >= 0) return g; }
    return -1;
}
static double ms_since_(const struct timespec *a) { struct timespec b; clock_gettime(CLOCK_MONOTONIC, &b); return (double)(b.tv_sec - a->tv_sec) * 1e3 + (double)(b.tv_nsec - a->tv_nsec) / 1e6; }
static void *completion_main(void *a) {
    (void)a; pthread_setname_np(pthread_self(), "dm-vk-complete");
#if defined(DM_OHOS)
    { extern void dm_perf_pin_fast(const char *); dm_perf_pin_fast("vk-complete"); }
#endif
    for (;;) {
        pthread_mutex_lock(&g_cmu);
        while (!g_ch) pthread_cond_wait(&g_ccv, &g_cmu);
        cpend *c = g_ch; pthread_mutex_unlock(&g_cmu);
        struct timespec w0, w1; clock_gettime(CLOCK_MONOTONIC, &w0);
        if (V.has_timeline) wait_fence(c->fence); else vkWaitForFences(V.dev, 1, &g_fring[c->fence % NFRING], VK_TRUE, UINT64_MAX);
        double w_wait = ms_since_(&w0);
        // A fence that arrives long after its GPU work did is the driver's wait, not ours: the GPU time of the same frame is in the long-frame line
        { clock_gettime(CLOCK_MONOTONIC, &w1); long ms = (long)((w1.tv_sec - w0.tv_sec) * 1000 + (w1.tv_nsec - w0.tv_nsec) / 1000000);
          static int nlog; if (ms >= 50 && nlog < 30) { nlog++; VKLOG("completion: fence %llu signalled after %ld ms (polling %d)", (unsigned long long)c->fence, ms, vk_pollwait()); } }        struct timespec p0; clock_gettime(CLOCK_MONOTONIC, &p0);
        if (__atomic_load_n(&g_shadow_pools, __ATOMIC_ACQUIRE) && c->rslot >= 0) pools_copy_back(&g_slot[c->rslot]);
        double w_pool = ms_since_(&p0);
        g_cb_ns += (uint64_t)(w_pool * 1e6); g_cb_n++;
        { double tot = ms_since_(&w0); static int nlog; if (tot >= 50 && nlog < 30) { nlog++; VKLOG("completion: fence %llu total %.1f ms (wait %.1f, pool copy-back %.1f, queries+ops %.1f)",
            (unsigned long long)c->fence, tot, w_wait, w_pool, tot - w_wait - w_pool); } }
        if (g_tsq && c->slot >= 0) { uint64_t t[2]; if (vkGetQueryPoolResults(V.dev, g_tsq, 2 * (uint32_t)c->slot, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && t[1] > t[0])
            { uint64_t ns = (uint64_t)((double)(t[1] - t[0]) * V.props.limits.timestampPeriod); g_gpu_ns += ns; int k = (int)(c->frame % 64);
              if (g_frame_gpu_of[k] != c->frame + 1) { g_frame_gpu[k] = 0; g_frame_gpu_of[k] = c->frame + 1; } g_frame_gpu[k] += ns; } }
        if (g_pq && pass_times_on() && c->slot >= 0) {   // this submission's passes
            int np = c->npass; uint64_t t[PASSQ * 2];
            if (np && vkGetQueryPoolResults(V.dev, g_pq, (uint32_t)(c->slot * PASSQ * 2), (uint32_t)np * 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
                for (int i = 0; i < np; i++) if (t[2 * i + 1] > t[2 * i]) { int f = (int)c->pmeta[i].fidx; g_pacc[f] += (double)(t[2 * i + 1] - t[2 * i]) * V.props.limits.timestampPeriod / 1e6; g_pcnt[f]++; g_plast[f] = c->pmeta[i]; if (f + 1 > g_pmax) g_pmax = f + 1; }
        }
        uint64_t now = gpu_ticks(), tend = 0;
        if (g_tsq && c->slot >= 0) { uint64_t t[2]; if (vkGetQueryPoolResults(V.dev, g_tsq, 2 * (uint32_t)c->slot, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) tend = t[1]; }
        for (int i = 0; i < c->n; i++) {
            post_op *o = &c->ops[i];
            if (o->kind == 1) { if (o->mode == 1) *o->val += o->v; else *o->val = o->v; continue; }
            uint64_t ts = now, tq;
            if (o->q >= 0 && tend && vkGetQueryPoolResults(V.dev, g_cq, (uint32_t)o->q, 1, 8, &tq, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && tq <= tend) {
                uint64_t back = (uint64_t)((double)(tend - tq) * V.props.limits.timestampPeriod * 12 / 625); if (back < now) ts = now - back; }
            // render_cond: a timestamp report's counter field is 0, as on the GPU (gfx_vk_exec.c render_cond evaluates conditions on it)
            uint64_t rec[2] = {o->type == 0 || o->type == 0x10 ? (DM_GAME_RENDER_COND ? 0 : ts) : o->type == NVN_COUNTER_TYPE_SAMPLES_PASSED ? (1u << 20) : 0, ts};
            dm_guest_write_prepare((void *)(uintptr_t)o->addr, sizeof rec);
            memcpy((void *)(uintptr_t)o->addr, rec, sizeof rec);
        }
        pthread_mutex_lock(&g_cmu); g_ch = c->next; if (!g_ch) g_ct = NULL; pthread_mutex_unlock(&g_cmu);
        if (g_prereset > 0 && c->rslot >= 0) { vksub_t *s = &g_slot[c->rslot];   // its command buffers reset here (slot_recycle); the slot is not taken before g_done passes this fence
            if (s->fence == c->fence) { for (int i = 0; i < s->nmain_alloc; i++) vkResetCommandBuffer(s->mains[i], 0); for (int i = 0; i < s->nup_alloc; i++) vkResetCommandBuffer(s->ups[i], 0); } }
        pthread_mutex_lock(&g_done_mu); if (c->fence > g_done) __atomic_store_n(&g_done, c->fence, __ATOMIC_RELEASE); pthread_cond_broadcast(&g_done_cv); pthread_mutex_unlock(&g_done_mu);
        free(c->ops); free(c);
    }
    return NULL;
}
static void completion_start(void) { pthread_t t; if (pthread_create(&t, NULL, completion_main, NULL)) die("[vk] completion thread"); pthread_detach(t); }
uint64_t mtl_sub_commit(void) {
    { void vk_prof_end(void); vk_prof_end(); }
    vksub_t *s = cur();
    vk_end_pass_land();
    if (g_tsq) vkCmdWriteTimestamp(s->main, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_tsq, 2 * (uint32_t)g_cur + 1);
    VkResult er = vkEndCommandBuffer(s->main); if (s->cb_err && er >= 0) er = VK_ERROR_OUT_OF_HOST_MEMORY;
    if (er < 0) {   // the driver refused something recorded in it: logged with what the submission held, then it is dropped and the game goes on
        extern uint32_t g_sub_ops[64]; char ops[600]; int o = 0;
        for (int i = 0; i < 64 && o < (int)sizeof ops - 16; i++) if (g_sub_ops[i]) o += snprintf(ops + o, sizeof ops - (size_t)o, " %d:%u", i, g_sub_ops[i]);
        static int n; if (n++ < 3) VKLOG("[RED] vkEndCommandBuffer failed (%d): submission dropped; record ops (op:count)%s", er, ops);
        vk_bisect_result(0);
        if (s->nmain_sent) {   // parts already sent may still run: nothing more is submitted (the submission below only signals its fence)
            s->nmain_sent = s->nmain_used; s->up_used = 0; s->cb_err = 0; s->no_ts = 1; vk_ubd_land_drop();
        } else {
            vkResetCommandPool(V.dev, s->pool, 0); VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
            s->main = s->mains[0]; s->nmain_used = 1; s->cb_err = 0; s->no_ts = 1;   // no timestamps: the slot's queries still hold an older submission's
            if (s->nup_used > 1) { s->up = s->ups[0]; s->nup_used = 1; }
            VKCHK(vkBeginCommandBuffer(s->main, &bi)); g_cmd_gen++; s->up_used = 0; vk_ubd_land_drop();
            VKCHK(vkEndCommandBuffer(s->main));
        }
    }
    else vk_bisect_result(1);
    { extern uint32_t g_sub_ops[64]; memset(g_sub_ops, 0, sizeof g_sub_ops); }
    if (s->up_used) { vk_img_barrier_all(s->up); VKCHK(vkEndCommandBuffer(s->up)); }
    uint64_t f = ++g_fence;
    VkCommandBuffer cbs[1 + MAIN_CBS]; uint32_t ncb = 0; if (s->up_used) cbs[ncb++] = s->up; for (int i = s->nmain_sent; i < s->nmain_used; i++) cbs[ncb++] = s->mains[i];
    VkTimelineSemaphoreSubmitInfo ts = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, NULL, 0, NULL, 1, &f};
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, &ts, 0, NULL, NULL, ncb, cbs, 1, &g_timeline};
    VkFence fe = VK_NULL_HANDLE;
    if (!V.has_timeline) {   // the ring's fence for f: free once the completion thread has passed f - NFRING (already so: slot_recycle waited for f - NSLOT)
        if (f > NFRING) mtl_wait(f - NFRING, ~0ull);
        fe = g_fring[f % NFRING]; VKCHK(vkResetFences(V.dev, 1, &fe)); si.pNext = NULL; si.signalSemaphoreCount = 0;
    }
    struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0); pthread_mutex_lock(&g_vk_queue_mu); VkResult r = vkQueueSubmit(V.q, 1, &si, fe); pthread_mutex_unlock(&g_vk_queue_mu); clock_gettime(CLOCK_MONOTONIC, &t1); g_ns_submit += (uint64_t)((t1.tv_sec - t0.tv_sec) * 1000000000ll + (t1.tv_nsec - t0.tv_nsec));
    if (r) { void vk_crumbs_report(void); vk_crumbs_report(); die("[vk] vkQueueSubmit: %d (device lost?)", r); }
    s->fence = f;
    if (s->ngw > 0) __atomic_store_n(&g_last_gw_fence, f, __ATOMIC_RELEASE);
    cpend *c = calloc(1, sizeof *c); c->fence = f; c->frame = __atomic_load_n(&g_cur_frame, __ATOMIC_RELAXED); c->n = s->npost; c->rslot = g_cur; c->slot = s->no_ts ? -1 : g_cur; s->no_ts = 0;
    c->npass = g_npass[g_cur]; memcpy(c->pmeta, g_pmeta[g_cur], sizeof(pass_meta) * (size_t)c->npass);
    if (s->npost) { c->ops = malloc(s->npost * sizeof *c->ops); memcpy(c->ops, s->post, s->npost * sizeof *c->ops); }
    pthread_mutex_lock(&g_cmu); if (g_ct) g_ct->next = c; else g_ch = c; g_ct = c; pthread_cond_signal(&g_ccv); pthread_mutex_unlock(&g_cmu);
    s->npost = 0;
    pthread_mutex_lock(&g_df_mu); g_cur = -1; pthread_mutex_unlock(&g_df_mu);
    pthread_mutex_unlock(&g_sub_lock);
    return f;
}
uint64_t mtl_last_fence(void) { return g_fence; }
int mtl_wait(uint64_t fence, uint64_t timeout_ns) {
    struct timespec dl; clock_gettime(CLOCK_REALTIME, &dl);
    uint64_t ns = (uint64_t)dl.tv_nsec + (timeout_ns > 3600ull * 1000000000ull ? 3600ull * 1000000000ull : timeout_ns);
    dl.tv_sec += (time_t)(ns / 1000000000ull); dl.tv_nsec = (long)(ns % 1000000000ull);
    pthread_mutex_lock(&g_done_mu);
    uint64_t d0 = g_done, f0 = g_fence; struct timespec w0; clock_gettime(CLOCK_MONOTONIC, &w0);
    while (g_done < fence) if (pthread_cond_timedwait(&g_done_cv, &g_done_mu, &dl)) break;
    int ok = g_done >= fence; pthread_mutex_unlock(&g_done_mu);
    // A long wait here names the side that is behind: a fence not yet submitted (fence > f0: waits for a later submit) or a completion thread that has not
    // caught up (fence <= f0 but g_done stuck)
    { struct timespec w1; clock_gettime(CLOCK_MONOTONIC, &w1); long ms = (long)((w1.tv_sec - w0.tv_sec) * 1000 + (w1.tv_nsec - w0.tv_nsec) / 1000000);
      static int n; if (ms >= 100 && n < 20) { n++; VKLOG("wait: fence %llu, last submitted %llu, done at entry %llu, waited %ld ms -> %d",
                                                     (unsigned long long)fence, (unsigned long long)f0, (unsigned long long)d0, ms, ok); } }
    return ok;
}
void mtl_finish(void) { mtl_wait(g_fence, ~0ull); }
void mtl_drain(void) { mtl_finish(); vk_pipeline_cache_save(); }

// Upstream Metal-backend fence / GPU-write / dual-queue (q2) hooks bridged onto Vulkan's single queue.
int mtl_fence_done(uint64_t fence) { return !fence || vk_fence_done() >= fence; }
uint64_t mtl_active_fence(void) { return vk_sub_open() ? g_fence + 1 : g_fence; }
int mtl_gpu_write_pending_range(uint64_t a, uint64_t n) { return vk_gpu_pending(a, n); }
uint64_t mtl_gpu_write_fence_since(uint64_t a, uint64_t n, uint64_t since) {
    uint64_t best = 0;
    for (int i = g_ngw - 1; i >= 0; i--) {
        if (g_gw[i].fence <= since) continue;
        if (g_gw[i].lo < a + n && a < g_gw[i].hi && g_gw[i].fence > best) best = g_gw[i].fence;
    }
    return best;
}
void mtl_gpu_write_wait_fence(uint64_t fence) { if (fence) mtl_wait(fence, ~0ull); }
void mtl_gpu_write_wait_tex(const tex_t *t) {
#if defined(DM_OHOS)
    uint64_t wf = vk_tex_write_fence(t);
    if (wf && wf > vk_fence_done()) mtl_wait(wf, ~0ull);
#else
    (void)t;
#endif
}
int mtl_q2_on(void) { return 0; }
int mtl_sub_mq(void) { return 0; }
int mtl_fence_mq(uint64_t fence) { (void)fence; return 0; }
int mtl_q2_waitall(void) { return 0; }
uint64_t mtl_q2_last(int k) { return k == 0 ? g_fence : 0; }
void mtl_sub_route(int want_b, const uint64_t need[2]) { (void)want_b; (void)need; }
void mtl_sub_preneed(const uint64_t n[2]) { (void)n; }
void mtl_q2_chain(unsigned mask) { (void)mask; }
void mtl_q2_force_full_barrier(void) {}
void mtl_q2_note(int kind) { (void)kind; }
void mtl_q2_wait_q0(uint64_t fence) { (void)fence; }
void mtl_q2_present_mark(void) {}
void mtl_q2_activate(void) {}
