/* HarmonyOS platform shims for the Vulkan backend shared with the Android port (dm/android/gfx_vk_*.c).
 *
 * What is platform specific in that backend is only (a) where the window handle comes from, (b) the surface call,
 * and (c) the "NVN pool memory is GPU memory" shortcut, which is an AHardwareBuffer import on Android. On HarmonyOS:
 *   (a) OHNativeWindow, owned by the XComponent and handed over by napi_bridge.c;
 *   (b) vkCreateSurfaceOHOS (VK_OHOS_surface), from the SDK's own <vulkan/vulkan_ohos.h>;
 *   (c) the same shape through OH_NativeBuffer + VK_OHOS_external_memory, implemented in gfx_vk_core.c's
 *       pool_zero_copy under DM_OHOS: OH_NativeBuffer_Alloc makes the buffer, OH_NativeBuffer_Map plus
 *       mremap(MREMAP_FIXED) puts its pages at the pool's address (replacing the anonymous pages there), and
 *       VkImportNativeBufferInfoOHOS imports the same buffer as the VkBuffer's storage. The Android-named
 *       AHardwareBuffer functions below are the only shims the shared code needs for the types; the calls
 *       themselves are OHOS branches in the shared source, not overloads here.
 */
#pragma once
#if !defined(DM_OHOS)
#error "ohos_vk_platform.h is the HarmonyOS side of dm/android/gfx_vk.h"
#endif

#include <native_window/external_window.h>   /* OHNativeWindow */
#include <native_buffer/native_buffer.h>     /* OH_NativeBuffer_* */
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_ohos.h>

/* The backend names the window type ANativeWindow (dm_front_window); here it is the XComponent's OHNativeWindow. */
typedef OHNativeWindow ANativeWindow;
ANativeWindow *dm_front_window(void);   // front_ohos.c: the XComponent's native window, NULL until it exists

/* The window size the backend asks for: whoever owns the XComponent records it (front_ohos.c). 0 = no window yet. */
void dm_ohos_surface_size(int *w, int *h);
static inline int ANativeWindow_getWidth(ANativeWindow *w) { int a = 0, b = 0; (void)w; dm_ohos_surface_size(&a, &b); return a; }
static inline int ANativeWindow_getHeight(ANativeWindow *w) { int a = 0, b = 0; (void)w; dm_ohos_surface_size(&a, &b); return b; }
/* Android's compositor picks the frame rate: nothing to do here (the present mode paces the swapchain). */
static inline int ANativeWindow_setFrameRate(ANativeWindow *w, float fps, int compat) { (void)w; (void)fps; (void)compat; return 0; }
#define ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_FIXED_SOURCE 0

/* ---- AHardwareBuffer: the type the shared code names; on OHOS it IS an OH_NativeBuffer ----
 * gfx_vk_core.c's DM_OHOS branches call the OH_NativeBuffer API directly; what remains here is the type and
 * the format/usage constants its Android-shaped code reads. */
typedef OH_NativeBuffer AHardwareBuffer;
typedef struct { uint32_t width, height, layers, format; uint64_t usage; uint32_t stride, rfu0; uint64_t rfu1; } AHardwareBuffer_Desc;

#define AHARDWAREBUFFER_FORMAT_BLOB 38                    /* NATIVEBUFFER_PIXEL_FMT_BLOB (buffer_common.h) */
#define AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN 1ull
#define AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN 2ull
#define AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER 0x100ull

/* The OHOS usage bits the zero-copy path needs, named for the shared code's branch. */
#define DM_OHOS_NB_USAGE_DMA         NATIVEBUFFER_USAGE_MEM_DMA
#define DM_OHOS_NB_USAGE_CPU_READ    NATIVEBUFFER_USAGE_CPU_READ
#define DM_OHOS_NB_USAGE_CPU_WRITE   NATIVEBUFFER_USAGE_CPU_WRITE
#define DM_OHOS_NB_USAGE_CPU_READ_OFTEN NATIVEBUFFER_USAGE_CPU_READ_OFTEN

/* The Vulkan Android-import structures the shared sources name. On OHOS the driver's VK_OHOS_external_memory
 * (vulkan_ohos.h) provides the real import; the shared code's DM_OHOS branch builds the OHOS structs directly
 * (VkImportNativeBufferInfoOHOS, vkGetNativeBufferPropertiesOHOS), so these Android aliases only carry the
 * Android-shaped fields across the branch boundary. */
typedef struct VkAndroidHardwareBufferPropertiesANDROID {
    VkStructureType sType; const void *pNext; VkDeviceSize allocationSize; uint32_t memoryTypeBits;
} VkAndroidHardwareBufferPropertiesANDROID;
typedef struct VkImportAndroidHardwareBufferInfoANDROID {
    VkStructureType sType; const void *pNext; AHardwareBuffer *buffer;
} VkImportAndroidHardwareBufferInfoANDROID;
#define VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID ((VkStructureType)1000129000)
#define VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID ((VkStructureType)1000129001)
#define VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID 0x00000400ull
