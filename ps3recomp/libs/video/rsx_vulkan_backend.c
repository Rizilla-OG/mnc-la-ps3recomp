/*
 * ps3recomp - Vulkan RSX Backend. See rsx_vulkan_backend.h.
 *
 * The file, in order:
 *   loader and device      libvulkan by dlopen, Vulkan 1.0 entry points only;
 *                          device choice, BC textures when the device has them
 *   memory, images, submit helpers
 *   vtable fallback path   the null backend's fixed-function contract:
 *                          position = attribute 0, flat colour = attribute 3
 *                          of each triangle's first vertex, texcoord0 =
 *                          attribute 8, fetched and expanded through the
 *                          shared rsx_fetch_attrib(); unit 0 decoded through
 *                          rsx_texture_decode(); depth test, no blend/stencil
 *   vtable guest programs  the same path running the decompilers' HLSL, with
 *                          whole mip chains and per-unit samplers
 *   optional window        SDL2 + swapchain; a present blits the frame into it
 *   draw engine backend    rsx_draw_backend: targets, clears, present and
 *                          readback (E1), pipelines and draws (E2), textures,
 *                          surface views and samplers (E3), depth snapshots
 *                          (E4) -- the stage names in the commit history
 *   public entry points    init picks the path, shutdown undoes everything
 *
 * Deliberately synchronous: every clear, draw and present is one one-shot
 * command buffer, submitted and waited on. Slow and trivially correct; it is
 * what lets the engine's submit_and_wait and staging reuse cost nothing, and
 * batching is the first thing to change once correctness is settled.
 *
 * Images stay in VK_IMAGE_LAYOUT_GENERAL for their whole life: legal for
 * transfers, sampling and as attachments, so there is no layout bookkeeping.
 *
 * Shaders: libs/video/vulkan/rsx_vk_fallback.{vert,frag}, embedded as SPIR-V.
 * Regenerate after editing them with:
 *   glslangValidator -V --target-env vulkan1.0 --vn rsx_vk_fallback_vert_spv \
 *       -o rsx_vk_fallback_vert.spv.h rsx_vk_fallback.vert
 *   glslangValidator -V --target-env vulkan1.0 --vn rsx_vk_fallback_frag_spv \
 *       -o rsx_vk_fallback_frag.spv.h rsx_vk_fallback.frag
 * then `expand -t 4` both outputs: glslang indents with tabs, the project
 * with spaces.
 */

#if !defined(_WIN32) || defined(PS3RECOMP_RSX_VULKAN)

#define VK_NO_PROTOTYPES
#ifdef _WIN32
/* Windows (opt-in): a Win32 window with VK_KHR_win32_surface instead of SDL,
 * and vulkan-1.dll loaded at run time like libvulkan elsewhere. */
#define VK_USE_PLATFORM_WIN32_KHR
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif
#include <vulkan/vulkan.h>
#include <math.h>   /* mnc */

#include "rsx_vulkan_backend.h"
#include "ps3emu/ps3_frame_trace.h"   /* mnc */
#include "rsx_memory_pool.h"           /* mnc */
#include "rsx_vertex_fetch.h"
#include "rsx_texture_layout.h"
#include "rsx_vp_decompiler.h"
#include "rsx_fp_decompiler.h"
#include "rsx_shader_spirv.h"
#include "rsx_draw_engine.h"
#include "metal_frame_rate.h"   /* portable bounded present-rate statistics */
#include "rsx_present_thread.h"
#include "rsx_fsr3.h"   /* mnc */
#include "vulkan/rsx_vk_fallback_vert.spv.h"
#include "vulkan/rsx_vk_fallback_frag.spv.h"

/* SDL2 is already required off Windows (cellPad, cellAudio); here it only
 * opens the optional window. Same include style as those two. Windows opens
 * a plain Win32 window instead. */
#ifndef _WIN32
#include <SDL2/SDL.h>
#include <SDL2/SDL_vulkan.h>
#include <dlfcn.h>
#endif
#include "rsx_vk_thread.h"
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------------------
 * Run-time loaded entry points (Vulkan 1.0 core only)
 * -------------------------------------------------------------------------*/
#define VK_GLOBAL_FNS(X) X(vkCreateInstance)
#define VK_INSTANCE_FNS(X) \
    X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) \
    X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceQueueFamilyProperties) \
    X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceFormatProperties) \
    X(vkGetPhysicalDeviceFeatures) \
    X(vkCreateDevice) X(vkGetDeviceProcAddr) X(vkEnumerateDeviceExtensionProperties)
#define VK_DEVICE_FNS(X) \
    X(vkDestroyDevice) X(vkGetDeviceQueue) X(vkDeviceWaitIdle) \
    X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) \
    X(vkCreateImageView) X(vkDestroyImageView) \
    X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) \
    X(vkAllocateMemory) X(vkFreeMemory) X(vkMapMemory) X(vkUnmapMemory) \
    X(vkInvalidateMappedMemoryRanges) \
    X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkAllocateCommandBuffers) \
    X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkResetCommandBuffer) \
    X(vkCreateFence) X(vkDestroyFence) X(vkWaitForFences) X(vkResetFences) X(vkQueueSubmit) \
    X(vkCreateRenderPass) X(vkDestroyRenderPass) X(vkCreateFramebuffer) X(vkDestroyFramebuffer) \
    X(vkCreateShaderModule) X(vkDestroyShaderModule) \
    X(vkCreateDescriptorSetLayout) X(vkDestroyDescriptorSetLayout) \
    X(vkCreateDescriptorPool) X(vkDestroyDescriptorPool) \
    X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkResetDescriptorPool) \
    X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout) \
    X(vkCreateGraphicsPipelines) X(vkDestroyPipeline) \
    X(vkCreateSampler) X(vkDestroySampler) \
    X(vkCmdPipelineBarrier) X(vkCmdClearColorImage) X(vkCmdClearDepthStencilImage) \
    X(vkCmdCopyImageToBuffer) X(vkCmdCopyBufferToImage) X(vkCmdCopyImage) \
    X(vkCmdBeginRenderPass) X(vkCmdEndRenderPass) X(vkCmdBindPipeline) X(vkCmdClearAttachments) \
    X(vkCmdBindVertexBuffers) X(vkCmdBindDescriptorSets) X(vkCmdPushConstants) \
    X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdDraw) \
    X(vkCmdSetStencilReference) X(vkCmdSetDepthBounds) X(vkCmdSetDepthBias) X(vkCmdSetBlendConstants) \
    X(vkCmdBindIndexBuffer) X(vkCmdDrawIndexed) \
    X(vkCreateSemaphore) X(vkDestroySemaphore) X(vkCmdBlitImage)
/* Window-system entry points, loaded only when a window was requested, so a
 * headless run never depends on a driver that can present. */
#define VK_WSI_INSTANCE_FNS(X) \
    X(vkDestroySurfaceKHR) X(vkGetPhysicalDeviceSurfaceSupportKHR) \
    X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) X(vkGetPhysicalDeviceSurfaceFormatsKHR) \
    X(vkGetPhysicalDeviceSurfacePresentModesKHR)
#define VK_WSI_DEVICE_FNS(X) \
    X(vkCreateSwapchainKHR) X(vkDestroySwapchainKHR) X(vkGetSwapchainImagesKHR) \
    X(vkAcquireNextImageKHR) X(vkQueuePresentKHR)

#define VK_DECLARE(name) static PFN_##name p##name;
static PFN_vkGetInstanceProcAddr pvkGetInstanceProcAddr;
VK_GLOBAL_FNS(VK_DECLARE)
VK_INSTANCE_FNS(VK_DECLARE)
VK_DEVICE_FNS(VK_DECLARE)
VK_WSI_INSTANCE_FNS(VK_DECLARE)
VK_WSI_DEVICE_FNS(VK_DECLARE)

/* ---------------------------------------------------------------------------
 * Backend state
 * -------------------------------------------------------------------------*/
typedef struct vk_vertex {
    float pos[4];
    float col[4];
    float uv[2];
} vk_vertex;

typedef struct vk_buffer {
    VkBuffer       buf;
    VkDeviceMemory mem;
    void*          ptr;
    VkDeviceSize   size;
    int            coherent;
} vk_buffer;

typedef struct vk_image {
    VkImage        img;
    VkDeviceMemory mem;
    VkImageView    view;
    /* mnc: a number no other view of this run has. The driver may give a new view the handle of
     * a destroyed one, so what remembers views (vk_set_cached) remembers this. 0: no view. */
    u32            serial;
    /* mnc: a place in a block of texture memory (vk_pool_take): the block's number + 1 and the range. 0: `mem`
     * is the image's own. */
    u32            pool_block;
    VkDeviceSize   pool_from, pool_size;
    /* mnc: the same texels read as sRGB, and its number, once a draw wanted that (vk_eng_srgb_view) */
    VkImageView    srgb;
    u32            srgb_serial;
} vk_image;
static u32 s_view_serial;   /* mnc: the last vk_image.serial given out */
static u32 vk_next_view(void) { return __atomic_add_fetch(&s_view_serial, 1u, __ATOMIC_RELAXED); }   /* mnc: from any thread */

#define VK_SAMPLER_CACHE 32
#define VK_PIPELINE_SLOTS (2 * 2 * 8)   /* ztest x zwrite x compare op */

typedef struct vk_state {
    void*            lib;
    VkInstance       instance;
    VkPhysicalDevice phys;
    VkDevice         device;
    VkQueue          queue;
    u32              queue_family;
    VkPhysicalDeviceMemoryProperties memprops;

    u32              width, height;
    vk_image         color;           /* R8G8B8A8_UNORM                 */
    vk_image         depth;           /* D32_SFLOAT or fallback         */
    VkFormat         depth_format;
    VkImageAspectFlags depth_aspect;  /* DEPTH, plus STENCIL if it has one  */

    VkRenderPass     render_pass;
    VkFramebuffer    framebuffer;
    VkShaderModule   vs, fs;
    VkDescriptorSetLayout set_layout;
    VkDescriptorPool desc_pool;
    VkDescriptorSet  desc_set;
    VkPipelineLayout pipe_layout;
    VkPipeline       pipelines[VK_PIPELINE_SLOTS];
    VkSampler        sampler;

    vk_image         dummy;           /* 1x1 magenta: "nothing bound"    */
    vk_image         tex[RSX_MAX_TEXTURES];   /* decoded guest textures  */
    int              tex_ready[RSX_MAX_TEXTURES];
    /* Guest path only: each unit's sampler, built from its wrap, filter and
     * LOD registers (the fallback path keeps `sampler`, the null backend's
     * nearest + repeat). Cached by register value; VK_NULL_HANDLE = use
     * `sampler`. */
    VkSampler        tex_sampler[RSX_MAX_TEXTURES];
    struct { u64 key; VkSampler s; } samp_cache[VK_SAMPLER_CACHE];
    u32              samp_count;

    vk_buffer        vertices;        /* expanded triangle list          */
    vk_vertex*       cpu_verts;
    size_t           cpu_cap, cpu_count;

    vk_buffer        readback;
    VkCommandPool    pool;
    VkCommandBuffer  cmd;
    VkFence          fence;

    /* A present records and submits on its own pool, command buffer and
     * fences, so its second half can run on a host thread of its own while
     * the FIFO walker records the next frame (rsx_vulkan_backend.h,
     * present_begin/_finish). The queue is shared, and Vulkan wants every
     * vkQueueSubmit / vkQueuePresentKHR / vkDeviceWaitIdle on it externally
     * synchronised: queue_mu. present_mu keeps the present's own objects to
     * one present at a time, which matters when a flip in the command stream
     * presents on the walker's thread while a host thread finishes the last. */
    VkCommandPool    present_pool;
    /* A small ring, so a direct present (PS3RECOMP_VK_DIRECT_PRESENT=1) never
     * waits for the one before it: a slot is reused only once its fence has
     * signalled. A read-back present uses the same ring. */
#define VK_PRESENT_SLOTS 3
    VkCommandBuffer  present_cmds[VK_PRESENT_SLOTS];
    VkFence          present_fences[VK_PRESENT_SLOTS];
    VkSemaphore      present_acquire[VK_PRESENT_SLOTS]; /* direct window presents */
    int              present_busy[VK_PRESENT_SLOTS];    /* submitted, not yet waited */
    u32              present_slot;    /* the slot the last present used        */
    VkCommandBuffer  present_cmd;     /* = present_cmds[present_slot]          */
    VkFence          present_fence;   /* = present_fences[present_slot]        */
    VkFence          window_fence;    /* the blit into the swapchain image     */
    int              present_inflight;/* a read-back present awaiting completion */
    u64              present_direct, present_readback_count;
    int              present_split;   /* inside rsx_vulkan_backend_present_begin */
    int              present_order;   /* the walker's next command buffer waits */
    pthread_mutex_t  queue_mu;
    pthread_mutex_t  present_mu;

    /* Optional window (PS3RECOMP_VK_WINDOW=1). Rendering stays offscreen
     * either way -- readback and the tests are unchanged -- and a present
     * additionally blits the frame into the window's swapchain. */
    int              eng_active;      /* the register-file engine drives us */
    int              bc_ok;           /* textureCompressionBC enabled       */
    int              depth_bounds_ok; /* depthBounds enabled                */
    int              depth_clamp_ok;  /* depthClamp enabled                 */
    int              indep_blend_ok;  /* independentBlend: per-target MRT state */
    u32              max_dim;         /* maxImageDimension2D of the device  */
    u32              anisotropy;      /* mnc: samples along the stretched direction of a texture, 1 = off */
    VkBool32         can_anisotropy;  /* mnc: the device has the feature */
    int              upscaler_ok;     /* mnc: everything rsx_fsr3_create asks for is switched on */
    int              srgb_views_ok;   /* mnc: an image can say which formats its views will have (Vulkan 1.2) */
    int              windowed;
#ifdef _WIN32
    HWND             window;
    int              window_closed;   /* WM_CLOSE or Esc */
    int              fullscreen;      /* borderless, F11 or Alt+Enter */
    WINDOWPLACEMENT  restore;         /* the windowed placement to go back to */
#else
    SDL_Window*      window;
#endif
    const char*      inst_exts[16];
    u32              inst_ext_count;
    VkSurfaceKHR     surface;
    VkSwapchainKHR   swapchain;
    VkExtent2D       sc_extent;
    u32              sc_count;
    VkImage          sc_images[8];
    VkSemaphore      sc_done[8];      /* per image: the present waits on it */
    VkSemaphore      sem_acquire;
    double           hold_seconds;

    const rsx_state* state;           /* live RSX state, for draws       */
    u32              clear_argb;
    u32              last_center;
    u32              presented;
    const char*      dump_path;
    u32              dump_every;       /* write every nth presented frame */
    /* PS3RECOMP_VK_FPS=1: once a second, guest presents and window present
     * calls. Window times are host clock readings when vkQueuePresentKHR
     * returns, not compositor presentation timestamps. present_mu held. */
    int              fps_on;
    MetalFrameRate   fps;
} vk_state;

static vk_state s_vk;

#define VK_LOG(...)  fprintf(stderr, "[RSX vulkan] " __VA_ARGS__)
#define VK_CHECK(call, what)                                               \
    do { VkResult r_ = (call);                                             \
         if (r_ != VK_SUCCESS) {                                           \
             VK_LOG("%s failed (VkResult %d)\n", (what), (int)r_);         \
             return -1; } } while (0)

/* ---------------------------------------------------------------------------
 * Loading
 * -------------------------------------------------------------------------*/
#ifdef _WIN32
static int vk_load_library(void)
{
    s_vk.lib = (void*)LoadLibraryA("vulkan-1.dll");
    if (!s_vk.lib) {
        VK_LOG("no Vulkan loader found (LoadLibrary vulkan-1.dll: error %lu)\n", GetLastError());
        return -1;
    }
    FARPROC entry = GetProcAddress((HMODULE)s_vk.lib, "vkGetInstanceProcAddr");
    memcpy(&pvkGetInstanceProcAddr, &entry, sizeof entry);
    if (!pvkGetInstanceProcAddr) { VK_LOG("vulkan-1.dll has no vkGetInstanceProcAddr\n"); return -1; }
#define LOAD_G(name) \
    if (!(p##name = (PFN_##name)pvkGetInstanceProcAddr(VK_NULL_HANDLE, #name))) \
        { VK_LOG("missing global function " #name "\n"); return -1; }
    VK_GLOBAL_FNS(LOAD_G)
#undef LOAD_G
    return 0;
}
#else
static int vk_load_library(void)
{
    static const char* names[] = { "libvulkan.so.1", "libvulkan.so" };
    for (size_t i = 0; i < sizeof names / sizeof names[0] && !s_vk.lib; i++)
        s_vk.lib = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
    if (!s_vk.lib) {
        VK_LOG("no Vulkan loader found (dlopen libvulkan.so.1: %s)\n", dlerror());
        return -1;
    }
    pvkGetInstanceProcAddr =
        (PFN_vkGetInstanceProcAddr)dlsym(s_vk.lib, "vkGetInstanceProcAddr");
    if (!pvkGetInstanceProcAddr) { VK_LOG("libvulkan has no vkGetInstanceProcAddr\n"); return -1; }
#define LOAD_G(name) \
    if (!(p##name = (PFN_##name)pvkGetInstanceProcAddr(VK_NULL_HANDLE, #name))) \
        { VK_LOG("missing global function " #name "\n"); return -1; }
    VK_GLOBAL_FNS(LOAD_G)
    return 0;
}
#endif

static int vk_load_instance_functions(void)
{
#define LOAD_I(name) \
    if (!(p##name = (PFN_##name)pvkGetInstanceProcAddr(s_vk.instance, #name))) \
        { VK_LOG("missing instance function " #name "\n"); return -1; }
    VK_INSTANCE_FNS(LOAD_I)
    return 0;
}

static int vk_load_wsi_instance_functions(void)
{
    VK_WSI_INSTANCE_FNS(LOAD_I)
    return 0;
}

static int vk_load_device_functions(void)
{
#define LOAD_D(name) \
    if (!(p##name = (PFN_##name)pvkGetDeviceProcAddr(s_vk.device, #name))) \
        { VK_LOG("missing device function " #name "\n"); return -1; }
    VK_DEVICE_FNS(LOAD_D)
    return 0;
}

static int vk_load_wsi_device_functions(void)
{
    VK_WSI_DEVICE_FNS(LOAD_D)
    return 0;
}

/* ---------------------------------------------------------------------------
 * Device selection: PS3RECOMP_VK_DEVICE if set, else the first discrete GPU,
 * else integrated, else anything that is not a CPU rasteriser, else whatever
 * is there (llvmpipe/lavapipe on a GPU-less CI runner).
 * -------------------------------------------------------------------------*/
static int vk_device_rank(VkPhysicalDeviceType t)
{
    switch (t) {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:   return 4;
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return 3;
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:    return 2;
    case VK_PHYSICAL_DEVICE_TYPE_CPU:            return 0;
    default:                                     return 1;
    }
}

static int vk_find_graphics_queue(VkPhysicalDevice pd, u32* family)
{
    u32 n = 0;
    pvkGetPhysicalDeviceQueueFamilyProperties(pd, &n, NULL);
    if (n == 0 || n > 64) return -1;
    VkQueueFamilyProperties props[64];
    pvkGetPhysicalDeviceQueueFamilyProperties(pd, &n, props);
    for (u32 i = 0; i < n; i++) {
        if (!(props[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
        if (s_vk.windowed) {           /* the same queue must also present */
            VkBool32 ok = VK_FALSE;
            if (pvkGetPhysicalDeviceSurfaceSupportKHR(pd, i, s_vk.surface, &ok) != VK_SUCCESS || !ok)
                continue;
        }
        *family = i; return 0;
    }
    return -1;
}

static int vk_has_device_extension(VkPhysicalDevice pd, const char* name)
{
    u32 n = 0;
    if (pvkEnumerateDeviceExtensionProperties(pd, NULL, &n, NULL) != VK_SUCCESS || n == 0) return 0;
    VkExtensionProperties* e = (VkExtensionProperties*)malloc(n * sizeof *e);
    if (!e) return 0;
    int found = 0;
    if (pvkEnumerateDeviceExtensionProperties(pd, NULL, &n, e) == VK_SUCCESS)
        for (u32 i = 0; i < n && !found; i++) found = strcmp(e[i].extensionName, name) == 0;
    free(e);
    return found;
}

static int vk_pick_device(void)
{
    u32 n = 0;
    VK_CHECK(pvkEnumeratePhysicalDevices(s_vk.instance, &n, NULL), "vkEnumeratePhysicalDevices");
    if (n == 0) { VK_LOG("no Vulkan physical devices\n"); return -1; }
    if (n > 16) n = 16;
    VkPhysicalDevice devs[16];
    VK_CHECK(pvkEnumeratePhysicalDevices(s_vk.instance, &n, devs), "vkEnumeratePhysicalDevices");

    int best = -1, best_rank = -1;
    const char* forced = getenv("PS3RECOMP_VK_DEVICE");
    for (u32 i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        pvkGetPhysicalDeviceProperties(devs[i], &p);
        u32 fam;
        int usable = vk_find_graphics_queue(devs[i], &fam) == 0 &&
                     (!s_vk.windowed ||
                      vk_has_device_extension(devs[i], VK_KHR_SWAPCHAIN_EXTENSION_NAME));
        VK_LOG("device %u: %s (type %d, api %u.%u.%u)%s\n", i, p.deviceName,
               (int)p.deviceType, VK_API_VERSION_MAJOR(p.apiVersion),
               VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion),
               usable ? "" : (s_vk.windowed ? " -- cannot present to the window"
                                            : " -- no graphics queue"));
        if (!usable) continue;
        if (forced) {
            if ((u32)atoi(forced) == i) { best = (int)i; break; }
            continue;
        }
        int rank = vk_device_rank(p.deviceType);
        if (rank > best_rank) { best = (int)i; best_rank = rank; }
    }
    if (best < 0) {
        if (forced) VK_LOG("PS3RECOMP_VK_DEVICE=%s is not a usable device\n", forced);
        else        VK_LOG("no device with a graphics queue\n");
        return -1;
    }
    s_vk.phys = devs[best];
    vk_find_graphics_queue(s_vk.phys, &s_vk.queue_family);
    pvkGetPhysicalDeviceMemoryProperties(s_vk.phys, &s_vk.memprops);
    VkPhysicalDeviceProperties p;
    pvkGetPhysicalDeviceProperties(s_vk.phys, &p);
    /* Vulkan guarantees 4096; the engine's targets and textures may use what
     * the device really has (a title's 4608-wide target on RADV). */
    s_vk.max_dim = p.limits.maxImageDimension2D >= 4096u ? p.limits.maxImageDimension2D : 4096u;
    VK_LOG("using device %d: %s\n", best, p.deviceName);
    return 0;
}

/* ---------------------------------------------------------------------------
 * Memory, images, buffers
 * -------------------------------------------------------------------------*/
static int vk_find_memory_type(u32 type_bits, VkMemoryPropertyFlags want, u32* out)
{
    for (u32 i = 0; i < s_vk.memprops.memoryTypeCount; i++)
        if ((type_bits & (1u << i)) &&
            (s_vk.memprops.memoryTypes[i].propertyFlags & want) == want) {
            *out = i; return 0;
        }
    return -1;
}

/* mnc: memory for sampled textures (rsx_memory_pool.h). Each used to have memory of its own. The driver
 * calls for that held single frames up for 30 to 90 ms in Midnight Club LA while a street streamed in: most of
 * it in vkFreeMemory, called for the textures of the street behind. The blocks stay until the device goes. */
#define VK_POOL_BLOCK_BYTES ((VkDeviceSize)64 << 20)
#define VK_POOL_MAX_BLOCKS  64u
#define VK_POOL_LARGEST     (VK_POOL_BLOCK_BYTES / 4)   /* a larger texture gets its own memory */
#define VK_POOL_FIRST       8u   /* blocks made at the first texture, while the game loads */
static struct {
    pthread_mutex_t mutex;   /* textures are made and released on the walker's thread and its draw helper */
    u32             count;
    struct { VkDeviceMemory mem; u32 type; rsx_pool_block ranges; } block[VK_POOL_MAX_BLOCKS];
} s_pool = { .mutex = PTHREAD_MUTEX_INITIALIZER };

/* One more block of a memory type. Returns 0 on success. The caller holds the mutex. */
static int vk_pool_grow(u32 type)
{
    if (s_pool.count == VK_POOL_MAX_BLOCKS) return -1;
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = VK_POOL_BLOCK_BYTES, .memoryTypeIndex = type };
    if (rsx_pool_init(&s_pool.block[s_pool.count].ranges, VK_POOL_BLOCK_BYTES)) return -1;
    if (pvkAllocateMemory(s_vk.device, &mai, NULL, &s_pool.block[s_pool.count].mem) != VK_SUCCESS) {
        rsx_pool_release(&s_pool.block[s_pool.count].ranges);
        return -1;
    }
    s_pool.block[s_pool.count++].type = type;
    return 0;
}

/* Finds a place for an image and notes it there, block memory included. Returns 0 on success; the caller
 * allocates memory of its own otherwise. */
static int vk_pool_take(vk_image* im, const VkMemoryRequirements* req, u32 type)
{
    static int off = -1;   /* PS3RECOMP_VK_TEXTURE_POOL=0: memory of its own for every texture, to compare */
    if (off < 0) { const char* e = getenv("PS3RECOMP_VK_TEXTURE_POOL"); off = e && *e == '0'; }
    if (off || req->size > VK_POOL_LARGEST) return -1;
    int rc = -1;
    pthread_mutex_lock(&s_pool.mutex);
    if (!s_pool.count)
        while (s_pool.count < VK_POOL_FIRST && vk_pool_grow(type) == 0) {}
    for (u32 pass = 0; pass < 2 && rc; pass++) {
        for (u32 i = 0; i < s_pool.count && rc; i++) {
            uint64_t from;
            if (s_pool.block[i].type != type ||
                rsx_pool_take(&s_pool.block[i].ranges, req->size, req->alignment, &from)) continue;
            im->mem = s_pool.block[i].mem;
            im->pool_block = i + 1;
            im->pool_from = from;
            im->pool_size = req->size;
            rc = 0;
        }
        if (rc && !pass) {
            if (vk_pool_grow(type)) break;
            VK_LOG("texture memory: %u blocks of %u MB\n", s_pool.count, (u32)(VK_POOL_BLOCK_BYTES >> 20));
        }
    }
    pthread_mutex_unlock(&s_pool.mutex);
    return rc;
}

/* Gives an image's memory back, wherever it came from. No batch may use the image any more. */
static void vk_image_memory_free(const vk_image* im)
{
    if (im->pool_block) {
        pthread_mutex_lock(&s_pool.mutex);
        rsx_pool_give(&s_pool.block[im->pool_block - 1].ranges, im->pool_from, im->pool_size);
        pthread_mutex_unlock(&s_pool.mutex);
    } else if (im->mem) {
        pvkFreeMemory(s_vk.device, im->mem, NULL);
    }
}

/* The device goes: the blocks with it. */
static void vk_pool_shutdown(void)
{
    for (u32 i = 0; i < s_pool.count; i++) {
        pvkFreeMemory(s_vk.device, s_pool.block[i].mem, NULL);
        rsx_pool_release(&s_pool.block[i].ranges);
    }
    s_pool.count = 0;
}

#include "rsx_vk_texture_gamma.h"   /* mnc */

/* mnc: lets an image that draws read have a view with the sRGB format too. The list says that there will be no other, so
 * the GPU's compression of what it draws stays on. `list` and `formats` have to last until the image is made. */
static void vk_srgb_allow(VkImageCreateInfo* image, VkImageFormatListCreateInfo* list, VkFormat formats[2])
{
    formats[0] = image->format;
    formats[1] = vk_srgb_format(image->format);
    if (!s_vk.srgb_views_ok || formats[1] == VK_FORMAT_UNDEFINED || !(image->usage & VK_IMAGE_USAGE_SAMPLED_BIT)) return;
    *list = (VkImageFormatListCreateInfo){ .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO,
                                           .viewFormatCount = 2, .pViewFormats = formats };
    image->flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    image->pNext = list;
}

static int vk_create_image_levels(vk_image* im, VkFormat fmt, u32 w, u32 h, u32 levels,
                                  VkImageUsageFlags usage, VkImageAspectFlags aspect)
{
    if (!levels) levels = 1;
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = fmt, .extent = { w, h, 1 }, .mipLevels = levels, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkImageFormatListCreateInfo list;   /* mnc */
    VkFormat formats[2];
    vk_srgb_allow(&ici, &list, formats);
    VK_CHECK(pvkCreateImage(s_vk.device, &ici, NULL, &im->img), "vkCreateImage");
    VkMemoryRequirements req;
    pvkGetImageMemoryRequirements(s_vk.device, im->img, &req);
    u32 type;
    if (vk_find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type) &&
        vk_find_memory_type(req.memoryTypeBits, 0, &type)) {
        VK_LOG("no memory type for an image\n"); return -1;
    }
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = req.size, .memoryTypeIndex = type };
    VK_CHECK(pvkAllocateMemory(s_vk.device, &mai, NULL, &im->mem), "vkAllocateMemory(image)");
    VK_CHECK(pvkBindImageMemory(s_vk.device, im->img, im->mem, 0), "vkBindImageMemory");
    VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = im->img,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt,
        .subresourceRange = { aspect, 0, levels, 0, 1 },
    };
    VK_CHECK(pvkCreateImageView(s_vk.device, &vci, NULL, &im->view), "vkCreateImageView");
    im->serial = vk_next_view();   /* mnc */
    return 0;
}

static int vk_create_image(vk_image* im, VkFormat fmt, u32 w, u32 h,
                           VkImageUsageFlags usage, VkImageAspectFlags aspect)
{
    return vk_create_image_levels(im, fmt, w, h, 1, usage, aspect);
}

static void vk_present_wait_gpu(void);
static double vk_now_seconds(void);

/* VK_DRAW_BATCH (vk_eng_draw): draws recorded into s_vk.cmd and not yet
 * submitted. Anything that records other work, destroys an object or reads
 * results flushes them first, so everything else keeps the invariant that
 * all earlier work has completed. */
static u32 s_eb_pending;
static void vk_eng_flush_at(int line);
#define vk_eng_flush() vk_eng_flush_at(__LINE__)   /* mnc: the line is for vk_wait_count */
static void vk_eng_flush_async(void);   /* mnc: see its definition */
static void vk_eb_wait_in_flight(void);
/* mnc: a render pass vk_eng_draw left open on s_vk.cmd so the next batched draw
 * into the same framebuffer can join it. Every other recording ends it first. */
static struct { int open; VkRenderPass rp; VkFramebuffer fb; u32 w, h; } s_rp;
static void vk_rp_close(void);
static int vk_eb_active(void);       /* batching decided on and on */
static u32 vk_eb_max(void);
static void vk_eb_recorded(void);   /* one more command in the open batch */
static u32 s_eb_batch = 1;   /* mnc: counts the batches: what lies in the rings is there until the one it was written for ends */
static void vk_eb_release(void);    /* engine shutdown: rings and pool */
static void vk_mesh_release(void);  /* mnc: the mesh buffer (vk_eng_mesh_space) */
static void vk_sets_release(void);  /* mnc: the kept descriptor sets (vk_set_cached) */
static void vk_sets_forget_samplers(void);
static void vk_eng_drop_samplers(void);
/* mnc: textures released while the GPU may still sample them; see vk_retire_image. */
static void vk_retire_image(vk_image* im);
static void vk_retired_free(u32 list);
static void vk_later_finish(u32 list);   /* mnc: small read-backs waiting for the same batch */
static int vk_eb_still_there(u32 batch);
static void vk_eb_wait_batch(u32 batch);
/* mnc: sets of rings, descriptor pool, command buffer and fence besides the one being recorded; see
 * vk_eng_flush_async. */
#define VK_EB_SPARES 5u
/* mnc: as many batches can be executing while the next one is recorded. The other sets are for what is read once
 * more by a later batch than its own (vk_eb_still_there). */
#define VK_EB_RUNNING 3u
/* mnc: list 0 waits for the batch being recorded, list i + 1 for the one last submitted from spare set i */
enum { VK_RETIRED_PENDING, VK_RETIRED_SUBMITTED, VK_RETIRED_LISTS = VK_RETIRED_SUBMITTED + VK_EB_SPARES };
static int vk_eb_upload(VkImage img, VkBufferImageCopy* region, const void* src, size_t tight,
                        u32 rows, u32 row_bytes);   /* -2: not batched, do it the old way */
/* mnc: new textures, brought over ahead of the batch; see s_fill. */
static int vk_fill_image(VkImage img);
static int vk_fill_level(VkImage img, const VkBufferImageCopy* region, const void* src, size_t tight,
                         u32 rows, u32 row_bytes);
static u32 vk_fill_end(VkCommandBuffer* cmds);
static int vk_fill_waiting(void);
static void vk_fill_lock(void);
static void vk_fill_unlock(void);

static int vk_rp_merge_on(void)
{
    static int s_on = -1;
    if (s_on < 0) { const char* e = getenv("PS3RECOMP_VK_RP_MERGE"); s_on = !(e && *e == '0'); }
    return s_on;
}
static void vk_rp_close(void)
{
    if (!s_rp.open) return;
    pvkCmdEndRenderPass(s_vk.cmd);
    s_rp.open = 0;
}

static void vk_destroy_image(vk_image* im)
{
    vk_rp_close();   /* mnc: end a merged render pass first (vk_eng_draw) */
    vk_eng_flush();
    /* Never under a present's copy that may still read it. */
    if (im->img) vk_present_wait_gpu();
    if (im->view) pvkDestroyImageView(s_vk.device, im->view, NULL);
    if (im->srgb) pvkDestroyImageView(s_vk.device, im->srgb, NULL);   /* mnc */
    if (im->img)  pvkDestroyImage(s_vk.device, im->img, NULL);
    vk_image_memory_free(im);
    memset(im, 0, sizeof *im);
}

/* mnc: memory of a graphics card that the CPU can write directly, all of it (resizable BAR). The rings with the vertices
 * and constants of each draw used to be in system memory, where the card fetches them over PCIe, and waits a microsecond
 * for the constants of a draw. Not where the GPU shares the system's memory: there is no difference. Not into a
 * window of only 256 MB either: others need that too. PS3RECOMP_VK_RINGS=system keeps them out. */
static int vk_card_memory_type(u32 type_bits, u32* type)
{
    static int s_asked = -1;
    if (s_asked < 0) {
        const char* const rings = getenv("PS3RECOMP_VK_RINGS");
        VkPhysicalDeviceProperties device;
        pvkGetPhysicalDeviceProperties(s_vk.phys, &device);
        s_asked = device.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU && !(rings && !strcmp(rings, "system"));
    }
    if (!s_asked || vk_find_memory_type(type_bits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                   VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, type)) return -1;
    return s_vk.memprops.memoryHeaps[s_vk.memprops.memoryTypes[*type].heapIndex].size >= ((VkDeviceSize)2 << 30) ? 0 : -1;
}

static int vk_create_host_buffer(vk_buffer* b, VkDeviceSize size, VkBufferUsageFlags usage)
{
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                               .size = size, .usage = usage,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VK_CHECK(pvkCreateBuffer(s_vk.device, &bci, NULL, &b->buf), "vkCreateBuffer");
    VkMemoryRequirements req;
    pvkGetBufferMemoryRequirements(s_vk.device, b->buf, &req);
    u32 type;
    const VkMemoryPropertyFlags vis = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    const VkMemoryPropertyFlags coh = vis | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    /* A buffer the GPU only copies into is one the CPU reads back, and the
     * first coherent type is usually write-combined and uncached (RADV's
     * GTT): there the readback memcpy was 82% of the FIFO thread's time in
     * Twisted Metal. Take a cached type for it when there is one; reads
     * invalidate, so a non-coherent one is fine. */
    const VkMemoryPropertyFlags cached = vis | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    const int readback = usage == VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    /* mnc: what the shaders read goes into the card's own memory if the CPU can write there */
    const VkBufferUsageFlags by_shaders = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    if ((usage & by_shaders) && vk_card_memory_type(req.memoryTypeBits, &type) == 0) b->coherent = 1;
    else if (readback && vk_find_memory_type(req.memoryTypeBits, cached | coh, &type) == 0) b->coherent = 1;
    else if (readback && vk_find_memory_type(req.memoryTypeBits, cached, &type) == 0) b->coherent = 0;
    else if (vk_find_memory_type(req.memoryTypeBits, coh, &type) == 0) b->coherent = 1;
    else if (vk_find_memory_type(req.memoryTypeBits, vis, &type) == 0) b->coherent = 0;
    else { VK_LOG("no host-visible memory for a buffer\n"); return -1; }
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = req.size, .memoryTypeIndex = type };
    VK_CHECK(pvkAllocateMemory(s_vk.device, &mai, NULL, &b->mem), "vkAllocateMemory(buffer)");
    VK_CHECK(pvkBindBufferMemory(s_vk.device, b->buf, b->mem, 0), "vkBindBufferMemory");
    VK_CHECK(pvkMapMemory(s_vk.device, b->mem, 0, VK_WHOLE_SIZE, 0, &b->ptr), "vkMapMemory");
    b->size = size;
    return 0;
}

/* A buffer only the GPU touches (copies through it stay in VRAM). */
static int vk_create_device_buffer(vk_buffer* b, VkDeviceSize size, VkBufferUsageFlags usage)
{
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                               .size = size, .usage = usage,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VK_CHECK(pvkCreateBuffer(s_vk.device, &bci, NULL, &b->buf), "vkCreateBuffer");
    VkMemoryRequirements req;
    pvkGetBufferMemoryRequirements(s_vk.device, b->buf, &req);
    u32 type;
    if (vk_find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type) &&
        vk_find_memory_type(req.memoryTypeBits, 0, &type)) { VK_LOG("no memory for a device buffer\n"); return -1; }
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = req.size, .memoryTypeIndex = type };
    VK_CHECK(pvkAllocateMemory(s_vk.device, &mai, NULL, &b->mem), "vkAllocateMemory(device buffer)");
    VK_CHECK(pvkBindBufferMemory(s_vk.device, b->buf, b->mem, 0), "vkBindBufferMemory");
    b->ptr = NULL; b->coherent = 0; b->size = size;
    return 0;
}

static void vk_destroy_buffer(vk_buffer* b)
{
    vk_eng_flush();
    if (b->ptr) pvkUnmapMemory(s_vk.device, b->mem);
    if (b->buf) pvkDestroyBuffer(s_vk.device, b->buf, NULL);
    if (b->mem) pvkFreeMemory(s_vk.device, b->mem, NULL);
    memset(b, 0, sizeof *b);
}

/* Host writes to non-coherent memory need a flush; there is no
 * vkFlushMappedMemoryRanges loaded, so writes only ever go to coherent
 * buffers (every desktop/L4T driver exposes one). Reads invalidate. */
static void vk_invalidate(vk_buffer* b)
{
    if (b->coherent) return;
    VkMappedMemoryRange r = { .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
                              .memory = b->mem, .offset = 0, .size = VK_WHOLE_SIZE };
    pvkInvalidateMappedMemoryRanges(s_vk.device, 1, &r);
}

/* ---------------------------------------------------------------------------
 * One-shot command submission
 *
 * The queue is shared with the present (see present_mu in vk_state), so every
 * operation on it goes through these.
 * -------------------------------------------------------------------------*/
static VkResult vk_queue_submit(const VkSubmitInfo* si, VkFence fence)
{
    pthread_mutex_lock(&s_vk.queue_mu);
    const VkResult r = pvkQueueSubmit(s_vk.queue, 1, si, fence);
    pthread_mutex_unlock(&s_vk.queue_mu);
    return r;
}

static VkResult vk_queue_present(const VkPresentInfoKHR* pi)
{
    pthread_mutex_lock(&s_vk.queue_mu);
    const VkResult r = pvkQueuePresentKHR(s_vk.queue, pi);
    pthread_mutex_unlock(&s_vk.queue_mu);
    return r;
}

static void vk_device_idle(void)
{
    if (!s_vk.device || !pvkDeviceWaitIdle) return;
    pthread_mutex_lock(&s_vk.queue_mu);
    pvkDeviceWaitIdle(s_vk.device);
    pthread_mutex_unlock(&s_vk.queue_mu);
}

#include "rsx_vk_gpu_times.h"   /* mnc */

/* A full execution and memory dependency on everything submitted before
 * this command buffer, the present's copy included. */
static void vk_cmd_after_everything(VkCommandBuffer cb)
{
    vk_rp_close();   /* mnc: end a merged render pass first (vk_eng_draw) */
    if (cb == s_vk.cmd) vk_gt_mark("barriers", 0, 0);   /* mnc */
    VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                           .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                           .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT };
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
}

static int vk_begin(void)
{
    vk_rp_close();   /* mnc: end a merged render pass first (vk_eng_draw) */
    /* mnc: only a pending batch is flushed here. A batch still executing (asynchronous flush,
     * see vk_eng_flush_async) is left to run: this command buffer is the other one of the pair. */
    if (s_eb_pending) vk_eng_flush();
    VK_CHECK(pvkResetCommandBuffer(s_vk.cmd, 0), "vkResetCommandBuffer");
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    VK_CHECK(pvkBeginCommandBuffer(s_vk.cmd, &bi), "vkBeginCommandBuffer");
    vk_gt_batch_begins();   /* mnc */
    /* A present's copy may still be reading the surface this frame is about
     * to draw over: order everything here after it. Set only by a present,
     * which never runs alongside the walker's recording. */
    if (s_vk.present_order) { vk_cmd_after_everything(s_vk.cmd); s_vk.present_order = 0; }
    return 0;
}

/* mnc: rsx_draw_backend.set_submit_hook: called before anything recorded is submitted, for the
 * vertices of draws that vk_eng_draw_later recorded without them */
static void (*s_eng_submit_hook)(void);

/* mnc: how long the walker waited for the GPU, by the line that asked for it. Goes into the log with
 * the draw batching figures (vk_wait_log). */
static struct { int line; u32 count; double seconds; } s_waits[32];

static void vk_wait_count(int line, double since)
{
    const double took = vk_now_seconds() - since;
    for (u32 i = 0; i < 32u; i++) {
        if (s_waits[i].line && s_waits[i].line != line) continue;
        s_waits[i].line = line;
        s_waits[i].count++;
        s_waits[i].seconds += took;
        return;
    }
}

static void vk_wait_log(void)
{
    char text[512] = "";
    size_t at = 0;
    for (u32 i = 0; i < 32u && s_waits[i].line && at < sizeof text - 48u; i++)
        at += (size_t)snprintf(text + at, sizeof text - at, " %d: %u x %.2f ms", s_waits[i].line, s_waits[i].count,
                               1000.0 * s_waits[i].seconds / s_waits[i].count);
    VK_LOG("waits for the GPU by line:%s\n", text);
    memset(s_waits, 0, sizeof s_waits);
}

/* mnc: `line` for vk_wait_count: every caller goes through the macro below */
static int vk_submit_and_wait_locked(int line)   /* between vk_fill_lock and vk_fill_unlock */
{
    vk_gt_batch_ends();   /* mnc */
    VK_CHECK(pvkEndCommandBuffer(s_vk.cmd), "vkEndCommandBuffer");
    VkCommandBuffer cmds[2];
    const u32 filled = vk_fill_end(cmds);   /* mnc: new textures go first */
    cmds[filled] = s_vk.cmd;
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                        .commandBufferCount = filled + 1u, .pCommandBuffers = cmds };
    VK_CHECK(pvkResetFences(s_vk.device, 1, &s_vk.fence), "vkResetFences");
    VK_CHECK(vk_queue_submit(&si, s_vk.fence), "vkQueueSubmit");
    const double wait_start = vk_now_seconds();
    VK_CHECK(pvkWaitForFences(s_vk.device, 1, &s_vk.fence, VK_TRUE, UINT64_MAX), "vkWaitForFences");
    vk_wait_count(line, wait_start);
    /* mnc: a batch submitted without a wait ran before this one on the same queue, so it is
     * complete too; this collects its fence. After any waited submission nothing is in flight. */
    vk_eb_wait_in_flight();
    vk_retired_free(VK_RETIRED_PENDING);
    return 0;
}

static int vk_submit_and_wait_at(int line)
{
    if (s_eng_submit_hook) s_eng_submit_hook();   /* mnc */
    vk_rp_close();   /* mnc: end a merged render pass first (vk_eng_draw) */
    vk_fill_lock();
    const int rc = vk_submit_and_wait_locked(line);
    vk_fill_unlock();
    return rc;
}
#define vk_submit_and_wait() vk_submit_and_wait_at(__LINE__)

/* Order this command buffer's use of an image after everything submitted
 * before it; from UNDEFINED it is also the one-time move to GENERAL. */
static void vk_barrier_image_on(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect,
                                VkImageLayout old_layout)
{
    vk_rp_close();   /* mnc: end a merged render pass first (vk_eng_draw) */
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        .oldLayout = old_layout, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img,
        .subresourceRange = { aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS },
    };
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

static void vk_barrier_image(VkImage img, VkImageAspectFlags aspect, VkImageLayout old_layout)
{
    vk_barrier_image_on(s_vk.cmd, img, aspect, old_layout);
}

/* ---------------------------------------------------------------------------
 * Texture unit 0
 * -------------------------------------------------------------------------*/
static void vk_write_texture_descriptor(void)
{
    VkDescriptorImageInfo ii = { .sampler = s_vk.sampler,
                                 .imageView = s_vk.tex_ready[0] ? s_vk.tex[0].view
                                                                : s_vk.dummy.view,
                                 .imageLayout = VK_IMAGE_LAYOUT_GENERAL };
    VkWriteDescriptorSet w = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                               .dstSet = s_vk.desc_set, .dstBinding = 0,
                               .descriptorCount = 1,
                               .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                               .pImageInfo = &ii };
    pvkUpdateDescriptorSets(s_vk.device, 1, &w, 0, NULL);
}

/* Replace *dst with an RGBA8 image of `nlv` levels: level m is lw[m] x lh[m]
 * texels, tightly packed, the levels one after another in `rgba`. */
static int vk_upload_texture_levels(vk_image* dst, const u8* rgba,
                                    const u32* lw, const u32* lh, u32 nlv)
{
    vk_rp_close();   /* mnc: end a merged render pass first (vk_eng_draw) */
    VkBufferImageCopy regions[RSX_MAX_TEXTURE_LEVELS];
    if (!nlv || nlv > RSX_MAX_TEXTURE_LEVELS) return -1;
    VkDeviceSize total = 0;
    for (u32 m = 0; m < nlv; m++) {
        regions[m] = (VkBufferImageCopy){
            .bufferOffset = total,
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, m, 0, 1 },
            .imageExtent = { lw[m], lh[m], 1 },
        };
        total += (VkDeviceSize)lw[m] * lh[m] * 4u;
    }
    vk_buffer staging = {0};
    if (vk_create_host_buffer(&staging, total, VK_BUFFER_USAGE_TRANSFER_SRC_BIT) ||
        !staging.coherent) {
        vk_destroy_buffer(&staging); return -1;
    }
    memcpy(staging.ptr, rgba, (size_t)total);

    vk_image fresh = {0};
    if (vk_create_image_levels(&fresh, VK_FORMAT_R8G8B8A8_UNORM, lw[0], lh[0], nlv,
                               VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                               VK_IMAGE_ASPECT_COLOR_BIT)) {
        vk_destroy_image(&fresh); vk_destroy_buffer(&staging); return -1;
    }
    int rc = vk_begin();
    if (!rc) {
        vk_barrier_image(fresh.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
        pvkCmdCopyBufferToImage(s_vk.cmd, staging.buf, fresh.img, VK_IMAGE_LAYOUT_GENERAL,
                                nlv, regions);
        rc = vk_submit_and_wait();
    }
    vk_destroy_buffer(&staging);
    if (rc) { vk_destroy_image(&fresh); return -1; }

    vk_destroy_image(dst);          /* idle: every submission is waited on */
    *dst = fresh;
    return 0;
}

static int vk_upload_texture(vk_image* dst, const u8* rgba, u32 w, u32 h)
{
    return vk_upload_texture_levels(dst, rgba, &w, &h, 1);
}

/* NV4097_SET_TEXTURE_ADDRESS wrap field, one per axis -- the table the Metal
 * backend and the live draw engine use: 1 WRAP, 2 MIRROR, 3 CLAMP_TO_EDGE,
 * 4 BORDER, 5 CLAMP, 6..8 MIRROR_ONCE. Vulkan 1.0 has MIRROR_CLAMP_TO_EDGE
 * only behind an extension, so the MIRROR_ONCE family clamps to edge here --
 * exact for texcoords in [0,1], the mirrored half is what is lost. */
static VkSamplerAddressMode vk_gcm_wrap(u32 w)
{
    switch (w & 0xFu) {
    case 1:  return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case 2:  return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 4:  return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;      /* 3, 5..8, unset */
    }
}

/* A unit's sampler from its registers, decoded as the Metal backend's
 * samp_slot_for does: SET_TEXTURE_FILTER min at [18:16] (1 NEAREST,
 * 2 LINEAR, 3..6 the four nearest/linear x nearest/linear-mip pairs), mag at
 * [26:24]; SET_TEXTURE_CONTROL0 max LOD at [18:7], min LOD at [30:19], 4.8
 * fixed point. The LOD bias (FILTER [12:0]) is not applied, as in Metal.
 * VK_NULL_HANDLE on failure: the caller falls back to `sampler`. */
static VkSampler vk_unit_sampler(const rsx_texture_state* t)
{
    const u32 minf = (t->filter >> 16) & 7u, magf = (t->filter >> 24) & 7u;
    const u32 lod  = (t->control0 >> 7) & 0xFFFFFFu;       /* max then min LOD */
    const u64 key  = (u64)minf | ((u64)magf << 3)
                   | ((u64)(t->address & 0x000F0F0Fu) << 6) | ((u64)lod << 26);
    for (u32 i = 0; i < s_vk.samp_count; i++)
        if (s_vk.samp_cache[i].key == key) return s_vk.samp_cache[i].s;
    if (s_vk.samp_count >= VK_SAMPLER_CACHE) return VK_NULL_HANDLE;

    const int mip_present = (minf >= 3);
    const int mip_linear  = (minf == 5 || minf == 6);
    /* A min filter with no mip term samples level 0 only: pin the range. */
    const float min_lod = (float)((t->control0 >> 19) & 0xFFFu) / 256.0f;
    float max_lod = mip_present ? (float)((t->control0 >> 7) & 0xFFFu) / 256.0f : 0.0f;
    if (max_lod < min_lod) max_lod = min_lod;
    VkSamplerCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = (magf == 2) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .minFilter = (minf == 2 || minf == 4 || minf == 6) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .mipmapMode = mip_linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = vk_gcm_wrap(t->address),
        .addressModeV = vk_gcm_wrap(t->address >> 8),
        .addressModeW = vk_gcm_wrap(t->address >> 16),
        .minLod = min_lod, .maxLod = max_lod,
        .borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK,
    };
    VkSampler smp = VK_NULL_HANDLE;
    if (pvkCreateSampler(s_vk.device, &sci, NULL, &smp) != VK_SUCCESS) return VK_NULL_HANDLE;
    s_vk.samp_cache[s_vk.samp_count].key = key;
    s_vk.samp_cache[s_vk.samp_count].s   = smp;
    s_vk.samp_count++;
    return smp;
}

/* One level of a guest texture into tightly packed RGBA8, with the null
 * backend's decode (rsx_null_backend.c, nullsw_bind_texture): formats that
 * decode to fewer than four bytes are splayed, alpha forced opaque. */
static int vk_decode_level_rgba8(u8* dst, const u8* src, u32 w, u32 h,
                                 const rsx_tex_layout* tl)
{
    const u32 pitch = w * 4u;
    if (tl->fmt == RSX_TEXFMT_R8G8B8A8) {
        rsx_texture_decode(dst, pitch, src, w, h, tl, rsx_texture_argb_is_rgba());
        return 0;
    }
    const u32 srcp = tl->row_bytes;
    u8* tmp = (u8*)malloc((size_t)srcp * h);
    if (!tmp) return -1;
    rsx_texture_decode(tmp, srcp, src, w, h, tl, 0);
    for (u32 y = 0; y < h; y++)
        for (u32 x = 0; x < w; x++) {
            const u8* sp = tmp + (size_t)y * srcp + (size_t)x * tl->bytes_per_texel;
            u8* dp = dst + (size_t)y * pitch + (size_t)x * 4u;
            dp[0] = sp[0];
            dp[1] = tl->bytes_per_texel > 1 ? sp[1] : sp[0];
            dp[2] = tl->bytes_per_texel > 2 ? sp[2] : sp[0];
            dp[3] = 255;
        }
    free(tmp);
    return 0;
}

/* Unit `unit` has nothing usable bound. The fallback path's descriptor only
 * ever shows unit 0, so only that one needs rewriting. */
static void vk_tex_off(u32 unit)
{
    s_vk.tex_ready[unit] = 0;
    s_vk.tex_sampler[unit] = VK_NULL_HANDLE;
    if (unit == 0) vk_write_texture_descriptor();
}

/* Same decode as the headless null backend (rsx_null_backend.c,
 * nullsw_bind_texture), so both backends sample identical texels. */
static void vk_cb_bind_texture(void* ud, u32 unit, const rsx_texture_state* t)
{
    (void)ud;
    if (unit >= RSX_MAX_TEXTURES || !t || !s_vk.device) return;
    if (!(t->control0 & 0x80000000u) || !t->offset) { vk_tex_off(unit); return; }

    u32 w = (t->image_rect >> 16) & 0xFFFFu;
    u32 h =  t->image_rect        & 0xFFFFu;
    if (!w || !h || w > 4096u || h > 4096u) { vk_tex_off(unit); return; }

    u32 ea = cellGcmResolveLocated((t->format & 3u) == 1u, t->offset);
    if (!vm_base || ea == 0xFFFFFFFFu) { vk_tex_off(unit); return; }
    const u32 fmt = (t->format >> 8) & 0xFFu;

    /* The whole mip chain, as the Metal backend reads it: SET_TEXTURE_FORMAT's
     * level count above bit 15 and SET_TEXTURE_CONTROL3's row pitch, laid out
     * by the shared rsx_texture_mip_chain() (which clamps the count to what
     * the dimensions allow). Cube maps are not handled yet: face 0 only. */
    const u32 levels    = (t->format >> 16) & 0xFFFFu;
    const u32 row_pitch = t->control3 & 0xFFFFFu;
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    const u32 nlv = rsx_texture_mip_chain(fmt, w, h, levels, row_pitch, lv);
    if (!nlv || lv[0].tl.compressed) { vk_tex_off(unit); return; }   /* no BC path yet */

    size_t total = 0, off[RSX_MAX_TEXTURE_LEVELS];
    u32 lw[RSX_MAX_TEXTURE_LEVELS], lh[RSX_MAX_TEXTURE_LEVELS];
    for (u32 m = 0; m < nlv; m++) {
        off[m] = total;
        lw[m] = lv[m].w; lh[m] = lv[m].h;
        total += (size_t)lv[m].w * lv[m].h * 4u;
    }
    u8* buf = (u8*)malloc(total);
    if (!buf) { vk_tex_off(unit); return; }
    for (u32 m = 0; m < nlv; m++)
        if (vk_decode_level_rgba8(buf + off[m], vm_base + ea + lv[m].offset,
                                  lv[m].w, lv[m].h, &lv[m].tl)) {
            free(buf); vk_tex_off(unit); return;
        }
    s_vk.tex_ready[unit] = vk_upload_texture_levels(&s_vk.tex[unit], buf, lw, lh, nlv) == 0;
    free(buf);
    s_vk.tex_sampler[unit] = s_vk.tex_ready[unit] ? vk_unit_sampler(t) : VK_NULL_HANDLE;
    if (unit == 0) vk_write_texture_descriptor();
}

/* ---------------------------------------------------------------------------
 * Render pass, framebuffer, pipelines
 * -------------------------------------------------------------------------*/
static int vk_pick_depth_format(void)
{
    /* With stencil first -- titles use it for shadows, reflections and UI
     * masks -- and D32 first within each group: a D32 depth aspect copies out
     * as 32-bit floats, which is what depth snapshots are built from. */
    static const VkFormat candidates[] = {
        VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_D24_UNORM_S8_UINT,
        VK_FORMAT_D32_SFLOAT, VK_FORMAT_X8_D24_UNORM_PACK32, VK_FORMAT_D16_UNORM
    };
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT |
                                      VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    for (size_t i = 0; i < sizeof candidates / sizeof candidates[0]; i++) {
        VkFormatProperties fp;
        pvkGetPhysicalDeviceFormatProperties(s_vk.phys, candidates[i], &fp);
        if ((fp.optimalTilingFeatures & need) == need) {
            s_vk.depth_format = candidates[i]; goto chosen;
        }
    }
    /* TRANSFER_DST is a 1.1 format feature bit; 1.0 drivers may not report
     * it although clears work. Retry on the attachment bit alone. */
    for (size_t i = 0; i < sizeof candidates / sizeof candidates[0]; i++) {
        VkFormatProperties fp;
        pvkGetPhysicalDeviceFormatProperties(s_vk.phys, candidates[i], &fp);
        if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
            s_vk.depth_format = candidates[i]; goto chosen;
        }
    }
    VK_LOG("no usable depth format\n");
    return -1;
chosen:
    s_vk.depth_aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    if (s_vk.depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT ||
        s_vk.depth_format == VK_FORMAT_D24_UNORM_S8_UINT)
        s_vk.depth_aspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
    return 0;
}

static int vk_create_render_pass(void)
{
    VkAttachmentDescription att[2] = {
        { .format = VK_FORMAT_R8G8B8A8_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT,
          .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
          .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
          .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
          .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL },
        { .format = s_vk.depth_format, .samples = VK_SAMPLE_COUNT_1_BIT,
          .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
          .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD,     /* ignored without stencil */
          .stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE,
          .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL },
    };
    VkAttachmentReference cref = { 0, VK_IMAGE_LAYOUT_GENERAL };
    VkAttachmentReference dref = { 1, VK_IMAGE_LAYOUT_GENERAL };
    VkSubpassDescription sub = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                 .colorAttachmentCount = 1, .pColorAttachments = &cref,
                                 .pDepthStencilAttachment = &dref };
    VkRenderPassCreateInfo rci = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                   .attachmentCount = 2, .pAttachments = att,
                                   .subpassCount = 1, .pSubpasses = &sub };
    VK_CHECK(pvkCreateRenderPass(s_vk.device, &rci, NULL, &s_vk.render_pass), "vkCreateRenderPass");

    VkImageView views[2] = { s_vk.color.view, s_vk.depth.view };
    VkFramebufferCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                    .renderPass = s_vk.render_pass, .attachmentCount = 2,
                                    .pAttachments = views, .width = s_vk.width,
                                    .height = s_vk.height, .layers = 1 };
    VK_CHECK(pvkCreateFramebuffer(s_vk.device, &fci, NULL, &s_vk.framebuffer), "vkCreateFramebuffer");
    return 0;
}

static int vk_create_shader(const uint32_t* code, size_t bytes, VkShaderModule* out)
{
    VkShaderModuleCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                    .codeSize = bytes, .pCode = code };
    VK_CHECK(pvkCreateShaderModule(s_vk.device, &ci, NULL, out), "vkCreateShaderModule");
    return 0;
}

static int vk_create_pipeline_objects(void)
{
    if (vk_create_shader(rsx_vk_fallback_vert_spv, sizeof rsx_vk_fallback_vert_spv, &s_vk.vs) ||
        vk_create_shader(rsx_vk_fallback_frag_spv, sizeof rsx_vk_fallback_frag_spv, &s_vk.fs))
        return -1;

    VkDescriptorSetLayoutBinding bind = {
        .binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT };
    VkDescriptorSetLayoutCreateInfo lci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1, .pBindings = &bind };
    VK_CHECK(pvkCreateDescriptorSetLayout(s_vk.device, &lci, NULL, &s_vk.set_layout),
             "vkCreateDescriptorSetLayout");

    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1 };
    VkDescriptorPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                       .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &ps };
    VK_CHECK(pvkCreateDescriptorPool(s_vk.device, &pci, NULL, &s_vk.desc_pool), "vkCreateDescriptorPool");
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                        .descriptorPool = s_vk.desc_pool,
                                        .descriptorSetCount = 1, .pSetLayouts = &s_vk.set_layout };
    VK_CHECK(pvkAllocateDescriptorSets(s_vk.device, &dai, &s_vk.desc_set), "vkAllocateDescriptorSets");

    VkPushConstantRange pcr = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(int32_t) };
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                        .setLayoutCount = 1, .pSetLayouts = &s_vk.set_layout,
                                        .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr };
    VK_CHECK(pvkCreatePipelineLayout(s_vk.device, &plci, NULL, &s_vk.pipe_layout),
             "vkCreatePipelineLayout");

    /* Nearest + repeat: the null backend's point sample with wrapping. */
    VkSamplerCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                                .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST,
                                .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                                .addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT,
                                .addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT,
                                .addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT,
                                .maxLod = 0.0f };
    VK_CHECK(pvkCreateSampler(s_vk.device, &sci, NULL, &s_vk.sampler), "vkCreateSampler");

    /* A 1x1 magenta dummy keeps the descriptor valid before any bind --
     * the same "not bound" colour the null backend's sampler returns. */
    static const u8 magenta[4] = { 0xFF, 0x00, 0xFF, 0xFF };
    if (vk_upload_texture(&s_vk.dummy, magenta, 1, 1)) return -1;
    vk_write_texture_descriptor();
    return 0;
}

/* NV4097 depth function is the GL enum 0x200 NEVER .. 0x207 ALWAYS, which is
 * VkCompareOp 0..7 in the same order. Anything else passes, as in the null
 * and D3D12 backends (including the 1 rsx_state_init seeds). */
static u32 vk_compare_slot(u32 gl_func)
{
    return (gl_func >= 0x200u && gl_func <= 0x207u) ? gl_func - 0x200u
                                                    : (u32)VK_COMPARE_OP_ALWAYS;
}

static VkPipeline vk_get_pipeline(int ztest, int zwrite, u32 cmp)
{
    u32 slot = ((u32)ztest * 2u + (u32)zwrite) * 8u + cmp;
    if (s_vk.pipelines[slot]) return s_vk.pipelines[slot];

    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = s_vk.vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = s_vk.fs, .pName = "main" },
    };
    VkVertexInputBindingDescription vb = { 0, sizeof(vk_vertex), VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va[3] = {
        { 0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(vk_vertex, pos) },
        { 1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(vk_vertex, col) },
        { 2, 0, VK_FORMAT_R32G32_SFLOAT,       offsetof(vk_vertex, uv)  },
    };
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &vb,
        .vertexAttributeDescriptionCount = 3, .pVertexAttributeDescriptions = va };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkPipelineViewportStateCreateInfo vp = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .scissorCount = 1 };
    /* No culling: the null backend fills both windings. */
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineDepthStencilStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = ztest ? VK_TRUE : VK_FALSE,
        .depthWriteEnable = zwrite ? VK_TRUE : VK_FALSE,
        .depthCompareOp = (VkCompareOp)cmp };
    VkPipelineColorBlendAttachmentState cba = { .colorWriteMask = 0xF };
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &cba };
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dy = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2, .pDynamicStates = dyn };
    VkGraphicsPipelineCreateInfo gci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = stages, .pVertexInputState = &vi,
        .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs,
        .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &cb,
        .pDynamicState = &dy, .layout = s_vk.pipe_layout, .renderPass = s_vk.render_pass,
        .subpass = 0 };
    VkPipeline p = VK_NULL_HANDLE;
    VkResult r = pvkCreateGraphicsPipelines(s_vk.device, VK_NULL_HANDLE, 1, &gci, NULL, &p);
    if (r != VK_SUCCESS) { VK_LOG("vkCreateGraphicsPipelines failed (%d)\n", (int)r); return VK_NULL_HANDLE; }
    s_vk.pipelines[slot] = p;
    return p;
}

/* ---------------------------------------------------------------------------
 * Draw path
 * -------------------------------------------------------------------------*/
static void vk_cb_track_state(void* ud, const rsx_state* state)
{
    (void)ud; s_vk.state = state;
}

static int vk_push_vertex(const float pos[4], const float col[4], const float uv[4])
{
    if (s_vk.cpu_count == s_vk.cpu_cap) {
        size_t cap = s_vk.cpu_cap ? s_vk.cpu_cap * 2 : 1024;
        vk_vertex* n = (vk_vertex*)realloc(s_vk.cpu_verts, cap * sizeof *n);
        if (!n) return -1;
        s_vk.cpu_verts = n; s_vk.cpu_cap = cap;
    }
    vk_vertex* v = &s_vk.cpu_verts[s_vk.cpu_count++];
    memcpy(v->pos, pos, sizeof v->pos);
    memcpy(v->col, col, sizeof v->col);
    v->uv[0] = uv[0]; v->uv[1] = uv[1];
    return 0;
}

/* One triangle, colour from its first vertex (the null backend's flat shade). */
static void vk_emit_tri(const rsx_state* st, u32 i0, u32 i1, u32 i2)
{
    float p[3][4], uv[3][4], col[4];
    rsx_fetch_attrib(st, 0, i0, p[0]);
    rsx_fetch_attrib(st, 0, i1, p[1]);
    rsx_fetch_attrib(st, 0, i2, p[2]);
    rsx_fetch_attrib(st, 3, i0, col);
    rsx_fetch_attrib(st, 8, i0, uv[0]);
    rsx_fetch_attrib(st, 8, i1, uv[1]);
    rsx_fetch_attrib(st, 8, i2, uv[2]);
    for (int k = 0; k < 3; k++) vk_push_vertex(p[k], col, uv[k]);
}

/* Called once per expanded triangle: the fixed-function path records the
 * null backend's flat-shaded vertex, the guest path all sixteen attributes. */
typedef void (*vk_tri_fn)(const rsx_state* st, u32 i0, u32 i1, u32 i2);

/* Primitive expansion, identical to the null backend's draw_prim(). */
static void vk_expand(const rsx_state* st, u32 prim, u32 first, u32 count, vk_tri_fn emit)
{
    switch (prim) {
    case RSX_PRIMITIVE_TRIANGLES:
        for (u32 i = 0; i + 2 < count; i += 3) emit(st, first + i, first + i + 1, first + i + 2);
        break;
    case RSX_PRIMITIVE_TRIANGLE_STRIP:
        for (u32 i = 0; i + 2 < count; i++)
            emit(st, first + i, first + i + 1 + (i & 1), first + i + 2 - (i & 1));
        break;
    case RSX_PRIMITIVE_TRIANGLE_FAN:
    case RSX_PRIMITIVE_POLYGON:
        for (u32 i = 1; i + 1 < count; i++) emit(st, first, first + i, first + i + 1);
        break;
    case RSX_PRIMITIVE_QUADS:
        for (u32 i = 0; i + 3 < count; i += 4) {
            emit(st, first + i, first + i + 1, first + i + 2);
            emit(st, first + i, first + i + 2, first + i + 3);
        }
        break;
    case RSX_PRIMITIVE_QUAD_STRIP:
        for (u32 i = 0; i + 3 < count; i += 2) {
            emit(st, first + i, first + i + 1, first + i + 3);
            emit(st, first + i, first + i + 3, first + i + 2);
        }
        break;
    default:
        break;   /* points and lines: no coverage, as in the null backend */
    }
}

static int vk_ensure_vertex_buffer(VkDeviceSize bytes)
{
    if (s_vk.vertices.buf && s_vk.vertices.size >= bytes) return 0;
    VkDeviceSize size = s_vk.vertices.size ? s_vk.vertices.size : 64 * 1024;
    while (size < bytes) size *= 2;
    vk_destroy_buffer(&s_vk.vertices);   /* idle: every submission is waited on */
    if (vk_create_host_buffer(&s_vk.vertices, size, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT)) return -1;
    if (!s_vk.vertices.coherent) { VK_LOG("vertex memory is not host-coherent\n"); return -1; }
    return 0;
}

/* ---------------------------------------------------------------------------
 * Guest programs (stage V3)
 *
 * With the HLSL -> SPIR-V translator built and PS3RECOMP_VK_GUEST_PROGRAMS=1,
 * a draw runs the guest's own vertex and fragment programs, as the Metal
 * backend's guest path does and keyed the same way: decompiled to HLSL by the
 * shared decompilers, translated by rsx_shader_spirv.cpp, cached per program.
 * Constants use the Metal/D3D12 layout: VPConst is the 512 transform
 * constants plus the viewport epilogue, PSConstants the fragment program's
 * inline constants plus fp_alpha.
 *
 * Vertices are still fetched and expanded on the CPU through the shared
 * rsx_fetch_attrib(), now all sixteen attributes (a disabled one reads its
 * constant register, as on the hardware). Every RSX vertex format therefore
 * arrives as float4, and the pipeline has one fixed input layout: location n
 * is attribute n, which is what the vertex decompiler declares.
 *
 * A program that needs a cube map or a vertex texture falls back to the
 * fixed-function path, with a message. Not honoured on this path yet: the RSX
 * viewport and scissor (the whole target is used, as on the fallback path),
 * blending, stencil, culling, per-unit sampler state.
 * -------------------------------------------------------------------------*/
#define VK_VP_CACHE      256
#define VK_FP_CACHE      512
#define VK_GPIPE_CACHE   512
#define VK_FP_MAX_BYTES  4096u              /* bound on a fragment program, as Metal/D3D12 */
#define VK_HLSL_BYTES    (256u * 1024u)
#define VK_SPV_WORDS     (256u * 1024u)
#define VK_VPCONST_BYTES ((RSX_MAX_VERTEX_CONSTANTS + 2u) * 16u)
#define VK_GUEST_ATTRS   16u
#define VK_GUEST_FLOATS  (VK_GUEST_ATTRS * 4u)   /* per vertex */

typedef struct { u32 hash; VkShaderModule mod; } vk_vp_entry;
typedef struct { u64 key; VkShaderModule mod; u32 nconst; } vk_fp_entry;
typedef struct { int vs, fs; u32 depth_key; VkPipeline pipe; } vk_gpipe_entry;

static struct {
    int                   on;
    char*                 hlsl;
    u32*                  spv;
    char                  log[4096];
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout      pipe_layout;
    VkDescriptorPool      pool;
    VkDescriptorSet       set;
    vk_buffer             ubo;              /* VPConst at 0, PSConstants at ps_off */
    VkDeviceSize          ps_off;
    VkDeviceSize          max_ubo_range;
    vk_buffer             vertices;
    float*                cpu;
    size_t                cpu_cap, cpu_count;   /* in vertices */
    vk_vp_entry           vp[VK_VP_CACHE];     u32 vp_count;
    vk_fp_entry           fp[VK_FP_CACHE];     u32 fp_count;
    vk_gpipe_entry        pipes[VK_GPIPE_CACHE]; u32 pipe_count;
    rsx_fp_constant_block consts;
    u32                   draws, last_draws;
    u32                   warned;
} s_g;

int rsx_vulkan_backend_guest_programs(void)
{
    const char* v = getenv("PS3RECOMP_VK_GUEST_PROGRAMS");
    return rsx_hlsl_to_spirv_available() && v && v[0] && v[0] != '0';
}

static u32 vk_fnv1a32(const u8* p, u32 n)
{
    u32 h = 2166136261u;
    for (u32 i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; }
    return h;
}

static u64 vk_fnv1a64(const void* d, size_t n, u64 h)
{
    const u8* p = (const u8*)d;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

/* Built from the registers, as the Metal and D3D12 backends do. */
static u32 vk_cube_mask(const rsx_state* st)
{
    u32 m = 0;
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) {
        const rsx_texture_state* t = &st->textures[u];
        const u32 w = (t->image_rect >> 16) & 0xFFFFu, h = t->image_rect & 0xFFFFu;
        if ((t->control0 & 0x80000000u) && (t->format & 4u) && w && w == h) m |= 1u << u;
    }
    return m;
}

/* mnc: the vertex-stage bindings of the vertex texture units, 2 * VK_ENG_VTEX
 * entries: one single sampled image and one single sampler each, starting at
 * RSX_SPIRV_TEXTURE_BINDING + 16 and RSX_SPIRV_SAMPLER_BINDING + 16. Consecutive
 * single bindings are written as one array update (Vulkan rolls a descriptor
 * write over into the next binding of the same type). */
#ifndef VK_ENG_VTEX
#define VK_ENG_VTEX 4u
#endif
static void vk_vertex_texture_bindings(VkDescriptorSetLayoutBinding* out)
{
    for (u32 u = 0; u < VK_ENG_VTEX; u++) {
        out[u] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_TEXTURE_BINDING + RSX_MAX_TEXTURES + u,
                                                 VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1,
                                                 VK_SHADER_STAGE_VERTEX_BIT, NULL };
        out[VK_ENG_VTEX + u] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_SAMPLER_BINDING + RSX_MAX_TEXTURES + u,
                                                 VK_DESCRIPTOR_TYPE_SAMPLER, 1,
                                                 VK_SHADER_STAGE_VERTEX_BIT, NULL };
    }
}

static u32 vk_vtex_mask(const rsx_state* st)
{
    u32 m = 0;
    for (u32 u = 0; u < RSX_MAX_VERTEX_TEXTURES; u++)
        if (st->vertex_textures[u].control0 & 0x80000000u) m |= 1u << u;
    return m;
}

static VkShaderModule vk_guest_module(const char* what, int stage)
{
    u32 n = 0;
    if (rsx_hlsl_to_spirv(s_g.hlsl, stage, s_g.spv, VK_SPV_WORDS, &n,
                          s_g.log, sizeof s_g.log) != 0) {
        VK_LOG("%s: %s\n", what, s_g.log);
        return VK_NULL_HANDLE;
    }
    VkShaderModuleCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                    .codeSize = (size_t)n * 4u, .pCode = s_g.spv };
    VkShaderModule m = VK_NULL_HANDLE;
    if (pvkCreateShaderModule(s_vk.device, &ci, NULL, &m) != VK_SUCCESS) {
        VK_LOG("%s: vkCreateShaderModule failed\n", what);
        return VK_NULL_HANDLE;
    }
    return m;
}

/* The vertex program, keyed on its own bytes to its end bit (as Metal). */
static int vk_vp_slot(const rsx_state* st)
{
    if (st->vp_ucode_bytes < 16) return -1;
    u32 vstart = st->transform_program_start * 16u;
    if (vstart >= st->vp_ucode_bytes) vstart = 0;
    const u8* uc = st->vp_ucode + vstart;
    const u32 avail = st->vp_ucode_bytes - vstart;
    const u32 instrs = rsx_vp_program_size_instrs(uc, avail);
    const u32 len = instrs ? instrs * 16u : avail;
    const u32 hash = vk_fnv1a32(uc, len);
    for (u32 i = 0; i < s_g.vp_count; i++)
        if (s_g.vp[i].hash == hash) return s_g.vp[i].mod ? (int)i : -1;
    if (s_g.vp_count >= VK_VP_CACHE) return -1;

    char what[64];
    snprintf(what, sizeof what, "vertex program %08X", hash);
    VkShaderModule m = VK_NULL_HANDLE;
    const int ni = rsx_vp_decompile_ex(uc, len, 0, s_g.hlsl, VK_HLSL_BYTES);
    if (ni <= 0) VK_LOG("%s: decompile failed (%d)\n", what, ni);
    else         m = vk_guest_module(what, RSX_SHADER_STAGE_VERTEX);
    if (s_g.vp_count < 32)
        VK_LOG("%s: %d instrs -> %s\n", what, ni, m ? "ok" : "FAILED (fixed-function instead)");
    const int slot = (int)s_g.vp_count++;
    s_g.vp[slot].hash = hash;
    s_g.vp[slot].mod  = m;
    return m ? slot : -1;
}

/* The fragment program, resolved and keyed as the Metal backend's
 * fp_slot_for: structure (inline constants live in PSConstants), export
 * width, and the alpha test patched into the source. No cube units here --
 * the caller has already sent those to the fixed-function path. */
static int vk_fp_slot(const rsx_state* st, const u8** uc)
{
    if (!vm_base || st->shader_program == 0) return -1;
    const u32 off = cellGcmResolveLocated((st->shader_program & 3u) == 1u,
                                          st->shader_program & ~3u);
    if (off == 0xFFFFFFFFu) return -1;
    *uc = vm_base + off;
    u64 key = rsx_fp_structural_hash(*uc, VK_FP_MAX_BYTES, 1469598103934665603ull);
    if (!key) return -1;                       /* malformed or unterminated */
    const u32 ctrl     = st->shader_control;
    const u32 ctrl_key = ctrl & CELL_GCM_SHADER_CONTROL_32_BITS_EXPORTS;
    const u32 alpha_en = (st->alpha_test_enable && st->alpha_func != 0x0207u) ? 1u : 0u;
    const u32 alpha_fn = alpha_en ? st->alpha_func : 0u;
    key = vk_fnv1a64(&ctrl_key, sizeof ctrl_key, key);
    key = vk_fnv1a64(&alpha_en, sizeof alpha_en, key);
    key = vk_fnv1a64(&alpha_fn, sizeof alpha_fn, key);
    for (u32 i = 0; i < s_g.fp_count; i++)
        if (s_g.fp[i].key == key) return s_g.fp[i].mod ? (int)i : -1;
    if (s_g.fp_count >= VK_FP_CACHE) return -1;

    char what[64];
    snprintf(what, sizeof what, "fragment program %016llX", (unsigned long long)key);
    VkShaderModule m = VK_NULL_HANDLE;
    u32 nconst = 0;
    int ni = rsx_fp_decompile_buffered_ex(*uc, VK_FP_MAX_BYTES, ctrl, 0,
                                          s_g.hlsl, VK_HLSL_BYTES, &nconst);
    if (ni > 0 && alpha_en &&
        rsx_fp_apply_alpha_test_buffered(s_g.hlsl, VK_HLSL_BYTES, st->alpha_func) < 0)
        ni = -1;
    if (ni <= 0) VK_LOG("%s: decompile failed (%d)\n", what, ni);
    else         m = vk_guest_module(what, RSX_SHADER_STAGE_FRAGMENT);
    if (s_g.fp_count < 32)
        VK_LOG("%s: %d instrs, %u constants -> %s\n", what, ni, nconst,
               m ? "ok" : "FAILED (fixed-function instead)");
    const int slot = (int)s_g.fp_count++;
    s_g.fp[slot].key    = key;
    s_g.fp[slot].mod    = m;
    s_g.fp[slot].nconst = nconst;
    return m ? slot : -1;
}

static VkPipeline vk_guest_pipeline(int vs, int fs, int ztest, int zwrite, u32 cmp)
{
    const u32 dkey = (u32)ztest | ((u32)zwrite << 1) | (cmp << 2);
    for (u32 i = 0; i < s_g.pipe_count; i++)
        if (s_g.pipes[i].vs == vs && s_g.pipes[i].fs == fs && s_g.pipes[i].depth_key == dkey)
            return s_g.pipes[i].pipe;
    if (s_g.pipe_count >= VK_GPIPE_CACHE) return VK_NULL_HANDLE;

    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = s_g.vp[vs].mod, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = s_g.fp[fs].mod, .pName = "main" },
    };
    VkVertexInputBindingDescription vb = { 0, VK_GUEST_FLOATS * 4u, VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va[VK_GUEST_ATTRS];
    for (u32 a = 0; a < VK_GUEST_ATTRS; a++) {
        va[a].location = a;
        va[a].binding  = 0;
        va[a].format   = VK_FORMAT_R32G32B32A32_SFLOAT;
        va[a].offset   = a * 16u;
    }
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &vb,
        .vertexAttributeDescriptionCount = VK_GUEST_ATTRS, .pVertexAttributeDescriptions = va };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkPipelineViewportStateCreateInfo vp = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .scissorCount = 1 };
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineDepthStencilStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = ztest ? VK_TRUE : VK_FALSE,
        .depthWriteEnable = zwrite ? VK_TRUE : VK_FALSE,
        .depthCompareOp = (VkCompareOp)cmp };
    VkPipelineColorBlendAttachmentState cba = { .colorWriteMask = 0xF };
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &cba };
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dy = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2, .pDynamicStates = dyn };
    VkGraphicsPipelineCreateInfo gci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = stages, .pVertexInputState = &vi,
        .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs,
        .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &cb,
        .pDynamicState = &dy, .layout = s_g.pipe_layout, .renderPass = s_vk.render_pass,
        .subpass = 0 };
    VkPipeline p = VK_NULL_HANDLE;
    VkResult r = pvkCreateGraphicsPipelines(s_vk.device, VK_NULL_HANDLE, 1, &gci, NULL, &p);
    if (r != VK_SUCCESS) {
        VK_LOG("guest pipeline: vkCreateGraphicsPipelines failed (%d)\n", (int)r);
        return VK_NULL_HANDLE;
    }
    vk_gpipe_entry* e = &s_g.pipes[s_g.pipe_count++];
    e->vs = vs; e->fs = fs; e->depth_key = dkey; e->pipe = p;
    return p;
}

/* One vertex: all sixteen attributes as float4, attribute n at float 4n. */
static int vk_guest_push(const rsx_state* st, u32 idx)
{
    if (s_g.cpu_count == s_g.cpu_cap) {
        size_t cap = s_g.cpu_cap ? s_g.cpu_cap * 2 : 1024;
        float* n = (float*)realloc(s_g.cpu, cap * VK_GUEST_FLOATS * sizeof(float));
        if (!n) return -1;
        s_g.cpu = n; s_g.cpu_cap = cap;
    }
    float* v = s_g.cpu + s_g.cpu_count * VK_GUEST_FLOATS;
    for (u32 a = 0; a < VK_GUEST_ATTRS; a++) rsx_fetch_attrib(st, (int)a, idx, v + a * 4u);
    s_g.cpu_count++;
    return 0;
}

static void vk_guest_tri(const rsx_state* st, u32 i0, u32 i1, u32 i2)
{
    vk_guest_push(st, i0);
    vk_guest_push(st, i1);
    vk_guest_push(st, i2);
}

static int vk_guest_init(void)
{
    if (!rsx_vulkan_backend_guest_programs()) return 0;
    s_g.hlsl = (char*)malloc(VK_HLSL_BYTES);
    s_g.spv  = (u32*)malloc(VK_SPV_WORDS * sizeof(u32));
    if (!s_g.hlsl || !s_g.spv) { VK_LOG("guest programs: out of memory\n"); return -1; }

    VkPhysicalDeviceProperties p;
    pvkGetPhysicalDeviceProperties(s_vk.phys, &p);
    s_g.max_ubo_range = p.limits.maxUniformBufferRange;
    VkDeviceSize align = p.limits.minUniformBufferOffsetAlignment;
    if (align == 0) align = 256;
    s_g.ps_off = (VK_VPCONST_BYTES + align - 1u) / align * align;
    if (VK_VPCONST_BYTES > s_g.max_ubo_range) {
        VK_LOG("guest programs: maxUniformBufferRange %llu < VPConst\n",
               (unsigned long long)s_g.max_ubo_range);
        return -1;
    }

    const VkShaderStageFlags both = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutBinding b[4 + 2 * VK_ENG_VTEX] = {
        /* mnc: dynamic: where a draw's constants are is said when its set is bound, so one set
         * serves every draw with the same textures (vk_set_cached) */
        { RSX_SPIRV_VPCONST_BINDING, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, both, NULL },
        { RSX_SPIRV_PSCONST_BINDING, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, both, NULL },
        { RSX_SPIRV_TEXTURE_BINDING, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, RSX_MAX_TEXTURES,
          VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { RSX_SPIRV_SAMPLER_BINDING, VK_DESCRIPTOR_TYPE_SAMPLER, RSX_MAX_TEXTURES,
          VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
    };
    vk_vertex_texture_bindings(b + 4);   /* mnc */
    VkDescriptorSetLayoutCreateInfo lci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 4 + 2 * VK_ENG_VTEX, .pBindings = b };
    VK_CHECK(pvkCreateDescriptorSetLayout(s_vk.device, &lci, NULL, &s_g.set_layout),
             "vkCreateDescriptorSetLayout(guest)");
    VkDescriptorPoolSize ps[3] = {
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 2 },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, RSX_MAX_TEXTURES + VK_ENG_VTEX },
        { VK_DESCRIPTOR_TYPE_SAMPLER, RSX_MAX_TEXTURES + VK_ENG_VTEX },
    };
    VkDescriptorPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                       .maxSets = 1, .poolSizeCount = 3, .pPoolSizes = ps };
    VK_CHECK(pvkCreateDescriptorPool(s_vk.device, &pci, NULL, &s_g.pool),
             "vkCreateDescriptorPool(guest)");
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                        .descriptorPool = s_g.pool, .descriptorSetCount = 1,
                                        .pSetLayouts = &s_g.set_layout };
    VK_CHECK(pvkAllocateDescriptorSets(s_vk.device, &dai, &s_g.set), "vkAllocateDescriptorSets(guest)");
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                        .setLayoutCount = 1, .pSetLayouts = &s_g.set_layout };
    VK_CHECK(pvkCreatePipelineLayout(s_vk.device, &plci, NULL, &s_g.pipe_layout),
             "vkCreatePipelineLayout(guest)");
    if (vk_create_host_buffer(&s_g.ubo,
                              s_g.ps_off + (RSX_FP_MAX_INLINE_CONSTANTS + 1u) * 16u,
                              VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) || !s_g.ubo.coherent) {
        VK_LOG("guest programs: no host-coherent uniform memory\n");
        return -1;
    }
    s_g.on = 1;
    VK_LOG("guest programs: on (HLSL -> SPIR-V through glslang)\n");
    return 0;
}

static void vk_guest_shutdown(void)
{
    if (s_vk.device) {
        for (u32 i = 0; i < s_g.pipe_count; i++)
            if (s_g.pipes[i].pipe) pvkDestroyPipeline(s_vk.device, s_g.pipes[i].pipe, NULL);
        for (u32 i = 0; i < s_g.vp_count; i++)
            if (s_g.vp[i].mod) pvkDestroyShaderModule(s_vk.device, s_g.vp[i].mod, NULL);
        for (u32 i = 0; i < s_g.fp_count; i++)
            if (s_g.fp[i].mod) pvkDestroyShaderModule(s_vk.device, s_g.fp[i].mod, NULL);
        if (s_g.pipe_layout) pvkDestroyPipelineLayout(s_vk.device, s_g.pipe_layout, NULL);
        if (s_g.pool)        pvkDestroyDescriptorPool(s_vk.device, s_g.pool, NULL);
        if (s_g.set_layout)  pvkDestroyDescriptorSetLayout(s_vk.device, s_g.set_layout, NULL);
        vk_destroy_buffer(&s_g.ubo);
        vk_destroy_buffer(&s_g.vertices);
    }
    free(s_g.hlsl);
    free(s_g.spv);
    free(s_g.cpu);
    memset(&s_g, 0, sizeof s_g);
}

static int vk_ensure_buffer(vk_buffer* b, VkDeviceSize bytes, VkBufferUsageFlags usage)
{
    if (b->buf && b->size >= bytes) return 0;
    VkDeviceSize size = b->size ? b->size : 64 * 1024;
    while (size < bytes) size *= 2;
    vk_destroy_buffer(b);                 /* idle: every submission is waited on */
    if (vk_create_host_buffer(b, size, usage)) return -1;
    if (!b->coherent) { VK_LOG("vertex memory is not host-coherent\n"); return -1; }
    return 0;
}


/* Returns 1 when the draw went through the guest programs (or had nothing to
 * draw), 0 when the caller must use the fixed-function path instead. */
static int vk_guest_draw(const rsx_state* st, u32 prim, u32 first, u32 count)
{
    vk_rp_close();   /* mnc: end a merged render pass first (vk_eng_draw) */
    if (!s_g.on) return 0;
    if (vk_cube_mask(st) || vk_vtex_mask(st)) {
        if (!(s_g.warned & 1u)) {
            VK_LOG("guest programs: cube maps and vertex textures are not supported "
                   "yet; those draws use the fixed-function path\n");
            s_g.warned |= 1u;
        }
        return 0;
    }
    const int vs = vk_vp_slot(st);
    if (vs < 0) return 0;
    const u8* fp_uc = NULL;
    const int fs = vk_fp_slot(st, &fp_uc);
    if (fs < 0) return 0;
    /* The constant count must be what the program was compiled against. */
    if (rsx_fp_collect_constants(fp_uc, VK_FP_MAX_BYTES, &s_g.consts) < 0 ||
        s_g.consts.count != s_g.fp[fs].nconst)
        return 0;
    const u32 nslots = s_g.consts.count ? s_g.consts.count : 1u;
    const u32 fp_len = (nslots + 1u) * 16u;
    if (fp_len > s_g.max_ubo_range) return 0;

    const int ztest  = st->depth_test_enable ? 1 : 0;
    const int zwrite = ztest && st->depth_mask;
    VkPipeline pipe = vk_guest_pipeline(vs, fs, ztest, zwrite, vk_compare_slot(st->depth_func));
    if (!pipe) return 0;

    s_g.cpu_count = 0;
    vk_expand(st, prim, first, count, vk_guest_tri);
    if (!s_g.cpu_count) return 1;
    const VkDeviceSize bytes = (VkDeviceSize)s_g.cpu_count * VK_GUEST_FLOATS * sizeof(float);
    if (vk_ensure_buffer(&s_g.vertices, bytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT)) return 0;
    memcpy(s_g.vertices.ptr, s_g.cpu, (size_t)bytes);

    /* VPConst: the 512 transform constants, then the viewport epilogue as the
     * Metal and D3D12 backends write it -- x/y identity, and z remapped from
     * GL clip space to [0, 1] when the guest programmed a z scale. */
    u8* vpc = (u8*)s_g.ubo.ptr;
    memcpy(vpc, st->vertex_constants, RSX_MAX_VERTEX_CONSTANTS * 16u);
    float* vpx = (float*)(vpc + RSX_MAX_VERTEX_CONSTANTS * 16u);
    vpx[0] = vpx[1] = vpx[3] = 1.0f;
    vpx[4] = vpx[5] = vpx[7] = 0.0f;
    if (st->viewport_scale[2] != 0.0f) { vpx[2] = st->viewport_scale[2]; vpx[6] = st->viewport_offset[2]; }
    else                                { vpx[2] = 1.0f;                  vpx[6] = 0.0f; }
    /* PSConstants: inline constants as host-order bit patterns, then fp_alpha. */
    u8* fpc = (u8*)s_g.ubo.ptr + s_g.ps_off;
    memset(fpc, 0, fp_len);
    if (s_g.consts.count) memcpy(fpc, s_g.consts.values, s_g.consts.count * 16u);
    float* alpha = (float*)(fpc + nslots * 16u);
    alpha[0] = rsx_fp_alpha_ref(st->alpha_ref, st->surface_format & 0x1Fu);

    /* Descriptors: rewritten per draw, which is safe because every submission
     * is waited on before the next one is recorded. */
    VkDescriptorBufferInfo bi[2] = {
        { s_g.ubo.buf, 0, VK_VPCONST_BYTES },
        { s_g.ubo.buf, s_g.ps_off, fp_len },
    };
    VkDescriptorImageInfo ii[RSX_MAX_TEXTURES], si[RSX_MAX_TEXTURES];
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) {
        ii[u] = (VkDescriptorImageInfo){ VK_NULL_HANDLE,
                                         s_vk.tex_ready[u] ? s_vk.tex[u].view : s_vk.dummy.view,
                                         VK_IMAGE_LAYOUT_GENERAL };
        si[u] = (VkDescriptorImageInfo){ s_vk.tex_sampler[u] ? s_vk.tex_sampler[u] : s_vk.sampler,
                                         VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
    }
    VkWriteDescriptorSet w[4] = {
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s_g.set,
          .dstBinding = RSX_SPIRV_VPCONST_BINDING, .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, .pBufferInfo = &bi[0] },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s_g.set,
          .dstBinding = RSX_SPIRV_PSCONST_BINDING, .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, .pBufferInfo = &bi[1] },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s_g.set,
          .dstBinding = RSX_SPIRV_TEXTURE_BINDING, .descriptorCount = RSX_MAX_TEXTURES,
          .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = ii },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s_g.set,
          .dstBinding = RSX_SPIRV_SAMPLER_BINDING, .descriptorCount = RSX_MAX_TEXTURES,
          .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = si },
    };
    pvkUpdateDescriptorSets(s_vk.device, 4, w, 0, NULL);

    if (vk_begin()) return 0;
    vk_barrier_image(s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    vk_barrier_image(s_vk.depth.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
    VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                  .renderPass = s_vk.render_pass, .framebuffer = s_vk.framebuffer,
                                  .renderArea = { { 0, 0 }, { s_vk.width, s_vk.height } } };
    pvkCmdBeginRenderPass(s_vk.cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    pvkCmdBindPipeline(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    VkViewport vpt = { 0.0f, 0.0f, (float)s_vk.width, (float)s_vk.height, 0.0f, 1.0f };
    VkRect2D sc = { { 0, 0 }, { s_vk.width, s_vk.height } };
    pvkCmdSetViewport(s_vk.cmd, 0, 1, &vpt);
    pvkCmdSetScissor(s_vk.cmd, 0, 1, &sc);
    const u32 no_offsets[2] = { 0, 0 };   /* mnc: the set names the two blocks' places itself */
    pvkCmdBindDescriptorSets(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_g.pipe_layout,
                             0, 1, &s_g.set, 2, no_offsets);
    VkDeviceSize off = 0;
    pvkCmdBindVertexBuffers(s_vk.cmd, 0, 1, &s_g.vertices.buf, &off);
    pvkCmdDraw(s_vk.cmd, (u32)s_g.cpu_count, 1, 0, 0);
    pvkCmdEndRenderPass(s_vk.cmd);
    if (vk_submit_and_wait()) return 0;
    s_g.draws++;
    return 1;
}

static void vk_draw(u32 prim, u32 first, u32 count)
{
    vk_rp_close();   /* mnc: end a merged render pass first (vk_eng_draw) */
    const rsx_state* st = s_vk.state;
    if (!st || !s_vk.device || count < 3) return;
    if (vk_guest_draw(st, prim, first, count)) return;

    s_vk.cpu_count = 0;
    vk_expand(st, prim, first, count, vk_emit_tri);
    if (!s_vk.cpu_count) return;

    const VkDeviceSize bytes = (VkDeviceSize)s_vk.cpu_count * sizeof(vk_vertex);
    if (vk_ensure_vertex_buffer(bytes)) return;
    memcpy(s_vk.vertices.ptr, s_vk.cpu_verts, (size_t)bytes);

    /* Depth writes need the test enabled, as on the hardware and in both
     * reference backends. */
    const int ztest  = st->depth_test_enable ? 1 : 0;
    const int zwrite = ztest && st->depth_mask;
    VkPipeline pipe = vk_get_pipeline(ztest, zwrite, vk_compare_slot(st->depth_func));
    if (!pipe) return;
    const int32_t textured = (s_vk.tex_ready[0] && st->vertex_attribs[8].enabled) ? 1 : 0;

    if (vk_begin()) return;
    vk_barrier_image(s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    vk_barrier_image(s_vk.depth.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
    VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                  .renderPass = s_vk.render_pass, .framebuffer = s_vk.framebuffer,
                                  .renderArea = { { 0, 0 }, { s_vk.width, s_vk.height } } };
    pvkCmdBeginRenderPass(s_vk.cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    pvkCmdBindPipeline(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    /* Whole target, as the null backend's ndc_to_px maps it. */
    VkViewport vp = { 0.0f, 0.0f, (float)s_vk.width, (float)s_vk.height, 0.0f, 1.0f };
    VkRect2D sc = { { 0, 0 }, { s_vk.width, s_vk.height } };
    pvkCmdSetViewport(s_vk.cmd, 0, 1, &vp);
    pvkCmdSetScissor(s_vk.cmd, 0, 1, &sc);
    pvkCmdBindDescriptorSets(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_vk.pipe_layout,
                             0, 1, &s_vk.desc_set, 0, NULL);
    pvkCmdPushConstants(s_vk.cmd, s_vk.pipe_layout, VK_SHADER_STAGE_FRAGMENT_BIT,
                        0, sizeof textured, &textured);
    VkDeviceSize off = 0;
    pvkCmdBindVertexBuffers(s_vk.cmd, 0, 1, &s_vk.vertices.buf, &off);
    pvkCmdDraw(s_vk.cmd, (u32)s_vk.cpu_count, 1, 0, 0);
    pvkCmdEndRenderPass(s_vk.cmd);
    vk_submit_and_wait();
}

static void vk_cb_draw_arrays(void* ud, u32 primitive, u32 first, u32 count)
{
    (void)ud;
    vk_draw(primitive, first, count);
}

static void vk_cb_draw_indexed(void* ud, u32 primitive, u32 offset, u32 count)
{
    /* Not read yet, as in the null backend: the harness geometry is
     * non-indexed. Real titles need this; it lands with the index fetch. */
    (void)ud; (void)primitive; (void)offset; (void)count;
}

/* ---------------------------------------------------------------------------
 * Clear and present
 * -------------------------------------------------------------------------*/
static void vk_cb_clear(void* ud, u32 flags, u32 color, float depth, u8 stencil)
{
    vk_rp_close();   /* mnc: end a merged render pass first (vk_eng_draw) */
    (void)ud; (void)stencil;                       /* no stencil buffer yet */
    s_vk.clear_argb = color;
    /* CLEAR_SURFACE bits: 0x01 depth, 0x02 stencil, 0xF0 the colour channels
     * (all or nothing, as in the null backend). */
    const int do_color = (flags & 0xF0u) != 0;
    const int do_depth = (flags & 0x01u) != 0;
    if (!s_vk.device || (!do_color && !do_depth)) return;

    if (vk_begin()) return;
    if (do_color) {
        VkClearColorValue v;
        v.float32[0] = (float)((color >> 16) & 0xFFu) / 255.0f;   /* R */
        v.float32[1] = (float)((color >>  8) & 0xFFu) / 255.0f;   /* G */
        v.float32[2] = (float)( color        & 0xFFu) / 255.0f;   /* B */
        v.float32[3] = (float)((color >> 24) & 0xFFu) / 255.0f;   /* A */
        VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vk_barrier_image(s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        pvkCmdClearColorImage(s_vk.cmd, s_vk.color.img, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &r);
    }
    if (do_depth) {
        VkClearDepthStencilValue d = { depth, 0 };
        VkImageSubresourceRange r = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
        vk_barrier_image(s_vk.depth.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
        pvkCmdClearDepthStencilImage(s_vk.cmd, s_vk.depth.img, VK_IMAGE_LAYOUT_GENERAL, &d, 1, &r);
    }
    vk_submit_and_wait();
}

/* ---------------------------------------------------------------------------
 * Optional window: PS3RECOMP_VK_WINDOW=1
 *
 * An SDL2 window with a Vulkan swapchain. Rendering still targets the
 * offscreen image, so readback and every test are unchanged; a present then
 * also blits that image into the next swapchain image. Any failure on this
 * path drops back to headless with a message instead of failing the run.
 * -------------------------------------------------------------------------*/
static int vk_env_on(const char* name)
{
    const char* v = getenv(name);
    return v && v[0] && v[0] != '0';
}

/* mnc: render resolution. PS3RECOMP_RES_SCALE=<n> (1 to 4, or a percentage from 100 up, 1 unless set) draws the
 * title's screen-sized targets with n x n pixels for each of the guest's. The engine is not told: every
 * size and position that crosses rsx_draw_backend stays in guest pixels, and an object keeps the factor
 * of its image (vk_eng_obj.scale). Small targets (effect chains) keep the guest's size, but for those that
 * look like a picture for a texture, a reflection or a mirror, and those of half the scene's size, which have
 * factors of their own. Shadow maps
 * get one on top of the screen's, never less than that: a title may use their depth memory for the screen
 * too. */
#define VK_RES_SCALE_MAX RSX_VULKAN_RENDER_SCALE_MAX
#define VK_SHADOW_MAX_DIM 8192u     /* a colour and a depth image of this size: 0.8 GB */
#define VK_SCALE_ONE 100u           /* a factor is a percentage, so that 1080 lines out of 720 are one too: 150 */
static u32 s_res_scale = VK_SCALE_ONE, s_shadow_scale = 1, s_reflection_scale = 1, s_effect_scale = 1;

/* What `guest` pixels are in a picture drawn at a factor. To the nearest pixel: two rectangles that touch still
 * touch. */
static u32 vk_px(u32 guest, u32 scale) { return (u32)(((u64)guest * scale + VK_SCALE_ONE / 2u) / VK_SCALE_ONE); }

/* The same from left to right, where a picture can have a factor of its own on top: `pack` is how much of the
 * guest's goes into one pixel at factor one, in parts of VK_PACK_ONE. Twice that when two samples side by side
 * are drawn as one (vk_up_samples_for), less than that in a picture that is wider than the title's (s_stretch). */
#define VK_PACK_ONE 65536u
static u32 vk_px_across(u32 guest, u32 scale, u32 pack)
{
    const u64 per = (u64)VK_SCALE_ONE * pack;
    return (u32)(((u64)guest * scale * VK_PACK_ONE + per / 2u) / per);
}

/* mnc: the picture's shape. Its width over what the title's own shape would have at the same height, in parts of
 * VK_STRETCH_ONE: 1.33 times that for a 21:9 monitor and a 16:9 title. The title is not told, its port has to
 * widen the camera by as much (rsx_vulkan_backend_stretch). */
#define VK_STRETCH_ONE 65536u
#define VK_SHAPE_TITLE 0xFFFFFFFFu   /* s_ask.shape before anybody has asked for one: whatever the title has */
static u32 s_stretch = VK_STRETCH_ONE;

/* mnc: what a menu asked for (rsx_vulkan_backend_set_render_scale and its neighbours), written by any
 * thread. vk_eng_take_settings and the message pump take it over. */
static struct {
    u32 scale;
    u32 anisotropy;
    int fullscreen;     /* as the window is, or as it shall be while fullscreen_new is set */
    int fullscreen_new;
    int quit;
    u32 shadow_scale, reflection_scale;
    u32 antialias;      /* RSX_VULKAN_ANTIALIAS_* */
    int vsync;
    u32 fps_limit;
    u32 unfocused;      /* the other way round: the pump writes it */
    u32 upscaling;      /* RSX_VULKAN_UPSCALING_* */
    u32 shape;          /* the picture's width << 16 | its height, 0 = the window's */
    u32 stretch;        /* the other way round: s_stretch, for the title's port */
    u32 effect_scale;
} s_ask = { VK_SCALE_ONE, 1u, 0, 0, 0, 1u, 1u, RSX_VULKAN_ANTIALIAS_OFF, 1, 0u, 0u, RSX_VULKAN_UPSCALING_OFF, VK_SHAPE_TITLE,
            VK_STRETCH_ONE, 1u };

/* mnc: upscaling, rsx_vk_upscale.h: what the port told about the scene (before the first frame), and the mode
 * in use */
static rsx_vulkan_scene s_scene;
static u32 s_upscaling;
static u32 vk_up_scale_for(u32 w, u32 h);
static u32 vk_up_samples_for(u32 w, u32 h);
static int vk_up_scene_size(u32 w, u32 h);
static int vk_up_on(void);

static u32 vk_clamp_u32(u32 v, u32 lo, u32 hi) { return v < lo ? lo : v > hi ? hi : v; }

/* The number in an environment variable, `unset` when it is not set. */
static u32 vk_env_number_or(const char* name, u32 unset)
{
    const char* v = getenv(name);
    return v ? (u32)strtoul(v, NULL, 10) : unset;
}
static u32 vk_env_number(const char* name) { return vk_env_number_or(name, 1u); }

void rsx_vulkan_backend_set_render_scale(u32 percent)
{
    __atomic_store_n(&s_ask.scale, vk_clamp_u32(percent, VK_SCALE_ONE, VK_RES_SCALE_MAX), __ATOMIC_RELEASE);
}
u32 rsx_vulkan_backend_render_scale(void) { return __atomic_load_n(&s_ask.scale, __ATOMIC_ACQUIRE); }

void rsx_vulkan_backend_set_anisotropy(u32 samples)
{
    __atomic_store_n(&s_ask.anisotropy, vk_clamp_u32(samples, 1u, 16u), __ATOMIC_RELEASE);
}
u32 rsx_vulkan_backend_anisotropy(void) { return __atomic_load_n(&s_ask.anisotropy, __ATOMIC_ACQUIRE); }

void rsx_vulkan_backend_set_fullscreen(int on)
{
    __atomic_store_n(&s_ask.fullscreen, on != 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_ask.fullscreen_new, 1, __ATOMIC_RELEASE);
}
int rsx_vulkan_backend_fullscreen(void) { return __atomic_load_n(&s_ask.fullscreen, __ATOMIC_ACQUIRE); }

void rsx_vulkan_backend_request_quit(void) { __atomic_store_n(&s_ask.quit, 1, __ATOMIC_RELEASE); }

int rsx_vulkan_backend_unfocused(void) { return __atomic_load_n(&s_ask.unfocused, __ATOMIC_ACQUIRE) != 0; }

void rsx_vulkan_backend_set_shadow_scale(u32 scale)
{
    __atomic_store_n(&s_ask.shadow_scale, vk_clamp_u32(scale, 1u, RSX_VULKAN_SHADOW_SCALE_MAX), __ATOMIC_RELEASE);
}
u32 rsx_vulkan_backend_shadow_scale(void) { return __atomic_load_n(&s_ask.shadow_scale, __ATOMIC_ACQUIRE); }

void rsx_vulkan_backend_set_reflection_scale(u32 scale)
{
    __atomic_store_n(&s_ask.reflection_scale, vk_clamp_u32(scale, 1u, RSX_VULKAN_REFLECTION_SCALE_MAX), __ATOMIC_RELEASE);
}
u32 rsx_vulkan_backend_reflection_scale(void) { return __atomic_load_n(&s_ask.reflection_scale, __ATOMIC_ACQUIRE); }

void rsx_vulkan_backend_set_effect_scale(u32 scale)
{
    __atomic_store_n(&s_ask.effect_scale, vk_clamp_u32(scale, 1u, RSX_VULKAN_EFFECT_SCALE_MAX), __ATOMIC_RELEASE);
}
u32 rsx_vulkan_backend_effect_scale(void) { return __atomic_load_n(&s_ask.effect_scale, __ATOMIC_ACQUIRE); }

void rsx_vulkan_backend_set_antialias(u32 method)
{
    __atomic_store_n(&s_ask.antialias, vk_clamp_u32(method, RSX_VULKAN_ANTIALIAS_OFF, RSX_VULKAN_ANTIALIAS_SMAA), __ATOMIC_RELEASE);
}
u32 rsx_vulkan_backend_antialias(void) { return __atomic_load_n(&s_ask.antialias, __ATOMIC_ACQUIRE); }

void rsx_vulkan_backend_set_upscaling(u32 mode)
{
    __atomic_store_n(&s_ask.upscaling, vk_clamp_u32(mode, RSX_VULKAN_UPSCALING_OFF, RSX_VULKAN_UPSCALING_FAST), __ATOMIC_RELEASE);
}
u32 rsx_vulkan_backend_upscaling(void) { return __atomic_load_n(&s_ask.upscaling, __ATOMIC_ACQUIRE); }

void rsx_vulkan_backend_set_shape(u32 width, u32 height)
{
    const u32 shape = width && height ? vk_clamp_u32(width, 1u, 0xFFFFu) << 16 | vk_clamp_u32(height, 1u, 0xFFFFu) : 0u;
    __atomic_store_n(&s_ask.shape, shape, __ATOMIC_RELEASE);
}
float rsx_vulkan_backend_stretch(void)
{
    return (float)__atomic_load_n(&s_ask.stretch, __ATOMIC_ACQUIRE) / (float)VK_STRETCH_ONE;
}

void rsx_vulkan_backend_set_scene(const rsx_vulkan_scene* scene)
{
    s_scene = *scene;
    if (!s_scene.samples_x) s_scene.samples_x = 1u;
    if (s_scene.world_register + 4u > RSX_MAX_VERTEX_CONSTANTS || s_scene.screen_register + 4u > RSX_MAX_VERTEX_CONSTANTS)
        s_scene.width = 0;   /* no such rows: no scene */
}

void rsx_vulkan_backend_set_vsync(int on) { __atomic_store_n(&s_ask.vsync, on != 0, __ATOMIC_RELEASE); }
int rsx_vulkan_backend_vsync(void) { return __atomic_load_n(&s_ask.vsync, __ATOMIC_ACQUIRE); }

void rsx_vulkan_backend_set_fps_limit(u32 frames) { __atomic_store_n(&s_ask.fps_limit, frames, __ATOMIC_RELEASE); }
u32 rsx_vulkan_backend_fps_limit(void) { return __atomic_load_n(&s_ask.fps_limit, __ATOMIC_ACQUIRE); }

static void vk_res_scale_init(void)
{
    const u32 asked = vk_env_number("PS3RECOMP_RES_SCALE");
    rsx_vulkan_backend_set_render_scale(asked < 10u ? asked * VK_SCALE_ONE : asked);
    rsx_vulkan_backend_set_shadow_scale(vk_env_number("PS3RECOMP_SHADOW_SCALE"));
    rsx_vulkan_backend_set_reflection_scale(vk_env_number("PS3RECOMP_REFLECTION_SCALE"));
    s_res_scale = rsx_vulkan_backend_render_scale();
    s_shadow_scale = rsx_vulkan_backend_shadow_scale();
    s_reflection_scale = rsx_vulkan_backend_reflection_scale();
    rsx_vulkan_backend_set_upscaling(vk_env_number_or("PS3RECOMP_UPSCALING", RSX_VULKAN_UPSCALING_OFF));
    s_upscaling = rsx_vulkan_backend_upscaling();
}

static int vk_power_of_two(u32 v) { return v && !(v & (v - 1u)); }

/* Whether a target of w x h guest pixels is half the scene both ways. Without a scene there is none. */
static int vk_half_scene(u32 w, u32 h) { return s_scene.width && w == s_scene.width / 2u && h == s_scene.height / 2u; }

/* The factor for a target of w x h guest pixels. */
static u32 vk_res_scale_for(u32 w, u32 h)
{
    u32 most = s_vk.max_dim ? s_vk.max_dim : 4096u, scale = s_res_scale;
    const u32 scene = vk_up_scale_for(w, h);
    if (scene) return vk_px(w, scene) <= most && vk_px(h, scene) <= most ? scene : VK_SCALE_ONE;
    if (w == h && w >= 1024u) {   /* a shadow map */
        if (s_shadow_scale > 1u && most > VK_SHADOW_MAX_DIM) most = VK_SHADOW_MAX_DIM;
        scale *= s_shadow_scale;
        while (scale > s_res_scale && vk_px(w, scale) > most) scale -= VK_SCALE_ONE;
        if (scale < s_res_scale) scale = s_res_scale;
    } else if (vk_half_scene(w, h)) {
        /* not above the render scale: its depth buffer is one of the screen's size, and is read at that factor */
        scale = s_effect_scale * VK_SCALE_ONE;
        if (scale > s_res_scale) scale = s_res_scale;
    } else if (w < 640u || h < 352u) {
        if (w < 256u || h < 256u || !vk_power_of_two(w) || !vk_power_of_two(h)) return VK_SCALE_ONE;
        /* its depth buffer is one of the screen's size, at the screen's factor, and has to hold it */
        scale = s_reflection_scale * VK_SCALE_ONE;
        if (scale > 2u * s_res_scale) scale = 2u * s_res_scale;
    }
    return vk_px(w, scale) <= most && vk_px(h, scale) <= most ? scale : VK_SCALE_ONE;
}

/* mnc: `pack` (vk_px_across) for a target of w x h guest pixels. Only what the whole picture is drawn into is
 * stretched: the display's own size and the scene's. Not a mirror, a reflection or a shadow map, and not the
 * small targets of effects: those are read from edge to edge, whatever the picture's shape. */
static u32 vk_pack_for(u32 w, u32 h)
{
    const u32 pack = vk_up_samples_for(w, h) * VK_PACK_ONE;
    /* Each side by itself: the display and the scene can share one depth buffer, as wide as the wider and as
     * high as the higher of the two. */
    const int across = w == s_vk.width || (s_scene.width && (w == s_scene.width || w == s_scene.width * s_scene.samples_x));
    const int down = h == s_vk.height || (s_scene.width && h == s_scene.height);
    const int picture = across && down;
    return picture ? (u32)(((u64)pack * VK_STRETCH_ONE + s_stretch / 2u) / s_stretch) : pack;
}

/* The offscreen target that presents go through, in pixels. */
static u32 vk_out_w(void) { return (u32)(((u64)vk_px(s_vk.width, s_res_scale) * s_stretch + VK_STRETCH_ONE / 2u) / VK_STRETCH_ONE); }
static u32 vk_out_h(void) { return vk_px(s_vk.height, s_res_scale); }

static void vk_window_drop(const char* why)
{
    if (why) VK_LOG("window disabled, continuing headless: %s\n", why);
    if (s_vk.device && pvkDeviceWaitIdle) {
        vk_device_idle();
        for (u32 i = 0; i < 8; i++)
            if (s_vk.sc_done[i]) {
                pvkDestroySemaphore(s_vk.device, s_vk.sc_done[i], NULL);
                s_vk.sc_done[i] = VK_NULL_HANDLE;
            }
        if (s_vk.sem_acquire) pvkDestroySemaphore(s_vk.device, s_vk.sem_acquire, NULL);
        if (s_vk.swapchain && pvkDestroySwapchainKHR)
            pvkDestroySwapchainKHR(s_vk.device, s_vk.swapchain, NULL);
    }
    if (s_vk.surface && s_vk.instance && pvkDestroySurfaceKHR)
        pvkDestroySurfaceKHR(s_vk.instance, s_vk.surface, NULL);
    if (s_vk.window) {
#ifdef _WIN32
        if (s_vk.fullscreen) ShowCursor(TRUE);
        s_vk.fullscreen = 0;
        DestroyWindow(s_vk.window);
#else
        SDL_DestroyWindow(s_vk.window);
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
#endif
    }
    s_vk.window = NULL;
    s_vk.surface = VK_NULL_HANDLE;
    s_vk.swapchain = VK_NULL_HANDLE;
    s_vk.sem_acquire = VK_NULL_HANDLE;
    s_vk.sc_count = 0;
    s_vk.windowed = 0;
}

static int s_vk_resized;   /* the window's size changed: the swapchain has to follow */

#ifdef _WIN32
/* Borderless fullscreen on the window's monitor, and back to the placement
 * the window had. */
static void vk_window_set_fullscreen(int on)
{
    if (!s_vk.window || on == s_vk.fullscreen) return;
    if (on) {
        MONITORINFO mi;
        memset(&mi, 0, sizeof mi);
        mi.cbSize = sizeof mi;
        s_vk.restore.length = sizeof s_vk.restore;
        if (!GetWindowPlacement(s_vk.window, &s_vk.restore) ||
            !GetMonitorInfoA(MonitorFromWindow(s_vk.window, MONITOR_DEFAULTTONEAREST), &mi))
            return;
        SetWindowLongPtrA(s_vk.window, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        SetWindowPos(s_vk.window, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        ShowCursor(FALSE);
    } else {
        SetWindowLongPtrA(s_vk.window, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
        SetWindowPlacement(s_vk.window, &s_vk.restore);
        SetWindowPos(s_vk.window, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        ShowCursor(TRUE);
    }
    s_vk.fullscreen = on;
    s_vk_resized = 1;
}

static LRESULT CALLBACK vk_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CLOSE:
        s_vk.window_closed = 1;
        return 0;   /* vk_window_drop destroys it on the backend's own terms */
    case WM_SIZE:
        s_vk_resized = 1;
        return 0;
    case WM_GETMINMAXINFO: {
        RECT r = { 0, 0, 320, 180 };
        AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
        ((MINMAXINFO*)lp)->ptMinTrackSize.x = r.right - r.left;
        ((MINMAXINFO*)lp)->ptMinTrackSize.y = r.bottom - r.top;
        return 0;
    }
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE) { s_vk.window_closed = 1; return 0; }
        if (wp == VK_F11 && !(lp & (1 << 30))) { vk_window_set_fullscreen(!s_vk.fullscreen); return 0; }
        break;
    case WM_SYSKEYDOWN:   /* Alt+Enter */
        if (wp == VK_RETURN && (lp & (1 << 29)) && !(lp & (1 << 30))) {
            vk_window_set_fullscreen(!s_vk.fullscreen);
            return 0;
        }
        break;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

static void vk_window_open(const char* title)
{
    if (!vk_env_on("PS3RECOMP_VK_WINDOW")) return;
    WNDCLASSEXA wc;
    memset(&wc, 0, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = vk_wndproc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.lpszClassName = "ps3recomp_vulkan";
    RegisterClassExA(&wc);   /* a second init finds the class already registered */
    RECT wr = { 0, 0, (LONG)s_vk.width, (LONG)s_vk.height };
    AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, FALSE);
    /* Keep the display awake, as the D3D12 and null backends do. */
    SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);
    s_vk.window_closed = 0;
    s_vk.fullscreen = 0;
    s_vk.window = CreateWindowExA(0, "ps3recomp_vulkan",
                                  title && title[0] ? title : "mnc-la-ps3recomp",
                                  WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT, CW_USEDEFAULT,
                                  wr.right - wr.left, wr.bottom - wr.top,
                                  NULL, NULL, GetModuleHandleA(NULL), NULL);
    s_vk.windowed = 1;
    if (!s_vk.window) {
        char why[128];
        snprintf(why, sizeof why, "CreateWindowEx failed (error %lu)", GetLastError());
        vk_window_drop(why);
        return;
    }
    /* PS3RECOMP_FULLSCREEN=1 (--fullscreen), the same for every backend; PS3RECOMP_VK_FULLSCREEN is the older name. */
    if (vk_env_on("PS3RECOMP_FULLSCREEN") || vk_env_on("PS3RECOMP_VK_FULLSCREEN"))
        vk_window_set_fullscreen(1);
    s_vk.inst_exts[0] = VK_KHR_SURFACE_EXTENSION_NAME;
    s_vk.inst_exts[1] = VK_KHR_WIN32_SURFACE_EXTENSION_NAME;
    s_vk.inst_ext_count = 2;
    const char* hold = getenv("PS3RECOMP_VK_HOLD");
    s_vk.hold_seconds = hold ? atof(hold) : 0.0;
    VK_LOG("window: Win32, %u surface extension(s)\n", s_vk.inst_ext_count);
}

static int vk_create_window_surface(void)
{
    PFN_vkCreateWin32SurfaceKHR create = (PFN_vkCreateWin32SurfaceKHR)
        pvkGetInstanceProcAddr(s_vk.instance, "vkCreateWin32SurfaceKHR");
    if (!create) return -1;
    VkWin32SurfaceCreateInfoKHR info = { .sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR,
                                         .hinstance = GetModuleHandleA(NULL), .hwnd = s_vk.window };
    return create(s_vk.instance, &info, NULL, &s_vk.surface) == VK_SUCCESS ? 0 : -1;
}

static void vk_window_drawable_size(int* w, int* h)
{
    RECT r = { 0, 0, 0, 0 };
    GetClientRect(s_vk.window, &r);
    *w = (int)(r.right - r.left); *h = (int)(r.bottom - r.top);
}

static int vk_window_minimized(void) { return IsIconic(s_vk.window) != 0; }

static const char* vk_window_error(void) { return "vkCreateWin32SurfaceKHR failed"; }
#else
static void vk_window_open(const char* title)
{
    if (!vk_env_on("PS3RECOMP_VK_WINDOW")) return;
    if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
        VK_LOG("window disabled, continuing headless: SDL video init failed: %s\n", SDL_GetError());
        return;
    }
    /* Resizable and maximizable; F11 or Alt+Enter switches to borderless fullscreen and back. The frame keeps its
     * aspect ratio inside whatever size the window has (vk_window_fit). */
    Uint32 flags = SDL_WINDOW_VULKAN | SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE;
    /* PS3RECOMP_FULLSCREEN=1 (--fullscreen), the same for every backend; PS3RECOMP_VK_FULLSCREEN is the older name. */
    if (vk_env_on("PS3RECOMP_FULLSCREEN") || vk_env_on("PS3RECOMP_VK_FULLSCREEN")) flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
    s_vk.window = SDL_CreateWindow(title && title[0] ? title : "mnc-la-ps3recomp",
                                   SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                   (int)s_vk.width, (int)s_vk.height, flags);
    s_vk.windowed = 1;          /* so vk_window_drop also shuts SDL video down */
    if (!s_vk.window) {
        char why[256];
        snprintf(why, sizeof why, "SDL_CreateWindow failed: %s", SDL_GetError());
        vk_window_drop(why);
        return;
    }
    SDL_SetWindowMinimumSize(s_vk.window, 320, 180);
    if (flags & SDL_WINDOW_FULLSCREEN_DESKTOP) SDL_ShowCursor(SDL_DISABLE);
    __atomic_store_n(&s_ask.fullscreen, (flags & SDL_WINDOW_FULLSCREEN_DESKTOP) != 0, __ATOMIC_RELEASE);
    unsigned n = 0;
    if (!SDL_Vulkan_GetInstanceExtensions(s_vk.window, &n, NULL) || n == 0 || n > 16 ||
        !SDL_Vulkan_GetInstanceExtensions(s_vk.window, &n, s_vk.inst_exts)) {
        char why[256];
        snprintf(why, sizeof why, "no Vulkan surface extensions (%s)", SDL_GetError());
        vk_window_drop(why);
        return;
    }
    s_vk.inst_ext_count = n;
    const char* hold = getenv("PS3RECOMP_VK_HOLD");
    s_vk.hold_seconds = hold ? atof(hold) : 0.0;
    VK_LOG("window: SDL video driver '%s', %u surface extension(s)\n",
           SDL_GetCurrentVideoDriver(), n);
}

static int vk_create_window_surface(void)
{
    return SDL_Vulkan_CreateSurface(s_vk.window, s_vk.instance, &s_vk.surface) ? 0 : -1;
}

static void vk_window_drawable_size(int* w, int* h)
{
    SDL_Vulkan_GetDrawableSize(s_vk.window, w, h);
}

static int vk_window_minimized(void)
{
    return (SDL_GetWindowFlags(s_vk.window) & SDL_WINDOW_MINIMIZED) != 0;
}

/* mnc: borderless full screen on the window's display, and back. On the thread that pumps the messages. */
static void vk_window_set_fullscreen(int on)
{
    if (SDL_SetWindowFullscreen(s_vk.window, on ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0) == 0) {
        SDL_ShowCursor(on ? SDL_DISABLE : SDL_ENABLE);
        __atomic_store_n(&s_ask.fullscreen, on, __ATOMIC_RELEASE);
    }
    s_vk_resized = 1;
}

static const char* vk_window_error(void) { return SDL_GetError(); }
#endif

/* mnc: how frames are handed to the monitor, see rsx_vulkan_backend_set_vsync. FIFO is the one mode every
 * driver has. */
static int s_vsync = 1;
static VkPresentModeKHR vk_present_mode(void)
{
    VkPresentModeKHR modes[16];
    u32 count = 16u;
    int immediate = 0;
    if (s_vsync) return VK_PRESENT_MODE_FIFO_KHR;
    const VkResult r = pvkGetPhysicalDeviceSurfacePresentModesKHR(s_vk.phys, s_vk.surface, &count, modes);
    if (r != VK_SUCCESS && r != VK_INCOMPLETE) return VK_PRESENT_MODE_FIFO_KHR;
    for (u32 i = 0; i < count; i++) {
        if (modes[i] == VK_PRESENT_MODE_MAILBOX_KHR) return modes[i];
        if (modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) immediate = 1;
    }
    return immediate ? VK_PRESENT_MODE_IMMEDIATE_KHR : VK_PRESENT_MODE_FIFO_KHR;
}

/* 0 on success, 1 when the window has no drawable area right now (the old swapchain is kept), -1 on failure. */
static int vk_create_swapchain(void)
{
    VkSurfaceCapabilitiesKHR caps;
    VK_CHECK(pvkGetPhysicalDeviceSurfaceCapabilitiesKHR(s_vk.phys, s_vk.surface, &caps),
             "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        VK_LOG("swapchain images cannot be blit destinations\n"); return -1;
    }

    u32 nf = 0;
    VK_CHECK(pvkGetPhysicalDeviceSurfaceFormatsKHR(s_vk.phys, s_vk.surface, &nf, NULL),
             "vkGetPhysicalDeviceSurfaceFormatsKHR");
    if (nf == 0) { VK_LOG("surface reports no formats\n"); return -1; }
    if (nf > 64) nf = 64;
    VkSurfaceFormatKHR fmts[64];
    /* mnc: RADV on Wayland lists more than 64 formats (every colour space), so
     * the clipped query returns VK_INCOMPLETE -- a success code that still
     * fills the 64 entries. Only a real error drops the window. */
    {
        VkResult fr = pvkGetPhysicalDeviceSurfaceFormatsKHR(s_vk.phys, s_vk.surface, &nf, fmts);
        if (fr != VK_SUCCESS && fr != VK_INCOMPLETE) {
            VK_LOG("vkGetPhysicalDeviceSurfaceFormatsKHR failed (VkResult %d)\n", (int)fr); return -1;
        }
    }
    /* UNORM, not SRGB: the offscreen target holds the guest's values as-is. */
    VkSurfaceFormatKHR fmt = fmts[0];
    if (nf == 1 && fmts[0].format == VK_FORMAT_UNDEFINED) {
        fmt.format = VK_FORMAT_B8G8R8A8_UNORM;
    } else {
        static const VkFormat pref[] = { VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM };
        int found = 0;
        for (size_t k = 0; k < 2 && !found; k++)
            for (u32 i = 0; i < nf; i++)
                if (fmts[i].format == pref[k]) { fmt = fmts[i]; found = 1; break; }
    }
    VkFormatProperties fp;
    pvkGetPhysicalDeviceFormatProperties(s_vk.phys, fmt.format, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
        VK_LOG("swapchain format %d cannot be a blit destination\n", (int)fmt.format); return -1;
    }

    VkExtent2D ext = caps.currentExtent;
    if (ext.width == 0xFFFFFFFFu) {
        int w = 0, hh = 0;
        vk_window_drawable_size(&w, &hh);
        ext.width = (u32)w; ext.height = (u32)hh;
        if (ext.width  < caps.minImageExtent.width)  ext.width  = caps.minImageExtent.width;
        if (ext.height < caps.minImageExtent.height) ext.height = caps.minImageExtent.height;
        if (ext.width  > caps.maxImageExtent.width)  ext.width  = caps.maxImageExtent.width;
        if (ext.height > caps.maxImageExtent.height) ext.height = caps.maxImageExtent.height;
    }
    if (!ext.width || !ext.height) return 1;   /* minimized: no drawable area, try again once it is shown */

    u32 count = caps.minImageCount + 1;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;

    static const VkCompositeAlphaFlagBitsKHR alphas[] = {
        VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
        VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR, VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR,
    };
    VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    for (size_t k = 0; k < 4; k++)
        if (caps.supportedCompositeAlpha & alphas[k]) { alpha = alphas[k]; break; }

    const VkPresentModeKHR present_mode = vk_present_mode();   /* mnc */
    VkSwapchainKHR old = s_vk.swapchain;
    VkSwapchainCreateInfoKHR sci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = s_vk.surface, .minImageCount = count,
        .imageFormat = fmt.format, .imageColorSpace = fmt.colorSpace,
        .imageExtent = ext, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = caps.currentTransform, .compositeAlpha = alpha,
        .presentMode = present_mode,
        .clipped = VK_TRUE, .oldSwapchain = old,
    };
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    VkResult r = pvkCreateSwapchainKHR(s_vk.device, &sci, NULL, &sc);
    if (old) pvkDestroySwapchainKHR(s_vk.device, old, NULL);
    s_vk.swapchain = VK_NULL_HANDLE;
    if (r != VK_SUCCESS) { VK_LOG("vkCreateSwapchainKHR failed (VkResult %d)\n", (int)r); return -1; }
    s_vk.swapchain = sc;

    u32 n = 0;
    VK_CHECK(pvkGetSwapchainImagesKHR(s_vk.device, sc, &n, NULL), "vkGetSwapchainImagesKHR");
    if (n == 0 || n > 8) { VK_LOG("unsupported swapchain image count %u\n", n); return -1; }
    VK_CHECK(pvkGetSwapchainImagesKHR(s_vk.device, sc, &n, s_vk.sc_images), "vkGetSwapchainImagesKHR");

    for (u32 i = 0; i < 8; i++)
        if (s_vk.sc_done[i]) {
            pvkDestroySemaphore(s_vk.device, s_vk.sc_done[i], NULL);
            s_vk.sc_done[i] = VK_NULL_HANDLE;
        }
    VkSemaphoreCreateInfo semi = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    for (u32 i = 0; i < n; i++)
        VK_CHECK(pvkCreateSemaphore(s_vk.device, &semi, NULL, &s_vk.sc_done[i]), "vkCreateSemaphore");

    s_vk.sc_extent = ext;
    s_vk.sc_count = n;
    VK_LOG("window swapchain %ux%u, %u images, format %d, %s\n", ext.width, ext.height, n, (int)fmt.format,
           present_mode == VK_PRESENT_MODE_FIFO_KHR ? "vsync" : present_mode == VK_PRESENT_MODE_MAILBOX_KHR ? "no vsync (mailbox)"
                                                                                                            : "no vsync (immediate)");
    return 0;
}

/* The window changed size (or fullscreen state) since the swapchain was made: it is recreated before the next acquire.
 * Also set while the window is minimized, when there is no drawable area to make one for. (Defined with the
 * functions that switch to full screen, which set it.) */

/* Minimized, or no drawable area: nothing can be presented, and a swapchain cannot be created for it. */
static int vk_window_hidden(void)
{
    int w = 0, h = 0;
    if (vk_window_minimized()) return 1;
    vk_window_drawable_size(&w, &h);
    return w <= 0 || h <= 0;
}

static void vk_swapchain_lost(void)
{
    if (vk_window_hidden()) { s_vk_resized = 1; return; }   /* recreated once it is shown again */
    vk_device_idle();
    const int r = vk_create_swapchain();
    s_vk_resized = r > 0;     /* the surface is 0x0 before SDL reports the window minimized */
    if (r < 0) vk_window_drop("the swapchain could not be recreated");
}

/* Where the frame goes in the swapchain image: the largest rectangle of the frame's aspect ratio, centred. The rest
 * of the image is black (letterbox or pillarbox). */
typedef struct { u32 x, y, w, h; } vk_rect;

static vk_rect vk_window_fit(void)
{
    const u32 dw = s_vk.sc_extent.width, dh = s_vk.sc_extent.height;
    const u32 pw = vk_out_w(), ph = vk_out_h();   /* mnc: the picture's own shape, not always the title's (s_stretch) */
    vk_rect r = { 0, 0, dw, dh };
    if (!pw || !ph) return r;
    if ((u64)dw * ph > (u64)dh * pw) r.w = (u32)(((u64)dh * pw + ph / 2) / ph);
    else r.h = (u32)(((u64)dw * ph + pw / 2) / pw);
    /* mnc: a picture's width is a whole number of pixels, so it can miss the window's shape by a hair: no bars for that */
    if (dw - r.w <= 2u) r.w = dw;
    if (dh - r.h <= 2u) r.h = dh;
    r.x = (dw - r.w) / 2;
    r.y = (dh - r.h) / 2;
    return r;
}

/* Record the blit of the offscreen target into swapchain image `idx`
 * (letterboxed to the frame's aspect ratio), leaving it in PRESENT_SRC. */
static void vk_record_window_blit(VkCommandBuffer cb, u32 idx)
{
    vk_rp_close();   /* mnc: end a merged render pass first (vk_eng_draw) */
    vk_barrier_image_on(cb, s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = 0, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = s_vk.sc_images[idx], .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          0, 0, NULL, 0, NULL, 1, &b);
    const vk_rect fit = vk_window_fit();
    if (fit.w != s_vk.sc_extent.width || fit.h != s_vk.sc_extent.height) {
        /* The bars. The clear and the blit write disjoint pixels, so they need no barrier between them. */
        static const VkClearColorValue black = { { 0.0f, 0.0f, 0.0f, 1.0f } };
        pvkCmdClearColorImage(cb, s_vk.sc_images[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1,
                              &b.subresourceRange);
    }
    VkImageBlit blit = {
        .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .srcOffsets = { { 0, 0, 0 }, { (int32_t)vk_out_w(), (int32_t)vk_out_h(), 1 } },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .dstOffsets = { { (int32_t)fit.x, (int32_t)fit.y, 0 },
                        { (int32_t)(fit.x + fit.w), (int32_t)(fit.y + fit.h), 1 } },
    };
    pvkCmdBlitImage(cb, s_vk.color.img, VK_IMAGE_LAYOUT_GENERAL,
                    s_vk.sc_images[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    1, &blit, VK_FILTER_LINEAR);
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = 0;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                          0, 0, NULL, 0, NULL, 1, &b);
}

/* Blit the offscreen target into the next swapchain image and present it. */
static void vk_present_window(void)
{
    if (!s_vk.windowed || !s_vk.swapchain) return;
    if (vk_window_hidden()) return;
    if (s_vk_resized) {
        vk_swapchain_lost();
        if (!s_vk.windowed || s_vk_resized) return;
    }

    u32 idx = 0;
    VkResult r = pvkAcquireNextImageKHR(s_vk.device, s_vk.swapchain, UINT64_MAX,
                                        s_vk.sem_acquire, VK_NULL_HANDLE, &idx);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) { vk_swapchain_lost(); return; }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
        VK_LOG("vkAcquireNextImageKHR failed (VkResult %d)\n", (int)r); return;
    }

    /* The present's own command buffer: free, since every caller has waited
     * for its read-back copy (present_fence) first. */
    VkCommandBuffer cb = s_vk.present_cmd;
    if (pvkResetCommandBuffer(cb, 0) != VK_SUCCESS) { VK_LOG("vkResetCommandBuffer (window) failed\n"); return; }
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    if (pvkBeginCommandBuffer(cb, &bi) != VK_SUCCESS) { VK_LOG("vkBeginCommandBuffer (window) failed\n"); return; }
    vk_record_window_blit(cb, idx);
    if (pvkEndCommandBuffer(cb) != VK_SUCCESS) { VK_LOG("vkEndCommandBuffer failed\n"); return; }

    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &s_vk.sem_acquire,
        .pWaitDstStageMask = &wait_stage,
        .commandBufferCount = 1, .pCommandBuffers = &cb,
        .signalSemaphoreCount = 1, .pSignalSemaphores = &s_vk.sc_done[idx],
    };
    pvkResetFences(s_vk.device, 1, &s_vk.window_fence);
    if (vk_queue_submit(&si, s_vk.window_fence) != VK_SUCCESS) {
        VK_LOG("vkQueueSubmit (window) failed\n"); return;
    }
    pvkWaitForFences(s_vk.device, 1, &s_vk.window_fence, VK_TRUE, UINT64_MAX);

    VkPresentInfoKHR pi = {
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &s_vk.sc_done[idx],
        .swapchainCount = 1, .pSwapchains = &s_vk.swapchain, .pImageIndices = &idx,
    };
    r = vk_queue_present(&pi);
    if (s_vk.fps_on && (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR))
        metal_frame_rate_presented(&s_vk.fps, vk_now_seconds());
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) vk_swapchain_lost();
    else if (r != VK_SUCCESS) VK_LOG("vkQueuePresentKHR failed (VkResult %d)\n", (int)r);
}

/* mnc: frames the title has flipped so far. Diagnostics outside the backend
 * read it to relate their own figures to frames (SPURS_JC_STATS). */
unsigned long g_rsx_guest_flip_count = 0;

static double vk_now_seconds(void)
{
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

/* present_mu held. Same line shape as the Metal backend's, plus the clock.
 * `final` reports the partial last interval at shutdown. */
static void vk_fps_report(int final)
{
    const double now = vk_now_seconds();
    if (final ? (s_vk.fps.guest == 0 && s_vk.fps.displayed == 0) : now - s_vk.fps.epoch < 1.0) return;
    MetalFrameRateSample r = metal_frame_rate_sample(&s_vk.fps, now);
    fprintf(stderr, "[RSX FPS] display=%.2f guest=%.2f avg_ms=%.2f p95_ms=%.2f max_ms=%.2f age_s=%.2f clock=host_present_call window=%d\n",
            r.display_fps, r.guest_fps, r.average_ms, r.p95_ms, r.worst_ms, r.age_seconds, s_vk.windowed && s_vk.swapchain ? 1 : 0);
}

/* mnc: write the dump to <path>.tmp and rename it over <path>, so a reader polling
 * the file never sees a half-written frame (torn dumps looked like half renders).
 * A path holding "%u" gets the present count, which keeps every dump instead of
 * only the latest (PS3RECOMP_VK_DUMP=/dir/frame_%06u.ppm). */
static void vk_dump_ppm(const unsigned char* rgba)
{
    char final_path[1024], temp_path[1040];
    if (strstr(s_vk.dump_path, "%u") || strstr(s_vk.dump_path, "%06u"))
        snprintf(final_path, sizeof final_path, s_vk.dump_path, (unsigned)s_vk.presented);
    else
        snprintf(final_path, sizeof final_path, "%s", s_vk.dump_path);
    snprintf(temp_path, sizeof temp_path, "%s.tmp", final_path);
    FILE* f = fopen(temp_path, "wb");
    if (!f) { VK_LOG("cannot open %s for the frame dump\n", temp_path); return; }
    fprintf(f, "P6\n%u %u\n255\n", vk_out_w(), vk_out_h());
    for (size_t i = 0; i < (size_t)vk_out_w() * vk_out_h(); i++)
        fwrite(rgba + i * 4, 1, 3, f);
    fclose(f);
    rename(temp_path, final_path);
}

/* ---------------------------------------------------------------------------
 * Present
 *
 * A read-back present (the default) comes in two halves. The first records,
 * on the present's own command buffer,
 * whatever puts the frame into the offscreen target (the engine's blit of
 * the flipped surface) and the copy of that target into `readback`, and
 * submits it without waiting. The second waits for it, reads the centre
 * pixel and the frame dump back, and blits the target into the window.
 *
 * The first half reads the frame, so it must not run while the walker is
 * recording; the second touches only the target, `readback` and the
 * present's own objects, none of which the engine path draws into, so a host
 * can run it on a thread of its own beside the walker
 * (rsx_vulkan_backend_present_begin / _finish). On the fixed-function path
 * the walker draws into the target itself, so there the second half always
 * follows the first at once.
 *
 * Each such present waits on the CPU twice: for the copy (and so for all of
 * the frame's GPU work) and for the window blit. With
 * PS3RECOMP_VK_DIRECT_PRESENT=1 an engine-path present is direct instead, as
 * on Metal: the flipped surface's blit and the window blit go into one
 * command buffer that waits for the swapchain image on the GPU and signals
 * its present, and the CPU waits for nothing. A ring of VK_PRESENT_SLOTS
 * command buffers and fences keeps frames in flight. Direct presents read
 * nothing back, so the presents PS3RECOMP_VK_DUMP writes, and every present
 * on the fixed-function path, stay read-back presents.
 * -------------------------------------------------------------------------*/

/* mnc: for comparing within one run (SPURS_AB=gwait): 1 = wait for the GPU as often as before, one
 * batch in flight and every present read back. */
volatile int g_vk_old_waits;

static int vk_present_direct_wanted(void)
{
    static int enabled = -1;
    if (enabled < 0) enabled = vk_env_on("PS3RECOMP_VK_DIRECT_PRESENT");
    if (!enabled || !s_vk.eng_active || g_vk_old_waits) return 0;
    /* A dump reads back only the presents it writes. */
    return !(s_vk.dump_path && ((s_vk.presented + 1u) % s_vk.dump_every) == 0);
}

/* Wait until the GPU is done with every present in flight (an image is about
 * to be destroyed). Safe from any thread: a slot's fence is reset only when a
 * present starts, which never runs alongside the walker. */
static void vk_pt_wait_stages(void);
static void vk_present_wait_gpu(void)
{
    for (u32 i = 0; i < VK_PRESENT_SLOTS; i++)
        if (__atomic_load_n(&s_vk.present_busy[i], __ATOMIC_ACQUIRE) && s_vk.present_fences[i])
            pvkWaitForFences(s_vk.device, 1, &s_vk.present_fences[i], VK_TRUE, UINT64_MAX);
    vk_pt_wait_stages();   /* a present thread's copies out of a surface */
}

/* present_mu held: finish a read-back present -- wait for its copy, keep the
 * centre pixel and the dump, then show it in the window. */
/* mnc: the flip, for a port's frame trace */
static void vk_trace_flip(void)
{
    void (*const trace)(char, uint32_t, uint32_t, long long) = __atomic_load_n(&ps3_frame_trace, __ATOMIC_ACQUIRE);
    if (!trace) return;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    trace('f', 0, 0, (long long)now.tv_sec * 1000000000ll + now.tv_nsec);
}

static void vk_present_complete_locked(void)
{
    if (!s_vk.present_inflight) return;
    const double wait_start = vk_now_seconds();
    pvkWaitForFences(s_vk.device, 1, &s_vk.present_fence, VK_TRUE, UINT64_MAX);
    vk_wait_count(__LINE__, wait_start);
    __atomic_store_n(&s_vk.present_busy[s_vk.present_slot], 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_vk.present_inflight, 0, __ATOMIC_RELEASE);

    vk_invalidate(&s_vk.readback);
    const unsigned char* px = (const unsigned char*)s_vk.readback.ptr;
    size_t c = ((size_t)(vk_out_h() / 2) * vk_out_w() + vk_out_w() / 2) * 4;
    s_vk.last_center = ((u32)px[c] << 16) | ((u32)px[c + 1] << 8) | (u32)px[c + 2];
    s_vk.presented++;
    s_vk.present_readback_count++;
    if (s_vk.dump_path && (s_vk.presented % s_vk.dump_every) == 0) vk_dump_ppm(px);
    if (s_vk.fps_on) metal_frame_rate_guest(&s_vk.fps);
    vk_trace_flip();
    __atomic_fetch_add(&g_rsx_guest_flip_count, 1, __ATOMIC_RELAXED);   /* mnc: see its definition */
    vk_present_window();
    if (s_vk.fps_on) vk_fps_report(0);
}

/* present_mu held: a previous read-back present finished, the next ring
 * slot's earlier present complete, and its command buffer begun after
 * everything submitted so far. */
static VkCommandBuffer vk_present_record_begin(void)
{
    vk_present_complete_locked();
    const u32 slot = (s_vk.present_slot + 1u) % VK_PRESENT_SLOTS;
    if (s_vk.present_busy[slot]) {
        const double wait_start = vk_now_seconds();
        pvkWaitForFences(s_vk.device, 1, &s_vk.present_fences[slot], VK_TRUE, UINT64_MAX);
        vk_wait_count(__LINE__, wait_start);
        __atomic_store_n(&s_vk.present_busy[slot], 0, __ATOMIC_RELEASE);
    }
    s_vk.present_slot = slot;
    s_vk.present_cmd = s_vk.present_cmds[slot];
    s_vk.present_fence = s_vk.present_fences[slot];
    VkCommandBuffer cb = s_vk.present_cmd;
    if (pvkResetCommandBuffer(cb, 0) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    if (pvkBeginCommandBuffer(cb, &bi) != VK_SUCCESS) return VK_NULL_HANDLE;
    vk_cmd_after_everything(cb);
    return cb;
}

/* present_mu held: a direct present -- the window blit recorded after the
 * frame's, the submission waiting for the swapchain image on the GPU and
 * signalling its present. Nothing waits on the CPU. */
static void vk_present_direct_end(VkCommandBuffer cb)
{
    const u32 slot = s_vk.present_slot;
    u32 idx = 0;
    int window = s_vk.windowed && s_vk.swapchain && !vk_window_hidden();
    if (window && s_vk_resized) {
        vk_swapchain_lost();
        window = s_vk.windowed && s_vk.swapchain && !s_vk_resized;
    }
    VkSemaphore acquire = VK_NULL_HANDLE;
    if (window) {
        if (!s_vk.present_acquire[slot]) {
            VkSemaphoreCreateInfo semi = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
            if (pvkCreateSemaphore(s_vk.device, &semi, NULL, &s_vk.present_acquire[slot]) != VK_SUCCESS)
                s_vk.present_acquire[slot] = VK_NULL_HANDLE;
        }
        acquire = s_vk.present_acquire[slot];
        VkResult r = acquire ? pvkAcquireNextImageKHR(s_vk.device, s_vk.swapchain, UINT64_MAX,
                                                      acquire, VK_NULL_HANDLE, &idx)
                             : VK_ERROR_INITIALIZATION_FAILED;
        if (r == VK_ERROR_OUT_OF_DATE_KHR) { vk_swapchain_lost(); window = 0; }
        else if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
            VK_LOG("vkAcquireNextImageKHR failed (VkResult %d)\n", (int)r); window = 0;
        }
        if (window) vk_record_window_blit(cb, idx);
    }
    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                        .waitSemaphoreCount = window ? 1u : 0u, .pWaitSemaphores = &acquire,
                        .pWaitDstStageMask = &wait_stage,
                        .commandBufferCount = 1, .pCommandBuffers = &cb,
                        .signalSemaphoreCount = window ? 1u : 0u,
                        .pSignalSemaphores = window ? &s_vk.sc_done[idx] : NULL };
    pvkResetFences(s_vk.device, 1, &s_vk.present_fence);
    if (pvkEndCommandBuffer(cb) != VK_SUCCESS || vk_queue_submit(&si, s_vk.present_fence) != VK_SUCCESS) {
        VK_LOG("vkQueueSubmit (direct present) failed\n");
        if (window) {
            /* The acquire signalled a semaphore nothing will wait on: retire it. */
            vk_device_idle();
            pvkDestroySemaphore(s_vk.device, acquire, NULL);
            s_vk.present_acquire[slot] = VK_NULL_HANDLE;
        }
        return;
    }
    __atomic_store_n(&s_vk.present_busy[slot], 1, __ATOMIC_RELEASE);
    s_vk.present_order = 1;
    s_vk.presented++;
    s_vk.present_direct++;
    /* mnc: count it the way vk_present_complete_locked does: the frame rate line and what reads it */
    if (s_vk.fps_on) metal_frame_rate_guest(&s_vk.fps);
    vk_trace_flip();
    __atomic_fetch_add(&g_rsx_guest_flip_count, 1, __ATOMIC_RELAXED);
    if (window) {
        VkPresentInfoKHR pi = {
            .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
            .waitSemaphoreCount = 1, .pWaitSemaphores = &s_vk.sc_done[idx],
            .swapchainCount = 1, .pSwapchains = &s_vk.swapchain, .pImageIndices = &idx,
        };
        VkResult r = vk_queue_present(&pi);
        if (s_vk.fps_on && (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR))   /* mnc */
            metal_frame_rate_presented(&s_vk.fps, vk_now_seconds());
        if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) vk_swapchain_lost();
        else if (r != VK_SUCCESS) VK_LOG("vkQueuePresentKHR failed (VkResult %d)\n", (int)r);
    }
    if (s_vk.fps_on) vk_fps_report(0);   /* mnc */
}

/* present_mu held: end the present's recording and submit it -- direct when
 * asked for (above), else copy the target out, submit, and finish at once
 * unless a host asked for the halves separately on the engine path. */
static void vk_notice_draw(VkCommandBuffer cb);   /* mnc: see rsx_vk_notice.h */
static void vk_present_record_end(VkCommandBuffer cb)
{
    vk_rp_close();   /* mnc: end a merged render pass first (vk_eng_draw) */
    vk_notice_draw(cb);   /* mnc */
    if (vk_present_direct_wanted()) { vk_present_direct_end(cb); return; }
    const u32 slot = s_vk.present_slot;
    vk_barrier_image_on(cb, s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    VkBufferImageCopy region = {
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageExtent = { vk_out_w(), vk_out_h(), 1 },
    };
    pvkCmdCopyImageToBuffer(cb, s_vk.color.img, VK_IMAGE_LAYOUT_GENERAL,
                            s_vk.readback.buf, 1, &region);
    VkBufferMemoryBarrier host = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = s_vk.readback.buf, .offset = 0, .size = VK_WHOLE_SIZE,
    };
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                          0, 0, NULL, 1, &host, 0, NULL);
    if (pvkEndCommandBuffer(cb) != VK_SUCCESS) { VK_LOG("vkEndCommandBuffer (present) failed\n"); return; }
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                        .commandBufferCount = 1, .pCommandBuffers = &cb };
    pvkResetFences(s_vk.device, 1, &s_vk.present_fence);
    if (vk_queue_submit(&si, s_vk.present_fence) != VK_SUCCESS) {
        VK_LOG("vkQueueSubmit (present) failed\n"); return;
    }
    __atomic_store_n(&s_vk.present_busy[slot], 1, __ATOMIC_RELEASE);
    __atomic_store_n(&s_vk.present_inflight, 1, __ATOMIC_RELEASE);
    s_vk.present_order = 1;
    if (!(s_vk.present_split && s_vk.eng_active)) vk_present_complete_locked();
}

static void vk_cb_present(void* ud, u32 buffer_id)
{
    (void)ud; (void)buffer_id;
    if (!s_vk.device) return;
    pthread_mutex_lock(&s_vk.present_mu);
    VkCommandBuffer cb = vk_present_record_begin();
    if (cb) vk_present_record_end(cb);
    pthread_mutex_unlock(&s_vk.present_mu);
    s_g.last_draws = s_g.draws;
    s_g.draws = 0;
}

/* ---------------------------------------------------------------------------
 * Register-file draw engine backend (rsx_draw_engine.h)
 *
 * The path the Metal backend takes: the shared engine walks the register
 * file, owns surfaces, texture caching, vertex compaction and pipeline keys,
 * and drives this backend through rsx_draw_backend. Selected with
 * PS3RECOMP_RSX_ENGINE=dispatch; only one of the two paths is registered at a
 * time, since the FIFO walker feeds both and would record every draw twice.
 *
 * Every operation is still one synchronous submission, so submit_and_wait has
 * nothing left to do by the time the engine calls it -- which is exactly the
 * contract it asks for (staging is free to reuse on return).
 *
 * Stage E1: colour and depth targets, clears, present and readback.
 * Pipelines, draws and textures are the next stages; until then
 * pipeline_create reports 0, which the engine caches as "cannot build".
 * -------------------------------------------------------------------------*/
/* mnc: room for every texture the engine may cache plus surfaces and views,
 * as the Metal backend sizes it; a fixed 2048 assumed the default 1024-texture
 * cache and would run out when a title builds with a larger one. */
#define VK_ENG_MAX_OBJ (2048 + 2 * RSX_DRAW_ENGINE_TEXTURE_CACHE)

enum { VK_ENG_FREE = 0, VK_ENG_COLOR, VK_ENG_DEPTH, VK_ENG_TEXTURE, VK_ENG_VIEW };

typedef struct vk_eng_obj {
    u8       kind;
    VkFormat fmt;
    u32      bpp;                    /* bytes per texel, 0 for depth     */
    u32      w, h;                   /* guest pixels                        */
    u32      scale;                  /* mnc: pixels of the image for 100 of them in both directions, 0 = 100.
                                      * A depth target's: of what was last drawn into it, up to image_scale */
    u32      image_scale;            /* mnc: depth target only: the scale its image was made for */
    u32      pack;                   /* mnc: its own factor from left to right (vk_px_across), 0 = VK_PACK_ONE.
                                      * A depth target's: of what was last drawn into it, like scale */
    u32      image_pack;             /* mnc: depth target only: what its image was made for */
    vk_image im;                     /* a VIEW owns only im.view            */
    u32      block;                  /* bytes per 4x4 block, 0 = not BC     */
    u32      surface, remap, rsx_fmt;/* VIEW: what it is a view of. TEXTURE: its crossbar and format */
    u8       cube;                   /* TEXTURE: six layers, a CUBE view    */
    u8       snapshot;               /* COLOR: a feedback copy (1) or a depth conversion (2), never a target */
    u8       shown;                  /* mnc: COLOR: has been presented, so it is one of the title's display buffers */
    u32      mips;                   /* TEXTURE: levels the image was created with */
    u32      filled[3];              /* mnc: TEXTURE: bit face * 16 + level: brought over once (see s_fill) */
    u8       no_srgb;                /* mnc: im.srgb was asked for, but this has none (vk_eng_srgb_view) */
} vk_eng_obj;

static vk_eng_obj s_eobj[VK_ENG_MAX_OBJ];

/* Defined with the E2 pipeline state further down. */
static void vk_eng_drop_framebuffers(void);
static void vk_eng2_shutdown(void* user);
/* mnc: depth_as_color, defined after the E2 pipelines. */
static void vk_dac_forget(u32 handle);
static void vk_dac_shutdown(void);
/* mnc: antialiasing, rsx_vk_antialias.h */
static void vk_aa_watch(u32 target);
static void vk_aa_presented(u32 surface);
static void vk_aa_drop_shown(void);
static void vk_aa_shutdown(void);
static void vk_notice_shutdown(void);   /* mnc: see rsx_vk_notice.h */
static int vk_up_works(void);
static void vk_up_take_constants(const void* data, u32 bytes);
static void vk_up_presented(void);
static void vk_up_forget(u32 handle);
static void vk_up_drop_size(void);
static void vk_up_shutdown(void);
static int vk_depth_sampled_ok(void);
/* mnc: vk_eng_obj.snapshot values. A feedback copy goes back to the snapshot
 * pool when released; a depth conversion (vk_eng_depth_as_color) is destroyed. */
enum { VK_ENG_SNAPSHOT_COPY = 1, VK_ENG_SNAPSHOT_DEPTH = 2 };

static struct {
    u32 rt[RSX_BE_MAX_COLOR_TARGETS], nrt, depth;
} s_eng_bound;

static VkFormat vk_eng_format(rsx_be_format f, u32* bpp)
{
    switch (f) {
    case RSX_BE_FMT_R8:            *bpp = 1;  return VK_FORMAT_R8_UNORM;
    case RSX_BE_FMT_R8G8:          *bpp = 2;  return VK_FORMAT_R8G8_UNORM;
    case RSX_BE_FMT_R8G8B8A8:      *bpp = 4;  return VK_FORMAT_R8G8B8A8_UNORM;
    case RSX_BE_FMT_R16:           *bpp = 2;  return VK_FORMAT_R16_UNORM;
    case RSX_BE_FMT_R16G16:        *bpp = 4;  return VK_FORMAT_R16G16_UNORM;
    case RSX_BE_FMT_R16G16F:       *bpp = 4;  return VK_FORMAT_R16G16_SFLOAT;
    case RSX_BE_FMT_R16G16B16A16F: *bpp = 8;  return VK_FORMAT_R16G16B16A16_SFLOAT;
    case RSX_BE_FMT_R32F:          *bpp = 4;  return VK_FORMAT_R32_SFLOAT;
    case RSX_BE_FMT_R32G32B32A32F: *bpp = 16; return VK_FORMAT_R32G32B32A32_SFLOAT;
    case RSX_BE_FMT_BC1:           *bpp = 8;  return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;  /* per block */
    case RSX_BE_FMT_BC2:           *bpp = 16; return VK_FORMAT_BC2_UNORM_BLOCK;
    case RSX_BE_FMT_BC3:           *bpp = 16; return VK_FORMAT_BC3_UNORM_BLOCK;
    default:                       *bpp = 0;  return VK_FORMAT_UNDEFINED;
    }
}

/* Colour formats the E2 passes render into: RGBA8 for ordinary and display
 * targets, RGBA16F for SET_SURFACE_FORMAT 0xB HDR targets, and R32F / RGBA32F
 * for the float targets a title renders small reductions into. All four are
 * required colour attachment formats in Vulkan 1.0; blending is guaranteed only
 * for the first two (see vk_eng_rt_blendable). */
#define VK_ENG_RT_FORMATS 4
static int vk_eng_rt_index(VkFormat f)
{
    switch (f) {
    case VK_FORMAT_R8G8B8A8_UNORM:      return 0;
    case VK_FORMAT_R16G16B16A16_SFLOAT: return 1;
    case VK_FORMAT_R32_SFLOAT:          return 2;
    case VK_FORMAT_R32G32B32A32_SFLOAT: return 3;
    default:                            return -1;
    }
}

/* Whether the device blends into colour format `f` (guaranteed for RGBA8 and
 * RGBA16F, optional for 32-bit float formats). */
static int vk_eng_rt_blendable(VkFormat f)
{
    if (f == VK_FORMAT_R8G8B8A8_UNORM || f == VK_FORMAT_R16G16B16A16_SFLOAT) return 1;
    VkFormatProperties fp;
    pvkGetPhysicalDeviceFormatProperties(s_vk.phys, f, &fp);
    return (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) != 0;
}

/* The largest image side the engine creates: the device's own limit once a
 * device is picked, the 4096 Vulkan guarantees before. */
static u32 vk_max_dim(void) { return s_vk.max_dim ? s_vk.max_dim : 4096u; }

static u32 vk_eng_alloc(void)
{
    /* Hand out slots round-robin rather than lowest-first, so a handle the
     * engine releases is not immediately reused: a late or duplicated release
     * of an old handle then finds a free slot instead of a live object. */
    static u32 cursor;
    for (u32 step = 0; step < VK_ENG_MAX_OBJ - 1; step++) {
        const u32 i = 1 + (cursor + step) % (VK_ENG_MAX_OBJ - 1);
        if (s_eobj[i].kind == VK_ENG_FREE) {
            cursor = i % (VK_ENG_MAX_OBJ - 1);
            return i;
        }
    }
    VK_LOG("engine: object table full (%d)\n", VK_ENG_MAX_OBJ);
    return 0;
}

static vk_eng_obj* vk_eng_get(u32 handle, int kind)
{
    if (!handle || handle >= VK_ENG_MAX_OBJ) return NULL;
    vk_eng_obj* o = &s_eobj[handle];
    return (o->kind == kind) ? o : NULL;
}

/* Host staging kept across readbacks and uploads. One buffer allocated,
 * mapped and freed per call is three driver round trips, and on Windows
 * those took from tens of milliseconds to seconds each under load. Each
 * grows to the largest request and is reused after its submission
 * completes; every user waits for that before returning. */
static vk_buffer s_rb_stage, s_up_stage;
static vk_buffer* vk_stage_get(vk_buffer* b, VkDeviceSize size, VkBufferUsageFlags usage)
{
    if (b->buf && b->size >= size) return b;
    if (b->buf) vk_destroy_buffer(b);
    VkDeviceSize cap = (VkDeviceSize)1 << 20;
    while (cap < size) cap *= 2u;
    if (vk_create_host_buffer(b, cap, usage)) { vk_destroy_buffer(b); return NULL; }
    return b;
}

/* Copy `rows` rows of `w` texels from host memory into a w x h rectangle at
 * (x, y) of one level / layer of an image that is in GENERAL. */
static int vk_eng_upload_region(VkImage img, u32 layer, u32 mip, u32 x, u32 y,
                                u32 w, u32 h, size_t tight, u32 rows,
                                const void* src, u32 row_bytes)
{
    vk_rp_close();   /* mnc: end a merged render pass first (vk_eng_draw) */
    if (tight > row_bytes) tight = row_bytes;
    {   /* VK_DRAW_BATCH: staged in a ring and recorded into the open batch. */
        VkBufferImageCopy region = {
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, mip, layer, 1 },
            .imageOffset = { (int32_t)x, (int32_t)y, 0 },
            .imageExtent = { w, h, 1 },
        };
        const int b = vk_eb_upload(img, &region, src, tight, rows, row_bytes);
        if (b != -2) return b;
    }
    /* Unbatched: #552's reused upload staging rather than a buffer created and
     * destroyed per region. */
    vk_buffer* const st = vk_stage_get(&s_up_stage, (VkDeviceSize)tight * rows, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    if (!st || !st->coherent) return -1;
    for (u32 y = 0; y < rows; y++)
        memcpy((u8*)st->ptr + (size_t)y * tight, (const u8*)src + (size_t)y * row_bytes, tight);
    int rc = vk_begin();
    if (!rc) {
        vk_barrier_image(img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        VkBufferImageCopy region = {
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, mip, layer, 1 },
            .imageOffset = { (int32_t)x, (int32_t)y, 0 },
            .imageExtent = { w, h, 1 },
        };
        pvkCmdCopyBufferToImage(s_vk.cmd, st->buf, img, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
        rc = vk_submit_and_wait();
    }
    return rc;
}

static u32 vk_scale_of(const vk_eng_obj* o) { return o->scale ? o->scale : VK_SCALE_ONE; }

/* mnc: a target can have a factor of its own from left to right (vk_pack_for): narrower when a title fills it
 * with several samples a pixel, side by side, and one of them is drawn; wider or narrower with the picture's
 * shape. So widths and places from left to right go through vk_px_w, from guest samples to pixels of the image.
 * Heights and places from top to bottom: vk_px_h. */
static u32 vk_pack_of(const vk_eng_obj* o) { return o->pack ? o->pack : VK_PACK_ONE; }
static u32 vk_px_w(const vk_eng_obj* o, u32 w) { return vk_px_across(w, vk_scale_of(o), vk_pack_of(o)); }
static u32 vk_px_h(const vk_eng_obj* o, u32 h) { return vk_px(h, vk_scale_of(o)); }

/* Whether the image has just the guest's pixels. */
static int vk_unscaled(const vk_eng_obj* o) { return vk_scale_of(o) == VK_SCALE_ONE && vk_pack_of(o) == VK_PACK_ONE; }

/* The guest pixel, counted from `from`, that pixel `at` of an image belongs to, and the pixel in the middle of
 * a guest pixel. Neither goes past the last one. */
static u32 vk_guest_of_pixel(u32 at, u32 from, u32 count, u32 scale, u32 pack)
{
    const u32 guest = (u32)(((u64)at * 2u + 1u) * VK_SCALE_ONE * pack / ((u64)2u * scale * VK_PACK_ONE));
    return guest <= from ? 0u : guest - from < count ? guest - from : count - 1u;
}
static u32 vk_pixel_of_guest(u32 guest, u32 first, u32 count, u32 scale, u32 pack)
{
    const u32 pixel = (u32)(((u64)guest * 2u + 1u) * scale * VK_PACK_ONE / ((u64)2u * VK_SCALE_ONE * pack));
    return pixel <= first ? 0u : pixel - first < count ? pixel - first : count - 1u;
}

/* mnc: w x h guest pixels of host memory into a colour target at (x, y), each repeated for all pixels
 * that stand for it. */
static void vk_eng_upload_scaled(const vk_eng_obj* o, u32 x, u32 y, u32 w, u32 h, const void* src, u32 row_bytes)
{
    const u32 s = vk_scale_of(o), bpp = o->bpp, pack = vk_pack_of(o);
    const u32 left = vk_px_w(o, x), top = vk_px_h(o, y), big_w = vk_px_w(o, x + w) - left, big_h = vk_px_h(o, y + h) - top;
    const size_t tight = (size_t)w * bpp;
    if (vk_unscaled(o)) { vk_eng_upload_region(o->im.img, 0, 0, x, y, w, h, tight, h, src, row_bytes); return; }
    if (tight > row_bytes || !big_w || !big_h) return;
    const size_t big_row = (size_t)big_w * bpp;
    u8* const big = (u8*)malloc(big_row * big_h);
    if (!big) return;
    u32 row_before = 0;
    for (u32 line = 0; line < big_h; line++) {
        const u32 row = vk_guest_of_pixel(top + line, y, h, s, VK_PACK_ONE);
        const u8* const from = (const u8*)src + (size_t)row * row_bytes;
        u8* const to = big + line * big_row;
        if (line && row == row_before) { memcpy(to, to - big_row, big_row); continue; }
        row_before = row;
        for (u32 column = 0; column < big_w; column++)
            memcpy(to + (size_t)column * bpp, from + (size_t)vk_guest_of_pixel(left + column, x, w, s, pack) * bpp, bpp);
    }
    vk_eng_upload_region(o->im.img, 0, 0, left, top, big_w, big_h, big_row, big_h, big, (u32)big_row);
    free(big);
}

/* The pixels of an image that stand for w x h guest pixels at (x, y), at least one: an image that is drawn smaller
 * than the title's has none of its own for some guest pixels. */
typedef struct vk_area { u32 x, y, width, height; } vk_area;
static vk_area vk_area_of(const vk_eng_obj* o, u32 x, u32 y, u32 w, u32 h)
{
    const u32 right = vk_px_w(o, x + w), bottom = vk_px_h(o, y + h);
    u32 left = vk_px_w(o, x), top = vk_px_h(o, y);
    if (left >= right && left) left = right - 1u;
    if (top >= bottom && top) top = bottom - 1u;
    return (vk_area){ left, top, right > left ? right - left : 1u, bottom > top ? bottom - top : 1u };
}

/* mnc: one of the pixels that stand for each guest pixel, out of a read-back of w x h guest pixels at (x, y):
 * `area` of the image. */
static void vk_eng_take_guest_pixels(const u8* pixels, const vk_eng_obj* o, const vk_area* area, u32 x, u32 y, u32 w, u32 h,
                                     u32 bpp, void* out, u32 out_pitch)
{
    const u32 s = vk_scale_of(o), pack = vk_pack_of(o), big_w = area->width, big_h = area->height;
    const size_t row_bytes = (size_t)big_w * bpp;
    for (u32 row = 0; row < h; row++) {
        const u8* const from = pixels + vk_pixel_of_guest(y + row, area->y, big_h, s, VK_PACK_ONE) * row_bytes;
        u8* const to = (u8*)out + (size_t)row * out_pitch;
        if (vk_unscaled(o)) { memcpy(to, from, row_bytes); continue; }
        for (u32 column = 0; column < w; column++)
            memcpy(to + (size_t)column * bpp, from + (size_t)vk_pixel_of_guest(x + column, area->x, big_w, s, pack) * bpp, bpp);
    }
}

/* The same into the whole of a level, from its origin. */
static int vk_eng_upload_rows(VkImage img, u32 layer, u32 mip, u32 w, u32 h,
                              size_t tight, u32 rows, const void* src, u32 row_bytes)
{
    return vk_eng_upload_region(img, layer, mip, 0, 0, w, h, tight, rows, src, row_bytes);
}

/* NV4097 TEXTURE_CONTROL1 crossbar as a Vulkan component mapping: the shared
 * rsx_texture_component_remap() gives, in A,R,G,B order, which uploaded
 * channel (0..3 = R,G,B,A) or constant each output takes -- the table the
 * Metal backend's swizzle_sel reads. */
static VkComponentSwizzle vk_remap_sel(u8 sel)
{
    switch (sel) {
    case 0: return VK_COMPONENT_SWIZZLE_R;
    case 1: return VK_COMPONENT_SWIZZLE_G;
    case 2: return VK_COMPONENT_SWIZZLE_B;
    case 3: return VK_COMPONENT_SWIZZLE_A;
    case RSX_REMAP_ONE: return VK_COMPONENT_SWIZZLE_ONE;
    default: return VK_COMPONENT_SWIZZLE_ZERO;
    }
}
static VkComponentMapping vk_remap(u32 remap, u32 rsx_fmt)
{
    u8 sel[4];
    rsx_texture_component_remap(remap, rsx_fmt & 0x9Fu, sel);
    VkComponentMapping m = { vk_remap_sel(sel[1]), vk_remap_sel(sel[2]),
                             vk_remap_sel(sel[3]), vk_remap_sel(sel[0]) };
    return m;
}
/* mnc: into `out`'s view and serial; `img` may be another object's image */
static int vk_eng_make_view(VkImage img, VkFormat fmt, u32 levels, VkComponentMapping map,
                            int cube, vk_image* out)
{
    VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img,
        .viewType = cube ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D,
        .format = fmt, .components = map,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, levels ? levels : 1, 0, cube ? 6u : 1u },
    };
    out->serial = vk_next_view();
    return pvkCreateImageView(s_vk.device, &vci, NULL, &out->view) == VK_SUCCESS ? 0 : -1;
}

static void vk_pt_start(void);
static void vk_pt_stop(void);
static int vk_eng_init(void* user, u32 width, u32 height)
{
    (void)user; (void)width; (void)height;
    memset(s_eobj, 0, sizeof s_eobj);
    memset(&s_eng_bound, 0, sizeof s_eng_bound);
    if (!s_vk.device) return -1;
    if (rsx_present_thread_requested()) vk_pt_start();
    return 0;
}

static void vk_eng_snapshot_recycle(vk_eng_obj* o);

static void vk_eng_release(void* user, u32 handle)
{
    (void)user;
    if (!handle || handle >= VK_ENG_MAX_OBJ || s_eobj[handle].kind == VK_ENG_FREE) return;
    /* mnc: a depth conversion made from or held in this object goes first */
    if (s_eobj[handle].kind == VK_ENG_COLOR || s_eobj[handle].kind == VK_ENG_DEPTH) {
        vk_dac_forget(handle);
        vk_up_forget(handle);
    }
    if (s_eobj[handle].kind == VK_ENG_COLOR)
        for (u32 i = 1; i < VK_ENG_MAX_OBJ; i++)
            if (s_eobj[i].kind == VK_ENG_VIEW && s_eobj[i].surface == handle) {
                vk_destroy_image(&s_eobj[i].im);
                memset(&s_eobj[i], 0, sizeof s_eobj[i]);
            }
    if (s_eobj[handle].kind == VK_ENG_DEPTH && s_eobj[handle].surface) {
        const u32 snap = s_eobj[handle].surface;
        s_eobj[handle].surface = 0;
        if (vk_eng_get(snap, VK_ENG_TEXTURE) || vk_eng_get(snap, VK_ENG_VIEW)) vk_eng_release(user, snap);   /* mnc: or vk_eng_depth_view's */
    }
    if (s_eobj[handle].kind == VK_ENG_TEXTURE) {
        /* mnc: never an attachment and never presented, so only recorded draws can still name
         * it. A full texture cache releases one for every texture that streams in, and waiting
         * for the GPU each time was a visible hitch. */
        vk_retire_image(&s_eobj[handle].im);
        memset(&s_eobj[handle], 0, sizeof s_eobj[handle]);
        return;
    }
    if (s_eobj[handle].kind == VK_ENG_COLOR && s_eobj[handle].snapshot == VK_ENG_SNAPSHOT_COPY) {
        /* Never an attachment, so no framebuffer names it; the image goes
         * back to the pool for the next feedback draw. */
        vk_eng_snapshot_recycle(&s_eobj[handle]);
        memset(&s_eobj[handle], 0, sizeof s_eobj[handle]);
        return;
    }
    if (s_eobj[handle].kind == VK_ENG_COLOR || s_eobj[handle].kind == VK_ENG_DEPTH)
        vk_eng_drop_framebuffers();
    if (s_eobj[handle].shown) vk_aa_drop_shown();   /* mnc: after the flush in there */
    vk_destroy_image(&s_eobj[handle].im);      /* idle: submissions are waited on */
    memset(&s_eobj[handle], 0, sizeof s_eobj[handle]);
}

/* The engine releases each object through the call for its kind: colour
 * targets through color_target_release, depth targets through
 * depth_target_release, and textures, views and colour feedback copies
 * through texture_release. Handles are slots that get reused, so a release
 * naming an object of another kind can only be a stale handle, and freeing
 * it would destroy the live object that now owns the slot. It is refused and
 * reported instead. Free slots pass through: vk_eng_release ignores them. */
static int vk_eng_release_kind_ok(u32 handle, int want_color, int want_depth)
{
    if (!handle || handle >= VK_ENG_MAX_OBJ) return 1;
    const vk_eng_obj* o = &s_eobj[handle];
    if (o->kind == VK_ENG_FREE) return 1;
    const int color = o->kind == VK_ENG_COLOR && !o->snapshot, depth = o->kind == VK_ENG_DEPTH;
    const int ok = want_color ? color : want_depth ? depth : (!color && !depth);
    if (!ok) {
        static u32 logs;
        if (logs++ < 16)
            VK_LOG("engine: stale %s release of object %u (kind %d%s, %ux%u) refused\n",
                   want_color ? "colour target" : want_depth ? "depth target" : "texture", handle,
                   (int)o->kind, o->snapshot ? " snapshot" : "", o->w, o->h);
    }
    return ok;
}
static void vk_eng_texture_release(void* user, u32 handle)
{
    if (vk_eng_release_kind_ok(handle, 0, 0)) vk_eng_release(user, handle);
}
static void vk_eng_color_target_release(void* user, u32 handle)
{
    if (vk_eng_release_kind_ok(handle, 1, 0)) vk_eng_release(user, handle);
}
static void vk_eng_depth_target_release(void* user, u32 handle)
{
    if (vk_eng_release_kind_ok(handle, 0, 1)) vk_eng_release(user, handle);
}

static void vk_eng_snapshot_pool_drain(void);

static void vk_eng_shutdown(void* user)
{
    vk_pt_stop();   /* joins the show thread before anything it uses goes */
    vk_up_shutdown();    /* mnc: its picture is an engine object */
    vk_gt_shutdown();    /* mnc */
    vk_eng2_shutdown(user);
    for (u32 i = 1; i < VK_ENG_MAX_OBJ; i++) vk_eng_release(user, i);
    vk_dac_shutdown();   /* mnc: the depth conversion pass */
    vk_aa_shutdown();    /* mnc */
    vk_notice_shutdown();   /* mnc */
    vk_eng_snapshot_pool_drain();
    vk_eb_release();
    vk_destroy_buffer(&s_rb_stage);
    vk_destroy_buffer(&s_up_stage);
}

static void vk_eng_submit_and_wait(void* user, u32 reason)
{
    (void)user; (void)reason;      /* every other submission has already completed */
    vk_eng_flush();
}

static u32 vk_eng_color_target_create(void* user, rsx_be_format fmt, u32 w, u32 h,
                                      const void* seed, u32 seed_row_bytes)
{
    vk_rp_close();   /* mnc: end a merged render pass first (vk_eng_draw) */
    (void)user;
    u32 bpp;
    const VkFormat vf = vk_eng_format(fmt, &bpp);
    /* Only formats the E2 passes are built for (vk_eng_rt_index). */
    if (vk_eng_rt_index(vf) < 0 || !w || !h || w > vk_max_dim() || h > vk_max_dim()) {
        VK_LOG("engine: colour target format %d %ux%u not supported yet\n", (int)fmt, w, h);
        return 0;
    }
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    o->scale = vk_res_scale_for(w, h);
    o->pack = vk_pack_for(w, h);
    if (vk_create_image(&o->im, vf, vk_px_w(o, w), vk_px_h(o, h),
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                        VK_IMAGE_ASPECT_COLOR_BIT)) {
        vk_destroy_image(&o->im); return 0;
    }
    o->kind = VK_ENG_COLOR; o->fmt = vf; o->bpp = bpp; o->w = w; o->h = h;
    /* UNDEFINED -> GENERAL, then the guest's own bytes when the engine could
     * resolve them, else transparent black so the contents are defined. */
    if (vk_begin()) { vk_eng_release(user, hd); return 0; }
    vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    VkClearColorValue zero = { .float32 = { 0.0f, 0.0f, 0.0f, 0.0f } };
    VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    pvkCmdClearColorImage(s_vk.cmd, o->im.img, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &r);
    if (vk_submit_and_wait()) { vk_eng_release(user, hd); return 0; }
    if (seed && seed_row_bytes)
        vk_eng_upload_scaled(o, 0, 0, w, h, seed, seed_row_bytes);
    return hd;
}

/* mnc: rsx_draw_backend.target_samples */
static u32 vk_eng_target_samples(void* user, u32 w, u32 h, u32 samples_x)
{
    (void)user;
    return vk_up_samples_for(w, h) == samples_x ? 1u : samples_x;
}

/* mnc: rsx_draw_backend.target_scale */
static void vk_eng_target_scale(void* user, u32 surface, float pixels[2])
{
    (void)user;
    const vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    const float scale = o ? (float)vk_scale_of(o) / (float)VK_SCALE_ONE : 1.0f;
    /* samples that are drawn as one are the engine's to count (vk_eng_target_samples) */
    const float stretch = o ? (float)(vk_up_samples_for(o->w, o->h) * VK_PACK_ONE) / (float)vk_pack_of(o) : 1.0f;
    pixels[0] = scale * stretch;
    pixels[1] = scale;
}

static u32 vk_eng_depth_target_create(void* user, u32 w, u32 h)
{
    vk_rp_close();   /* mnc: end a merged render pass first (vk_eng_draw) */
    (void)user;
    if (!w || !h || w > vk_max_dim() || h > vk_max_dim()) return 0;
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    o->scale = o->image_scale = vk_res_scale_for(w, h);
    o->pack = o->image_pack = vk_pack_for(w, h);
    /* mnc: sampled too where the format allows, for vk_eng_depth_as_color */
    if (vk_create_image(&o->im, s_vk.depth_format, vk_px_w(o, w), vk_px_h(o, h),
                        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                        (vk_depth_sampled_ok() ? VK_IMAGE_USAGE_SAMPLED_BIT : 0),
                        s_vk.depth_aspect)) {
        vk_destroy_image(&o->im); return 0;
    }
    o->kind = VK_ENG_DEPTH; o->fmt = s_vk.depth_format; o->w = w; o->h = h;
    /* Far plane, for the reason the display depth starts there. */
    if (vk_begin()) { vk_eng_release(user, hd); return 0; }
    vk_barrier_image(o->im.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_UNDEFINED);
    VkClearDepthStencilValue far_plane = { 1.0f, 0 };
    VkImageSubresourceRange r = { s_vk.depth_aspect, 0, 1, 0, 1 };
    pvkCmdClearDepthStencilImage(s_vk.cmd, o->im.img, VK_IMAGE_LAYOUT_GENERAL, &far_plane, 1, &r);
    if (vk_submit_and_wait()) { vk_eng_release(user, hd); return 0; }
    return hd;
}

static void vk_eng_bind_targets(void* user, const u32* surfaces, u32 count, u32 depth)
{
    (void)user;
    if (count > RSX_BE_MAX_COLOR_TARGETS) count = RSX_BE_MAX_COLOR_TARGETS;
    for (u32 i = 0; i < RSX_BE_MAX_COLOR_TARGETS; i++)
        s_eng_bound.rt[i] = (i < count && surfaces) ? surfaces[i] : 0;
    s_eng_bound.nrt = count;
    s_eng_bound.depth = depth;
}

static void vk_eng_clear_color(void* user, u32 surface, const float rgba[4])
{
    vk_rp_close();   /* mnc: end a merged render pass first (vk_eng_draw) */
    (void)user;
    /* The debug hook reports the last colour asked for, as Metal's does. */
    s_vk.clear_argb = ((u32)(rgba[3] * 255.0f + 0.5f) << 24) |
                      ((u32)(rgba[0] * 255.0f + 0.5f) << 16) |
                      ((u32)(rgba[1] * 255.0f + 0.5f) <<  8) |
                       (u32)(rgba[2] * 255.0f + 0.5f);
    vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    if (!o) return;
    const int batched = vk_eb_active();
    if (batched ? (!s_eb_pending && vk_begin()) : vk_begin()) return;
    VkClearColorValue v;
    memcpy(v.float32, rgba, sizeof v.float32);
    VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vk_gt_target(surface);
    vk_gt_mark("clear colour", vk_px_w(o, o->w), vk_px_h(o, o->h));   /* mnc */
    vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    pvkCmdClearColorImage(s_vk.cmd, o->im.img, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &r);
    if (batched) vk_eb_recorded();
    else vk_submit_and_wait();
}

static void vk_eng_clear_depth_stencil(void* user, u32 depth, u32 flags,
                                       float depth_value, u8 stencil)
{
    vk_rp_close();   /* mnc: end a merged render pass first (vk_eng_draw) */
    (void)user;
    vk_eng_obj* o = vk_eng_get(depth, VK_ENG_DEPTH);
    VkImageAspectFlags aspect = 0;
    if (flags & RSX_BE_CLEAR_DEPTH) aspect |= VK_IMAGE_ASPECT_DEPTH_BIT;
    if (flags & RSX_BE_CLEAR_STENCIL) aspect |= s_vk.depth_aspect & VK_IMAGE_ASPECT_STENCIL_BIT;
    if (!o || !aspect) return;
    const int batched = vk_eb_active();
    if (batched ? (!s_eb_pending && vk_begin()) : vk_begin()) return;
    VkClearDepthStencilValue d = { depth_value, stencil };
    VkImageSubresourceRange r = { aspect, 0, 1, 0, 1 };
    vk_gt_target(depth);
    vk_gt_mark(aspect == s_vk.depth_aspect ? "clear depth" : aspect & VK_IMAGE_ASPECT_STENCIL_BIT ? "clear stencil only" : "clear depth only",
               vk_px_w(o, o->w), vk_px(o->h, o->image_scale));   /* mnc */
    vk_barrier_image(o->im.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
    pvkCmdClearDepthStencilImage(s_vk.cmd, o->im.img, VK_IMAGE_LAYOUT_GENERAL, &d, 1, &r);
    if (batched) vk_eb_recorded();
    else vk_submit_and_wait();
}

/* ---------------------------------------------------------------------------
 * Opt-in present thread (PS3RECOMP_RSX_PRESENT_THREAD=1)
 *
 * rsx_present_thread.h owns the ring, the show thread and the counters; these
 * are the Vulkan halves, on the register-file engine path. The vtable path
 * keeps the ordinary present, with a one-time message. A periodic frame dump
 * (PS3RECOMP_VK_DUMP, every PS3RECOMP_VK_DUMP_EVERY-th frame) is copied from
 * the staging image of each dumped frame and written by the presenting
 * thread; the show thread and the window are untouched.
 *
 * Stage (the presenting thread, under present_mu like vk_eng_present): after
 * a full dependency on everything submitted before, blit the flipped surface
 * into this slot's staging image on a command buffer of the stage's own pool,
 * and submit. present_order then makes the walker's next command buffer wait
 * for that copy, so no later write reaches the surface before it is read.
 * Nothing waits for a swapchain image.
 *
 * Show (the present thread): acquire a swapchain image with a finite timeout,
 * so a shutdown is never stuck behind it; on the show's own pool blit the
 * staging image into the offscreen target and that into the image (the same
 * letterboxed window blit as every present); submit, waiting for the image on
 * the GPU, and present. The stage it shows was submitted before the slot was
 * handed over, so queue order puts the show after it, and a later stage into
 * the same slot after the show. In this mode only the show thread uses the
 * offscreen target and the swapchain.
 *
 * Off (the default) none of this is created and vk_eng_present is unchanged.
 * -------------------------------------------------------------------------*/
#define VK_PT_STAGE_CMDS 6
#define VK_PT_SHOW_SLOTS 3
static struct {
    rsx_present_thread* pt;
    int stopping;                                   /* atomic */
    VkCommandPool stage_pool;                       /* presenting thread */
    VkCommandBuffer stage_cmds[VK_PT_STAGE_CMDS];
    VkFence stage_fences[VK_PT_STAGE_CMDS];
    int stage_busy[VK_PT_STAGE_CMDS];               /* atomic: submitted, not yet waited */
    u32 stage_next;
    unsigned long long staged;                      /* presenting thread: frames staged */
    vk_image img[RSX_PRESENT_THREAD_MAX_DEPTH];     /* the staging images */
    u32 img_w[RSX_PRESENT_THREAD_MAX_DEPTH], img_h[RSX_PRESENT_THREAD_MAX_DEPTH];
    int img_fresh[RSX_PRESENT_THREAD_MAX_DEPTH];    /* still UNDEFINED */
    VkCommandPool show_pool;                        /* present thread */
    VkCommandBuffer show_cmds[VK_PT_SHOW_SLOTS];
    VkFence show_fences[VK_PT_SHOW_SLOTS];
    VkSemaphore show_acquire[VK_PT_SHOW_SLOTS];
    int show_busy[VK_PT_SHOW_SLOTS];
    u32 show_next;
} s_vpt;

/* Any thread: every stage copy submitted so far has finished (a surface is
 * about to be destroyed). */
static void vk_pt_wait_stages(void)
{
    for (u32 i = 0; i < VK_PT_STAGE_CMDS; i++)
        if (__atomic_load_n(&s_vpt.stage_busy[i], __ATOMIC_ACQUIRE) && s_vpt.stage_fences[i])
            pvkWaitForFences(s_vk.device, 1, &s_vpt.stage_fences[i], VK_TRUE, UINT64_MAX);
}

static void vk_pt_destroy_image(u32 slot)   /* the queue is idle */
{
    vk_image* im = &s_vpt.img[slot];
    if (im->view) pvkDestroyImageView(s_vk.device, im->view, NULL);
    if (im->img)  pvkDestroyImage(s_vk.device, im->img, NULL);
    if (im->mem)  pvkFreeMemory(s_vk.device, im->mem, NULL);
    memset(im, 0, sizeof *im);
    s_vpt.img_w[slot] = s_vpt.img_h[slot] = 0;
}

static int vk_pt_stage(void* user, uint32_t slot, uint32_t surface)
{
    vk_rp_close();   /* mnc: end a merged render pass first (vk_eng_draw) */
    (void)user;
    vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    if (!o || slot >= RSX_PRESENT_THREAD_MAX_DEPTH) return 0;
    /* The staging image has the offscreen target's size, which the window
     * blit reads. vk_create_image makes a view, so it needs a viewable usage
     * besides the transfers. */
    if (!s_vpt.img[slot].img) {
        if (vk_create_image(&s_vpt.img[slot], VK_FORMAT_R8G8B8A8_UNORM, vk_out_w(), vk_out_h(),
                            VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                            VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) {
            VK_LOG("present thread: staging image could not be created\n");
            return 0;
        }
        s_vpt.img_w[slot] = vk_out_w(); s_vpt.img_h[slot] = vk_out_h();
        s_vpt.img_fresh[slot] = 1;
    }
    const u32 c = s_vpt.stage_next;
    s_vpt.stage_next = (c + 1u) % VK_PT_STAGE_CMDS;
    if (__atomic_load_n(&s_vpt.stage_busy[c], __ATOMIC_ACQUIRE)) {   /* six stages back: GPU lag only */
        pvkWaitForFences(s_vk.device, 1, &s_vpt.stage_fences[c], VK_TRUE, UINT64_MAX);
        __atomic_store_n(&s_vpt.stage_busy[c], 0, __ATOMIC_RELEASE);
    }
    pthread_mutex_lock(&s_vk.present_mu);
    VkCommandBuffer cb = s_vpt.stage_cmds[c];
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    if (pvkResetCommandBuffer(cb, 0) != VK_SUCCESS || pvkBeginCommandBuffer(cb, &bi) != VK_SUCCESS) {
        pthread_mutex_unlock(&s_vk.present_mu);
        VK_LOG("present thread: stage recording failed\n");
        return 0;
    }
    vk_cmd_after_everything(cb);
    vk_barrier_image_on(cb, o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    vk_barrier_image_on(cb, s_vpt.img[slot].img, VK_IMAGE_ASPECT_COLOR_BIT,
                        s_vpt.img_fresh[slot] ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL);
    VkImageBlit blit = {
        .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .srcOffsets = { { 0, 0, 0 }, { (int32_t)vk_px_w(o, o->w), (int32_t)vk_px_h(o, o->h), 1 } },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .dstOffsets = { { 0, 0, 0 }, { (int32_t)vk_out_w(), (int32_t)vk_out_h(), 1 } },
    };
    pvkCmdBlitImage(cb, o->im.img, VK_IMAGE_LAYOUT_GENERAL,
                    s_vpt.img[slot].img, VK_IMAGE_LAYOUT_GENERAL, 1, &blit,
                    (vk_px_w(o, o->w) == vk_out_w() && vk_px_h(o, o->h) == vk_out_h()) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
    /* PS3RECOMP_VK_DUMP: every dump_every-th staged frame is also copied from
     * its staging image into `readback` (which only a read-back present uses,
     * and there is none in this mode) and written out once the stage has run,
     * on this thread, as the read-back present does. */
    const int dump = s_vk.dump_path && s_vk.readback.buf && (++s_vpt.staged % s_vk.dump_every) == 0;
    if (dump) {
        vk_barrier_image_on(cb, s_vpt.img[slot].img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        VkBufferImageCopy region = {
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .imageExtent = { vk_out_w(), vk_out_h(), 1 },
        };
        pvkCmdCopyImageToBuffer(cb, s_vpt.img[slot].img, VK_IMAGE_LAYOUT_GENERAL,
                                s_vk.readback.buf, 1, &region);
        VkBufferMemoryBarrier host = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = s_vk.readback.buf, .offset = 0, .size = VK_WHOLE_SIZE,
        };
        pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                              0, 0, NULL, 1, &host, 0, NULL);
    }
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                        .commandBufferCount = 1, .pCommandBuffers = &cb };
    pvkResetFences(s_vk.device, 1, &s_vpt.stage_fences[c]);
    if (pvkEndCommandBuffer(cb) != VK_SUCCESS || vk_queue_submit(&si, s_vpt.stage_fences[c]) != VK_SUCCESS) {
        pthread_mutex_unlock(&s_vk.present_mu);
        VK_LOG("present thread: stage submission failed\n");
        return 0;
    }
    __atomic_store_n(&s_vpt.stage_busy[c], 1, __ATOMIC_RELEASE);
    s_vpt.img_fresh[slot] = 0;
    s_vk.present_order = 1;                 /* later writes wait for this copy */
    pthread_mutex_unlock(&s_vk.present_mu);
    if (dump) {
        /* Outside present_mu, so a held stage can leave its hold. Only this
         * thread stages, so `readback` is not reused meanwhile. A dumped
         * frame waits for its copy, as a read-back present does. */
        pvkWaitForFences(s_vk.device, 1, &s_vpt.stage_fences[c], VK_TRUE, UINT64_MAX);
        vk_invalidate(&s_vk.readback);
        const unsigned char* px = (const unsigned char*)s_vk.readback.ptr;
        const size_t centre = ((size_t)(vk_out_h() / 2) * vk_out_w() + vk_out_w() / 2) * 4;
        s_vk.last_center = ((u32)px[centre] << 16) | ((u32)px[centre + 1] << 8) | (u32)px[centre + 2];
        s_vk.present_readback_count++;
        vk_dump_ppm(px);
    }
    return 1;
}

static int vk_pt_show(void* user, uint32_t slot, rsx_present_show_timing* timing)
{
    vk_rp_close();   /* mnc: end a merged render pass first (vk_eng_draw) */
    (void)user;
    if (slot >= RSX_PRESENT_THREAD_MAX_DEPTH || !s_vpt.img[slot].img) return 0;
    const uint64_t t0 = rsx_present_thread_now();
    const u32 k = s_vpt.show_next;
    s_vpt.show_next = (k + 1u) % VK_PT_SHOW_SLOTS;
    if (s_vpt.show_busy[k]) {
        pvkWaitForFences(s_vk.device, 1, &s_vpt.show_fences[k], VK_TRUE, UINT64_MAX);
        s_vpt.show_busy[k] = 0;
    }
    u32 idx = 0;
    int window = s_vk.windowed && s_vk.swapchain && !vk_window_hidden();
    if (window && s_vk_resized) {
        vk_swapchain_lost();
        window = s_vk.windowed && s_vk.swapchain && !s_vk_resized;
    }
    if (window) {
        VkResult r;
        for (;;) {
            r = pvkAcquireNextImageKHR(s_vk.device, s_vk.swapchain, 100000000ull /* 100 ms */,
                                       s_vpt.show_acquire[k], VK_NULL_HANDLE, &idx);
            if ((r == VK_TIMEOUT || r == VK_NOT_READY) && !__atomic_load_n(&s_vpt.stopping, __ATOMIC_ACQUIRE))
                continue;
            break;
        }
        if (r == VK_ERROR_OUT_OF_DATE_KHR) { vk_swapchain_lost(); window = 0; }
        else if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
            if (r != VK_TIMEOUT && r != VK_NOT_READY)
                VK_LOG("present thread: vkAcquireNextImageKHR failed (VkResult %d)\n", (int)r);
            window = 0;
        }
        if (!window) { timing->acquire_ns = rsx_present_thread_now() - t0; return 0; }
    }
    const uint64_t t1 = rsx_present_thread_now();
    timing->acquire_ns = t1 - t0;
    VkCommandBuffer cb = s_vpt.show_cmds[k];
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    if (pvkResetCommandBuffer(cb, 0) != VK_SUCCESS || pvkBeginCommandBuffer(cb, &bi) != VK_SUCCESS) {
        VK_LOG("present thread: show recording failed\n");
        return 0;   /* an acquired image stays unpresented; a later acquire recycles it */
    }
    vk_barrier_image_on(cb, s_vpt.img[slot].img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    vk_barrier_image_on(cb, s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    VkImageBlit blit = {
        .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .srcOffsets = { { 0, 0, 0 }, { (int32_t)s_vpt.img_w[slot], (int32_t)s_vpt.img_h[slot], 1 } },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .dstOffsets = { { 0, 0, 0 }, { (int32_t)vk_out_w(), (int32_t)vk_out_h(), 1 } },
    };
    pvkCmdBlitImage(cb, s_vpt.img[slot].img, VK_IMAGE_LAYOUT_GENERAL,
                    s_vk.color.img, VK_IMAGE_LAYOUT_GENERAL, 1, &blit,
                    (s_vpt.img_w[slot] == vk_out_w() && s_vpt.img_h[slot] == vk_out_h())
                        ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
    vk_notice_draw(cb);   /* mnc */
    if (window) vk_record_window_blit(cb, idx);
    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                        .waitSemaphoreCount = window ? 1u : 0u, .pWaitSemaphores = &s_vpt.show_acquire[k],
                        .pWaitDstStageMask = &wait_stage,
                        .commandBufferCount = 1, .pCommandBuffers = &cb,
                        .signalSemaphoreCount = window ? 1u : 0u,
                        .pSignalSemaphores = window ? &s_vk.sc_done[idx] : NULL };
    pvkResetFences(s_vk.device, 1, &s_vpt.show_fences[k]);
    if (pvkEndCommandBuffer(cb) != VK_SUCCESS || vk_queue_submit(&si, s_vpt.show_fences[k]) != VK_SUCCESS) {
        VK_LOG("present thread: show submission failed\n");
        return 0;
    }
    s_vpt.show_busy[k] = 1;
    __atomic_add_fetch(&s_vk.presented, 1, __ATOMIC_RELAXED);
    if (window) {
        VkPresentInfoKHR pi = {
            .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
            .waitSemaphoreCount = 1, .pWaitSemaphores = &s_vk.sc_done[idx],
            .swapchainCount = 1, .pSwapchains = &s_vk.swapchain, .pImageIndices = &idx,
        };
        const VkResult r = vk_queue_present(&pi);
        if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) vk_swapchain_lost();
        else if (r != VK_SUCCESS) VK_LOG("present thread: vkQueuePresentKHR failed (VkResult %d)\n", (int)r);
    }
    timing->blit_ns = rsx_present_thread_now() - t1;
    return 1;
}

static void vk_pt_discard(void* user, uint32_t slot)
{
    (void)user; (void)slot;   /* the staging image stays for the slot's next frame */
}

static void vk_pt_stop(void)
{
    __atomic_store_n(&s_vpt.stopping, 1, __ATOMIC_RELEASE);
    rsx_present_thread_destroy(s_vpt.pt);   /* joins; discards what is still staged */
    s_vpt.pt = NULL;
    if (!s_vk.device || (!s_vpt.stage_pool && !s_vpt.show_pool)) { memset(&s_vpt, 0, sizeof s_vpt); return; }
    vk_device_idle();
    for (u32 i = 0; i < RSX_PRESENT_THREAD_MAX_DEPTH; i++) vk_pt_destroy_image(i);
    for (u32 i = 0; i < VK_PT_STAGE_CMDS; i++)
        if (s_vpt.stage_fences[i]) pvkDestroyFence(s_vk.device, s_vpt.stage_fences[i], NULL);
    for (u32 i = 0; i < VK_PT_SHOW_SLOTS; i++) {
        if (s_vpt.show_fences[i]) pvkDestroyFence(s_vk.device, s_vpt.show_fences[i], NULL);
        if (s_vpt.show_acquire[i]) pvkDestroySemaphore(s_vk.device, s_vpt.show_acquire[i], NULL);
    }
    if (s_vpt.stage_pool) pvkDestroyCommandPool(s_vk.device, s_vpt.stage_pool, NULL);
    if (s_vpt.show_pool) pvkDestroyCommandPool(s_vk.device, s_vpt.show_pool, NULL);
    memset(&s_vpt, 0, sizeof s_vpt);
}

static void vk_pt_start(void)
{
    if (s_vpt.pt || !s_vk.device) return;
    memset(&s_vpt, 0, sizeof s_vpt);
    VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                    .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                    .queueFamilyIndex = s_vk.queue_family };
    VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY };
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkSemaphoreCreateInfo semi = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    int ok = pvkCreateCommandPool(s_vk.device, &pci, NULL, &s_vpt.stage_pool) == VK_SUCCESS &&
             pvkCreateCommandPool(s_vk.device, &pci, NULL, &s_vpt.show_pool) == VK_SUCCESS;
    if (ok) {
        cai.commandPool = s_vpt.stage_pool; cai.commandBufferCount = VK_PT_STAGE_CMDS;
        ok = pvkAllocateCommandBuffers(s_vk.device, &cai, s_vpt.stage_cmds) == VK_SUCCESS;
    }
    if (ok) {
        cai.commandPool = s_vpt.show_pool; cai.commandBufferCount = VK_PT_SHOW_SLOTS;
        ok = pvkAllocateCommandBuffers(s_vk.device, &cai, s_vpt.show_cmds) == VK_SUCCESS;
    }
    for (u32 i = 0; ok && i < VK_PT_STAGE_CMDS; i++)
        ok = pvkCreateFence(s_vk.device, &fci, NULL, &s_vpt.stage_fences[i]) == VK_SUCCESS;
    for (u32 i = 0; ok && i < VK_PT_SHOW_SLOTS; i++)
        ok = pvkCreateFence(s_vk.device, &fci, NULL, &s_vpt.show_fences[i]) == VK_SUCCESS &&
             pvkCreateSemaphore(s_vk.device, &semi, NULL, &s_vpt.show_acquire[i]) == VK_SUCCESS;
    if (ok) {
        const rsx_present_hooks hooks = { NULL, vk_pt_stage, vk_pt_show, vk_pt_discard };
        s_vpt.pt = rsx_present_thread_create(&hooks,
                       rsx_present_thread_depth_from(getenv("PS3RECOMP_RSX_PRESENT_THREAD_DEPTH")));
    }
    if (!s_vpt.pt) {
        VK_LOG("present thread could not start; presents stay on the presenting thread\n");
        vk_pt_stop();
    }
}

/* mnc: in-run comparison SPURS_AB=pnowait: nonzero = a present waits until the GPU has finished the
 * frame again */
volatile int g_vk_present_wait;

/* mnc: what a present needs of the frame's last batch: that it is submitted. The present's own
 * command buffer starts with a barrier on everything submitted before it, and the walker's next
 * one with a barrier on the present (present_order), so the order is the GPU's business. Waiting
 * here for the GPU to finish the frame cost the walker 1.5 ms a frame in Midnight Club LA, 9% of
 * its time, in which it could have recorded the next frame. */
static void vk_eng_flush_for_present(void)
{
    if (g_vk_present_wait) vk_eng_flush();
    else vk_eng_flush_async();
}

/* mnc: waits until the next frame is due (rsx_vulkan_backend_set_fps_limit). A frame that is late by less
 * than one moves nothing: those after it are due when they would have been. */
static void vk_fps_limit_wait(void)
{
    static double due;
    const u32 limit = rsx_vulkan_backend_fps_limit();
    if (!limit) { due = 0.0; return; }
    const double period = 1.0 / (double)limit, now = vk_now_seconds();
    if (due > now && due - now <= period) {
#ifdef _WIN32
        Sleep((DWORD)((due - now) * 1000.0));
#else
        const double left = due - now;
        const struct timespec wait = { (time_t)left, (long)((left - (double)(time_t)left) * 1e9) };
        nanosleep(&wait, NULL);
#endif
        due += period;
    } else {
        due = due > 0.0 && now - due < period && due <= now ? due + period : now + period;
    }
}

/* The named surface becomes the frame: blit it onto the display image, then
 * the existing present does the readback, the PPM dump and the window. */
static void vk_notice_prepare(void);   /* mnc: see rsx_vk_notice.h */
static void vk_eng_present(void* user, u32 surface)
{
    vk_rp_close();   /* mnc: end a merged render pass first (vk_eng_draw) */
    (void)user;
    if (!s_vk.device) return;
    vk_aa_watch(0);              /* mnc: a scene with nothing on top */
    vk_aa_presented(surface);
    vk_up_presented();           /* mnc */
    vk_notice_prepare();         /* mnc */
    if (vk_eb_active() && s_eb_pending) vk_gt_end();
    vk_gt_presented();
    vk_fps_limit_wait();         /* mnc */
    if (s_vpt.pt) {   /* present thread: stage the surface and return (above) */
        vk_eng_flush_for_present();
        (void)rsx_present_thread_submit(s_vpt.pt, surface);
        s_g.last_draws = s_g.draws;
        s_g.draws = 0;
        return;
    }
    vk_eng_flush_for_present();   /* the present records on its own buffer */
    vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    pthread_mutex_lock(&s_vk.present_mu);
    VkCommandBuffer cb = vk_present_record_begin();
    if (cb) {
        if (o) {
            vk_barrier_image_on(cb, o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
            vk_barrier_image_on(cb, s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
            VkImageBlit blit = {
                .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                .srcOffsets = { { 0, 0, 0 }, { (int32_t)vk_px_w(o, o->w), (int32_t)vk_px_h(o, o->h), 1 } },
                .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                .dstOffsets = { { 0, 0, 0 }, { (int32_t)vk_out_w(), (int32_t)vk_out_h(), 1 } },
            };
            pvkCmdBlitImage(cb, o->im.img, VK_IMAGE_LAYOUT_GENERAL,
                            s_vk.color.img, VK_IMAGE_LAYOUT_GENERAL, 1, &blit,
                            (vk_px_w(o, o->w) == vk_out_w() && vk_px_h(o, o->h) == vk_out_h()) ? VK_FILTER_NEAREST
                                                                        : VK_FILTER_LINEAR);
        }
        vk_present_record_end(cb);
    }
    pthread_mutex_unlock(&s_vk.present_mu);
    s_g.last_draws = s_g.draws;
    s_g.draws = 0;
}

/* mnc: the image that presents go through and the buffer they are read back into, in the size that the
 * render resolution asks for. */
static int vk_create_offscreen(void)
{
    return vk_create_image(&s_vk.color, VK_FORMAT_R8G8B8A8_UNORM, vk_out_w(), vk_out_h(),
                           VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                           VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT) ||
           vk_create_host_buffer(&s_vk.readback, (VkDeviceSize)vk_out_w() * vk_out_h() * 4u,
                                 VK_BUFFER_USAGE_TRANSFER_DST_BIT);
}

/* mnc: a new picture goes from UNDEFINED to GENERAL once, and is opaque black, so that a present before
 * the first draw reads defined memory. Records into the open command buffer. */
static void vk_blank_offscreen(void)
{
    vk_barrier_image(s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    const VkClearColorValue black = { .float32 = { 0.0f, 0.0f, 0.0f, 1.0f } };
    const VkImageSubresourceRange all = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    pvkCmdClearColorImage(s_vk.cmd, s_vk.color.img, VK_IMAGE_LAYOUT_GENERAL, &black, 1, &all);
}

/* mnc: hands over what is recorded and waits until the GPU has nothing left to do. On the thread that
 * draws and presents, so nothing new comes while it waits. */
static void vk_eng_wait_idle(void)
{
    vk_rp_close();
    vk_eng_flush();
    pthread_mutex_lock(&s_vk.present_mu);
    vk_present_complete_locked();
    pthread_mutex_lock(&s_vk.queue_mu);
    pvkDeviceWaitIdle(s_vk.device);
    pthread_mutex_unlock(&s_vk.queue_mu);
    pthread_mutex_unlock(&s_vk.present_mu);
}

/* mnc: the samplers are made anew, each when a draw first asks for it. */
static void vk_eng_take_anisotropy(void)
{
    const u32 wanted = rsx_vulkan_backend_anisotropy();
    if (!s_vk.can_anisotropy || wanted == s_vk.anisotropy) return;
    vk_eng_wait_idle();
    vk_sets_forget_samplers();
    vk_eng_drop_samplers();
    s_vk.anisotropy = wanted;
    VK_LOG("texture filter: %ux anisotropic\n", wanted);
}

/* mnc: the factors of shadow maps, reflections, half-size effects and an upscaled scene. Returns whether one is new. */
static int vk_eng_take_target_scales(void)
{
    const u32 shadow = rsx_vulkan_backend_shadow_scale(), reflection = rsx_vulkan_backend_reflection_scale();
    const u32 effect = rsx_vulkan_backend_effect_scale();
    static int upscaled;   /* the scene's targets were made for that */
    const u32 upscaling = rsx_vulkan_backend_upscaling();
    const int same_mode = upscaling == s_upscaling;
    /* these two draw the scene alike: the targets stay when one follows the other */
    const int alike = (upscaling == RSX_VULKAN_UPSCALING_FAST || upscaling == RSX_VULKAN_UPSCALING_PERFORMANCE) &&
                      (s_upscaling == RSX_VULKAN_UPSCALING_FAST || s_upscaling == RSX_VULKAN_UPSCALING_PERFORMANCE);
    s_upscaling = upscaling;
    const int same_scene = (same_mode || alike) && upscaled == vk_up_on();
    upscaled = vk_up_on();
    if (!same_mode) VK_LOG("upscaling: mode %u\n", upscaling);
    if (!upscaled) vk_up_drop_size();
    if (shadow == s_shadow_scale && reflection == s_reflection_scale && effect == s_effect_scale) return !same_scene;
    s_shadow_scale = shadow;
    s_reflection_scale = reflection;
    s_effect_scale = effect;
    VK_LOG("shadow maps %ux, reflections %ux, half-size effects %ux\n", shadow, reflection, effect);
    return 1;
}

/* mnc: the stretch for the shape that was asked for, the window's own without one. A window that is being
 * dragged to another size has a new shape in every frame, and new targets take time: its shape counts once it
 * has stayed for a few frames. */
static u32 vk_stretch_wanted(void)
{
    enum { STEADY_FRAMES = 15 };
    const u32 shape = __atomic_load_n(&s_ask.shape, __ATOMIC_ACQUIRE);
    static u32 seen = VK_STRETCH_ONE, steady;
    u64 width = shape >> 16, height = shape & 0xFFFFu;
    if (shape == VK_SHAPE_TITLE) return VK_STRETCH_ONE;
    if (!shape) {
        width = s_vk.sc_extent.width; height = s_vk.sc_extent.height;
        if (!width || !height) return s_stretch;   /* no window, or a minimized one */
    }
    u32 stretch = (u32)((width * s_vk.height * VK_STRETCH_ONE + height * s_vk.width / 2u) / (height * s_vk.width));
    /* a pixel more or less is no other shape */
    if (stretch > VK_STRETCH_ONE - VK_STRETCH_ONE / 200u && stretch < VK_STRETCH_ONE + VK_STRETCH_ONE / 200u) stretch = VK_STRETCH_ONE;
    stretch = vk_clamp_u32(stretch, VK_STRETCH_ONE / 4u, VK_STRETCH_ONE * 4u);
    if (shape) return stretch;
    steady = stretch == seen ? steady + 1u : 0u;
    seen = stretch;
    return steady >= STEADY_FRAMES ? stretch : s_stretch;
}

/* mnc: rsx_draw_backend.take_settings. The GPU is idle for a change; it takes a few frames' time, in a
 * menu. */
static int vk_eng_take_settings(void* user)
{
    (void)user;
    vk_eng_take_anisotropy();
    if (rsx_vulkan_backend_vsync() != s_vsync) {
        s_vsync = !s_vsync;
        s_vk_resized = 1;   /* the next present makes the swapchain anew */
    }
    const int scales_new = vk_eng_take_target_scales();
    const u32 wanted = rsx_vulkan_backend_render_scale(), before = s_res_scale;
    const u32 stretch = vk_stretch_wanted(), stretch_before = s_stretch;
    if (wanted == before && stretch == stretch_before) return scales_new;
    if (s_vpt.pt) {   /* its pictures belong to the present thread */
        static int said;
        if (wanted != before || !said) VK_LOG("render resolution: with the present thread a new one needs a restart\n");
        said = 1;
        rsx_vulkan_backend_set_render_scale(before);
        return scales_new;
    }
    vk_eng_wait_idle();
    pthread_mutex_lock(&s_vk.present_mu);
    vk_destroy_image(&s_vk.color);
    vk_destroy_buffer(&s_vk.readback);
    s_res_scale = wanted;
    s_stretch = stretch;
    if (vk_create_offscreen()) {
        VK_LOG("render resolution: no memory for %u%%, back to %u%%\n", wanted, before);
        vk_destroy_image(&s_vk.color);
        vk_destroy_buffer(&s_vk.readback);
        s_res_scale = before;
        s_stretch = stretch_before;
        rsx_vulkan_backend_set_render_scale(before);
        if (vk_create_offscreen()) VK_LOG("render resolution: the picture cannot be shown any more\n");
    }
    pthread_mutex_unlock(&s_vk.present_mu);
    if (s_vk.color.img && !vk_begin()) {
        vk_blank_offscreen();
        vk_submit_and_wait();
    }
    __atomic_store_n(&s_ask.stretch, s_stretch, __ATOMIC_RELEASE);
    VK_LOG("render resolution: %u%% in each direction, the picture is %ux%u\n", s_res_scale, vk_out_w(), vk_out_h());
    return scales_new || s_res_scale != before || s_stretch != stretch_before;
}

/* mnc: rsx_draw_backend.target_outdated */
static int vk_eng_target_outdated(void* user, u32 target)
{
    (void)user;
    if (target == 0u || target >= VK_ENG_MAX_OBJ) return 0;
    const vk_eng_obj* o = &s_eobj[target];
    if (o->kind == VK_ENG_DEPTH) return o->image_scale != vk_res_scale_for(o->w, o->h) || o->image_pack != vk_pack_for(o->w, o->h);
    return o->kind == VK_ENG_COLOR && (vk_scale_of(o) != vk_res_scale_for(o->w, o->h) || vk_pack_of(o) != vk_pack_for(o->w, o->h));
}

/* Pixels a 2D transfer put into guest memory, pushed into the colour target
 * that rectangle belongs to. */
static void vk_eng_color_target_write(void* user, u32 surface, u32 x, u32 y,
                                      u32 w, u32 h, const void* rows, u32 row_bytes)
{
    (void)user;
    vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    if (!o || o->fmt != VK_FORMAT_R8G8B8A8_UNORM) return;   /* rows are R,G,B,A */
    if (!rows || !w || !h || x + w > o->w || y + h > o->h) return;
    vk_eng_upload_scaled(o, x, y, w, h, rows, row_bytes);
}

static void vk_eng_readback(void* user, u32 surface, u32 x, u32 y, u32 w, u32 h,
                            void* out, u32 out_pitch)
{
    vk_rp_close();   /* mnc: end a merged render pass first (vk_eng_draw) */
    (void)user;
    vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    if (!o || !out || !out_pitch || !w || !h || x + w > o->w || y + h > o->h) return;
    const vk_area area = vk_area_of(o, x, y, w, h);
    vk_buffer* const st = vk_stage_get(&s_rb_stage, (VkDeviceSize)area.width * area.height * o->bpp, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    if (!st) return;
    if (!vk_begin()) {
        vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        VkBufferImageCopy region = {
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .imageOffset = { (int32_t)area.x, (int32_t)area.y, 0 }, .imageExtent = { area.width, area.height, 1 },
        };
        pvkCmdCopyImageToBuffer(s_vk.cmd, o->im.img, VK_IMAGE_LAYOUT_GENERAL, st->buf, 1, &region);
        VkBufferMemoryBarrier hb = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = st->buf, .offset = 0, .size = VK_WHOLE_SIZE,
        };
        pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                              0, 0, NULL, 1, &hb, 0, NULL);
        if (!vk_submit_and_wait()) {
            vk_invalidate(st);
            vk_eng_take_guest_pixels((const u8*)st->ptr, o, &area, x, y, w, h, o->bpp, out, out_pitch);
        }
    }
}

/* ---- E3: textures ---------------------------------------------------------
 * The engine decodes every level to host rows (rsx_texture_decode) and hands
 * them over one upload each; the crossbar is a property of the view, so it
 * becomes the image view's component mapping. A cube map (faces == 6) is a
 * six-layer cube-compatible image, each face uploaded into its layer, sampled
 * through a CUBE view; the pipelines that sample one use the split set layout
 * (vk_eng_split_layout). */
/* mnc: give back an image no command has named yet, so without waiting for any. */
static void vk_eng_image_unmake(vk_image* im)
{
    if (im->view) pvkDestroyImageView(s_vk.device, im->view, NULL);
    if (im->srgb) pvkDestroyImageView(s_vk.device, im->srgb, NULL);   /* mnc: rsx_vk_texture_gamma.h */
    if (im->img)  pvkDestroyImage(s_vk.device, im->img, NULL);
    vk_image_memory_free(im);
    memset(im, 0, sizeof *im);
}

/* mnc: `beside`: another thread may be recording draws, so only what vk_fill_image can do. */
static u32 vk_eng_texture_make(rsx_be_format fmt, u32 w, u32 h, u32 mips, u32 faces, u32 remap, u32 rsx_fmt,
                               int beside)
{
    u32 bpp;
    const VkFormat vf = vk_eng_format(fmt, &bpp);
    const int bc = (fmt == RSX_BE_FMT_BC1 || fmt == RSX_BE_FMT_BC2 || fmt == RSX_BE_FMT_BC3);
    if (vf == VK_FORMAT_UNDEFINED || !w || !h || w > vk_max_dim() || h > vk_max_dim() ||
        (bc && !s_vk.bc_ok))
        return 0;
    const int cube = (faces == 6);
    if ((faces != 1 && !cube) || (cube && w != h)) return 0;   /* cube faces are square */
    if (!mips) mips = 1;
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0, .imageType = VK_IMAGE_TYPE_2D,
        .format = vf, .extent = { w, h, 1 }, .mipLevels = mips, .arrayLayers = cube ? 6u : 1u,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    VkMemoryRequirements req;
    u32 type;
    VkImageFormatListCreateInfo list;   /* mnc */
    VkFormat formats[2];
    vk_srgb_allow(&ici, &list, formats);
    if (pvkCreateImage(s_vk.device, &ici, NULL, &o->im.img) != VK_SUCCESS) goto fail;
    pvkGetImageMemoryRequirements(s_vk.device, o->im.img, &req);
    if (vk_find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type) &&
        vk_find_memory_type(req.memoryTypeBits, 0, &type)) goto fail;
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = req.size, .memoryTypeIndex = type };
    if ((vk_pool_take(&o->im, &req, type) &&   /* mnc: a place in a block first */
         pvkAllocateMemory(s_vk.device, &mai, NULL, &o->im.mem) != VK_SUCCESS) ||
        pvkBindImageMemory(s_vk.device, o->im.img, o->im.mem, o->im.pool_from) != VK_SUCCESS ||
        vk_eng_make_view(o->im.img, vf, mips, vk_remap(remap, rsx_fmt), cube, &o->im))
        goto fail;
    o->kind = VK_ENG_TEXTURE; o->fmt = vf; o->w = w; o->h = h; o->cube = (u8)cube; o->mips = mips;
    o->bpp = bc ? 0 : bpp; o->block = bc ? bpp : 0;
    o->remap = remap; o->rsx_fmt = rsx_fmt;   /* mnc */
    /* UNDEFINED -> GENERAL for every level and face before the uploads arrive. */
    /* mnc: in the open batch when there is one. The uploads are recorded behind it and the
     * draws that sample the texture behind those, so nothing has to wait for the GPU here:
     * that wait came twice for each new texture (the pending batch, then this barrier), and a
     * street that streams in brings dozens in one frame. */
    if (vk_fill_image(o->im.img) == 0) return hd;   /* mnc: ahead of the batch, see s_fill */
    if (beside) goto fail;
    const int batch = vk_eb_active();
    if (!(batch && s_eb_pending) && vk_begin()) goto fail;
    vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    if (batch) vk_eb_recorded();
    else if (vk_submit_and_wait()) goto fail;
    return hd;
fail:
    vk_eng_image_unmake(&o->im);
    memset(o, 0, sizeof *o);
    return 0;
}

static u32 vk_eng_texture_create(void* user, rsx_be_format fmt, u32 w, u32 h,
                                 u32 mips, u32 faces, u32 remap, u32 rsx_fmt)
{
    (void)user;
    return vk_eng_texture_make(fmt, w, h, mips, faces, remap, rsx_fmt, 0);
}

static void vk_eng_texture_upload(void* user, u32 texture, u32 face, u32 mip, u32 w, u32 h,
                                  const void* src, u32 row_bytes, u32 rows)
{
    (void)user;
    vk_eng_obj* o = vk_eng_get(texture, VK_ENG_TEXTURE);
    if (!o || !src || !row_bytes || !rows || face >= (o->cube ? 6u : 1u) || mip >= o->mips) return;
    /* A BC row is a row of 4x4 blocks; the engine's `rows` already counts them. */
    const size_t tight = o->block ? (size_t)((w + 3u) / 4u) * o->block : (size_t)w * o->bpp;
    /* mnc: no draw can have looked at a level that was never there, so its first texels need not
     * wait for their turn among the draws. */
    const u32 bit = face * 16u + mip;
    if (mip < 16u && !(o->filled[bit >> 5] >> (bit & 31u) & 1u)) {
        const VkBufferImageCopy region = {
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, mip, face, 1 },
            .imageExtent = { w, h, 1 },
        };
        o->filled[bit >> 5] |= 1u << (bit & 31u);
        if (vk_fill_level(o->im.img, &region, src, tight < row_bytes ? tight : row_bytes, rows, row_bytes) == 0) return;
    }
    vk_eng_upload_rows(o->im.img, face, mip, w, h, tight, rows, src, row_bytes);
}

/* mnc: see vk_eng_surface_view. g_vk_surface_view_hint_off turns the hints off while the
 * game runs, to compare. */
#define VK_SURFACE_VIEW_HINTS 1024u   /* a power of two */
static u32 s_surface_view_hint[VK_SURFACE_VIEW_HINTS];
volatile int g_vk_surface_view_hint_off;

static u32 vk_eng_surface_view_hint_at(u32 surface, u32 remap, u32 rsx_format)
{
    /* multiplicative hash, the top 10 bits: neighbouring surfaces with a few crossbars each do
     * not land on each other */
    return ((surface * 0x9E3779B1u) ^ (remap * 0x85EBCA6Bu) ^ (rsx_format * 0xC2B2AE35u)) * 0x27D4EB2Fu >> 22;
}

/* mnc: rsx_draw_backend.surface_view_known: the hint, when it is right */
static u32 vk_eng_surface_view_known(void* user, u32 surface, u32 remap, u32 rsx_format)
{
    (void)user;
    const u32 at = s_surface_view_hint[vk_eng_surface_view_hint_at(surface, remap, rsx_format)];
    if (g_vk_surface_view_hint_off || !at || at >= VK_ENG_MAX_OBJ || !vk_eng_get(surface, VK_ENG_COLOR)) return 0;
    const vk_eng_obj* o = &s_eobj[at];
    return o->kind == VK_ENG_VIEW && o->surface == surface && o->remap == remap && o->rsx_fmt == rsx_format ? at : 0;
}

/* A colour target sampled with a unit's crossbar: an extra view of the same
 * image, cached by (surface, crossbar, format) and released with the target. */
static u32 vk_eng_surface_view(void* user, u32 surface, u32 remap, u32 rsx_format)
{
    (void)user;
    vk_eng_obj* t = vk_eng_get(surface, VK_ENG_COLOR);
    if (!t) return 0;
    /* mnc: the view found last time for this (surface, crossbar, format), tried before the
     * search of the whole object table below. Every draw that samples a render target asks,
     * and the search cost 1.8% of the frame rate in Midnight Club LA's free roam. The remembered
     * handle is only a hint: it is used when that object is still such a view, which is what
     * the search tests, so a view released or a handle reused since falls through to it. */
    const u32 known = vk_eng_surface_view_known(user, surface, remap, rsx_format);
    if (known) return known;
    u32* const hint = &s_surface_view_hint[vk_eng_surface_view_hint_at(surface, remap, rsx_format)];
    for (u32 i = 1; i < VK_ENG_MAX_OBJ; i++)
        if (s_eobj[i].kind == VK_ENG_VIEW && s_eobj[i].surface == surface &&
            s_eobj[i].remap == remap && s_eobj[i].rsx_fmt == rsx_format)
            return *hint = i;
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    if (vk_eng_make_view(t->im.img, t->fmt, 1, vk_remap(remap, rsx_format), 0, &o->im)) {
        memset(o, 0, sizeof *o); return 0;
    }
    o->kind = VK_ENG_VIEW; o->fmt = t->fmt; o->w = t->w; o->h = t->h; o->scale = t->scale; o->pack = t->pack;
    o->surface = surface; o->remap = remap; o->rsx_fmt = rsx_format;
    return *hint = hd;
}
/* ---- colour feedback snapshots ---------------------------------------------
 * A draw that samples a colour target it is also writing (in-place deferred
 * lighting: read the albedo, write the lit colour over it) gets a copy of
 * that target taken just before it. The engine asks for one per such draw
 * (rsx_draw_backend.color_snapshot) and releases the previous one; without
 * this hook it falls back to the guest-memory bytes at the target's address,
 * which hold whatever was last stored there -- for Twisted Metal the previous
 * frame's UI, lit and composited into the next frame.
 *
 * Every operation here is one synchronous submission, so the copy is already
 * in command order: after the draws before it, before the draw that samples
 * it. The copy is a COLOR object marked `snapshot` so the engine can take a
 * crossbar view of it (vk_eng_surface_view); it is never an attachment.
 * Released copies keep their images in a small pool, since a lit frame asks
 * for one per light. */
#define VK_SNAP_POOL 8
static struct { vk_image im; VkFormat fmt; u32 w, h, scale, pack; } s_snap_pool[VK_SNAP_POOL];
static u32 s_snap_pool_n;
static vk_buffer s_snap_st;         /* depth snapshot bounce buffer (vk_eng_depth_snapshot) */

static void vk_eng_snapshot_recycle(vk_eng_obj* o)
{
    if (s_snap_pool_n < VK_SNAP_POOL && o->im.img) {
        s_snap_pool[s_snap_pool_n].im = o->im;
        s_snap_pool[s_snap_pool_n].fmt = o->fmt;
        s_snap_pool[s_snap_pool_n].w = o->w;
        s_snap_pool[s_snap_pool_n].h = o->h;
        s_snap_pool[s_snap_pool_n].scale = vk_scale_of(o);
        s_snap_pool[s_snap_pool_n].pack = vk_pack_of(o);
        s_snap_pool_n++;
    } else {
        vk_destroy_image(&o->im);
    }
}

static void vk_eng_snapshot_pool_drain(void)
{
    for (u32 i = 0; i < s_snap_pool_n; i++) vk_destroy_image(&s_snap_pool[i].im);
    s_snap_pool_n = 0;
    vk_destroy_buffer(&s_snap_st);
}

static u32 vk_eng_color_snapshot(void* user, u32 surface)
{
    vk_rp_close();   /* mnc: end a merged render pass first (vk_eng_draw) */
    (void)user;
    const vk_eng_obj* t = vk_eng_get(surface, VK_ENG_COLOR);
    if (!t || t->snapshot) return 0;
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    const u32 s = vk_scale_of(t);
    int reused = 0;
    for (u32 i = 0; i < s_snap_pool_n; i++)
        if (s_snap_pool[i].fmt == t->fmt && s_snap_pool[i].w == t->w && s_snap_pool[i].h == t->h &&
            s_snap_pool[i].scale == s && s_snap_pool[i].pack == vk_pack_of(t)) {
            o->im = s_snap_pool[i].im;
            s_snap_pool[i] = s_snap_pool[--s_snap_pool_n];
            reused = 1;
            break;
        }
    if (!reused && vk_create_image(&o->im, t->fmt, vk_px_w(t, t->w), vk_px_h(t, t->h),
                                   VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                   VK_IMAGE_ASPECT_COLOR_BIT)) {
        vk_destroy_image(&o->im);
        memset(o, 0, sizeof *o);
        return 0;
    }
    o->kind = VK_ENG_COLOR; o->snapshot = VK_ENG_SNAPSHOT_COPY;
    o->fmt = t->fmt; o->bpp = t->bpp; o->w = t->w; o->h = t->h; o->scale = s; o->pack = t->pack;
    if (vk_begin()) { vk_eng_release(user, hd); return 0; }
    vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT,
                     reused ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED);
    vk_barrier_image(t->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    VkImageCopy c = {
        .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .extent = { vk_px_w(t, t->w), vk_px_h(t, t->h), 1 },
    };
    pvkCmdCopyImage(s_vk.cmd, t->im.img, VK_IMAGE_LAYOUT_GENERAL,
                    o->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    /* The copy, made visible to whatever samples it next. */
    vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    if (vk_submit_and_wait()) { vk_eng_release(user, hd); return 0; }
    return hd;
}

/* mnc: the top-left w x h of a colour target as a texture of its own
 * (rsx_draw_backend.color_corner). Like a depth snapshot, the copy joins the open batch
 * instead of waiting for the GPU: it is asked for every frame, and the full barriers around
 * it put it after the draws before it and before the draw that samples it. */
static u32 vk_eng_color_corner(void* user, u32 surface, u32 w, u32 h, u32 dst)
{
    vk_rp_close();
    const vk_eng_obj* t = vk_eng_get(surface, VK_ENG_COLOR);
    if (!t || t->snapshot || !w || !h || w > t->w || h > t->h) return 0;
    vk_eng_obj* o = vk_eng_get(dst, VK_ENG_COLOR);
    const u32 s = vk_scale_of(t);
    const int refill = o && o->snapshot == VK_ENG_SNAPSHOT_COPY && o->fmt == t->fmt && o->w == w && o->h == h &&
                       vk_scale_of(o) == s && vk_pack_of(o) == vk_pack_of(t);
    if (!refill) {
        if (o) return 0;
        dst = vk_eng_alloc();
        if (!dst) return 0;
        o = &s_eobj[dst];
        if (vk_create_image(&o->im, t->fmt, vk_px_w(t, w), vk_px_h(t, h),
                            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                            VK_IMAGE_ASPECT_COLOR_BIT)) {
            vk_destroy_image(&o->im);
            memset(o, 0, sizeof *o);
            return 0;
        }
        o->kind = VK_ENG_COLOR; o->snapshot = VK_ENG_SNAPSHOT_COPY;
        o->fmt = t->fmt; o->bpp = t->bpp; o->w = w; o->h = h; o->scale = s; o->pack = t->pack;
    }
    const int batch = vk_eb_active();
    if (!(batch && s_eb_pending) && vk_begin()) {
        if (!refill) vk_eng_release(user, dst);
        return 0;
    }
    vk_cmd_after_everything(s_vk.cmd);
    vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT,
                     refill ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED);
    vk_barrier_image(t->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    const VkImageCopy region = {
        .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .extent = { vk_px_w(t, w), vk_px_h(t, h), 1 },
    };
    pvkCmdCopyImage(s_vk.cmd, t->im.img, VK_IMAGE_LAYOUT_GENERAL,
                    o->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    if (batch) {
        vk_eb_recorded();
        return dst;
    }
    if (vk_submit_and_wait()) {
        if (!refill) vk_eng_release(user, dst);
        return 0;
    }
    return dst;
}

/* ---- E4: depth snapshots --------------------------------------------------
 * A depth target read as a texture, which the engine asks for only after a
 * depth-writing draw. Metal resolves it with a fullscreen pass into R32Float;
 * Vulkan can do it with two copies on the GPU, since a D32_SFLOAT depth
 * aspect copies out as 32-bit floats: depth -> buffer -> an R32_SFLOAT
 * texture. Other depth formats would need a conversion pass: they report 0.
 *
 * Each depth target keeps ONE snapshot texture (its handle in `surface`),
 * refilled on every request, so nothing accumulates however often the engine
 * invalidates and asks again; it goes when the depth target goes. */
static u32 vk_eng_depth_snapshot(void* user, u32 depth, u32 w, u32 h)
{
    vk_rp_close();   /* mnc: end a merged render pass first (vk_eng_draw) */
    vk_eng_obj* z = vk_eng_get(depth, VK_ENG_DEPTH);
    if (!z) return 0;
    if (s_vk.depth_format != VK_FORMAT_D32_SFLOAT &&
        s_vk.depth_format != VK_FORMAT_D32_SFLOAT_S8_UINT) {
        static int warned_fmt;
        if (!warned_fmt) { VK_LOG("engine: depth snapshots need D32_SFLOAT, this device uses %d\n",
                                  (int)s_vk.depth_format); warned_fmt = 1; }
        return 0;
    }
    if (w > z->w) w = z->w;
    if (h > z->h) h = z->h;
    if (!w || !h) return 0;
    const u32 s = vk_scale_of(z);

    u32 snap = z->surface;
    if (vk_eng_get(snap, VK_ENG_VIEW)) vk_eng_release(user, snap);   /* mnc: vk_eng_depth_view's */
    vk_eng_obj* t = vk_eng_get(snap, VK_ENG_TEXTURE);
    if (!t || t->w != w || t->h != h || vk_scale_of(t) != s || vk_pack_of(t) != vk_pack_of(z)) {
        if (t) vk_eng_release(user, snap);
        z->surface = 0;
        snap = vk_eng_alloc();
        if (!snap) return 0;
        t = &s_eobj[snap];
        if (vk_create_image(&t->im, VK_FORMAT_R32_SFLOAT, vk_px_w(z, w), vk_px_h(z, h),
                            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                            VK_IMAGE_ASPECT_COLOR_BIT)) {
            vk_destroy_image(&t->im); memset(t, 0, sizeof *t); return 0;
        }
        t->kind = VK_ENG_TEXTURE; t->fmt = VK_FORMAT_R32_SFLOAT; t->bpp = 4; t->w = w; t->h = h; t->scale = s; t->pack = z->pack;
        z = vk_eng_get(depth, VK_ENG_DEPTH);          /* same slot; reload for clarity */
        z->surface = snap;
        if (vk_begin()) return 0;
        vk_barrier_image(t->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
        if (vk_submit_and_wait()) return 0;
    }

    /* The bounce buffer stays (device-local when the device has it, grown as
     * needed): a fresh host buffer per snapshot cost ~4.8 ms each, 375 times
     * in 20 s of God of War: Ascension's first level. With draw batching the
     * copies join the open batch instead of a submission of their own; the
     * draws that sample the snapshot come after them in the same buffer, and
     * each batched draw starts with a full memory barrier. */
    const VkDeviceSize need = (VkDeviceSize)vk_px_w(z, w) * vk_px_h(z, h) * 4u;
    if (s_snap_st.size < need) {
        vk_destroy_buffer(&s_snap_st);                   /* flushes a pending batch first */
        if (vk_create_device_buffer(&s_snap_st, need,
                                    VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT)) {
            vk_destroy_buffer(&s_snap_st); return 0;
        }
    }
    vk_buffer st = s_snap_st;
    const int batch = vk_eb_active();
    int rc = (batch && s_eb_pending) ? 0 : vk_begin();
    if (!rc && batch) vk_cmd_after_everything(s_vk.cmd);
    if (!rc) {
        vk_barrier_image(z->im.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
        vk_barrier_image(t->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        VkBufferImageCopy out = { .imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 },
                                  .imageExtent = { vk_px_w(z, w), vk_px_h(z, h), 1 } };
        pvkCmdCopyImageToBuffer(s_vk.cmd, z->im.img, VK_IMAGE_LAYOUT_GENERAL, st.buf, 1, &out);
        VkBufferMemoryBarrier bb = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = st.buf, .offset = 0, .size = VK_WHOLE_SIZE };
        pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              0, 0, NULL, 1, &bb, 0, NULL);
        VkBufferImageCopy in = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                 .imageExtent = { vk_px_w(z, w), vk_px_h(z, h), 1 } };
        pvkCmdCopyBufferToImage(s_vk.cmd, st.buf, t->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &in);
        if (batch) {
            vk_barrier_image(t->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
            if (++s_eb_pending >= vk_eb_max()) vk_eng_flush();
        } else
            rc = vk_submit_and_wait();
    }
    return rc ? 0 : snap;
}

/* mnc: rsx_draw_backend.depth_view: a view of the depth target's own image. The snapshot above copies it to
 * a buffer and from there into a texture. Midnight Club LA samples its 1280x1280 shadow map in every frame
 * by day; at 6 times the size that was 470 MB of copies, 3 ms of a 9 ms frame on a Radeon RX 6750 XT.
 *
 * Nothing is recorded here. A draw that samples the view is in a later render pass than those that wrote
 * the depth, and each pass starts after everything before it (vk_cmd_after_everything). The view takes the
 * snapshot's place in `surface` and goes with the depth target. PS3RECOMP_VK_DEPTH_VIEW=0: always copy. */
static u32 vk_eng_depth_view(void* user, u32 depth, u32 w, u32 h)
{
    static int s_works;   /* 0 = not asked yet, -1 = no */
    if (!s_works) {
        const char* const asked = getenv("PS3RECOMP_VK_DEPTH_VIEW");
        const VkFormatFeatureFlags needed = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        VkFormatProperties format;
        pvkGetPhysicalDeviceFormatProperties(s_vk.phys, s_vk.depth_format, &format);
        /* 32-bit floats, so that a shader reads the numbers that it gets from a snapshot */
        s_works = !(asked && *asked == '0') && (format.optimalTilingFeatures & needed) == needed &&
                  (s_vk.depth_format == VK_FORMAT_D32_SFLOAT || s_vk.depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT) ? 1 : -1;
    }
    vk_eng_obj* const z = vk_eng_get(depth, VK_ENG_DEPTH);
    /* all of the image, drawn at the size it was made for */
    if (s_works < 0 || !z || w != z->w || h != z->h || vk_scale_of(z) != z->image_scale ||
        vk_pack_of(z) != (z->image_pack ? z->image_pack : VK_PACK_ONE))
        return 0;
    if (vk_eng_get(z->surface, VK_ENG_VIEW)) return z->surface;
    if (vk_eng_get(z->surface, VK_ENG_TEXTURE)) vk_eng_release(user, z->surface);
    z->surface = 0;
    const u32 made = vk_eng_alloc();
    if (!made) return 0;
    vk_eng_obj* const view = &s_eobj[made];
    const VkImageViewCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = z->im.img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = s_vk.depth_format, .subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 },
    };
    if (pvkCreateImageView(s_vk.device, &info, NULL, &view->im.view) != VK_SUCCESS) { memset(view, 0, sizeof *view); return 0; }
    view->im.serial = vk_next_view();
    view->kind = VK_ENG_VIEW; view->fmt = s_vk.depth_format; view->w = w; view->h = h;
    view->scale = z->scale; view->pack = z->pack; view->surface = depth;
    VK_LOG("engine: a %ux%u depth target is sampled without a copy (%u%%)\n", w, h, z->image_scale);
    return z->surface = made;
}

/* The depth aspect of a D32_SFLOAT target copies out as 32-bit floats, which
 * is what the engine asks for; other depth formats report failure. */
static int vk_eng_depth_readback(void* user, u32 depth, u32 x, u32 y, u32 w, u32 h,
                                 float* out, u32 out_pitch)
{
    vk_rp_close();   /* mnc: end a merged render pass first (vk_eng_draw) */
    (void)user;
    vk_eng_obj* z = vk_eng_get(depth, VK_ENG_DEPTH);
    if (!z || !out || !w || !h || x + w > z->w || y + h > z->h ||
        out_pitch < w * 4u || (s_vk.depth_format != VK_FORMAT_D32_SFLOAT &&
                                  s_vk.depth_format != VK_FORMAT_D32_SFLOAT_S8_UINT))
        return -1;
    const vk_area area = vk_area_of(z, x, y, w, h);
    vk_buffer* const st = vk_stage_get(&s_rb_stage, (VkDeviceSize)area.width * area.height * 4u, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    if (!st) return -1;
    int rc = vk_begin();
    if (!rc) {
        vk_barrier_image(z->im.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
        VkBufferImageCopy region = {
            .imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 },
            .imageOffset = { (int32_t)area.x, (int32_t)area.y, 0 }, .imageExtent = { area.width, area.height, 1 },
        };
        pvkCmdCopyImageToBuffer(s_vk.cmd, z->im.img, VK_IMAGE_LAYOUT_GENERAL, st->buf, 1, &region);
        VkBufferMemoryBarrier hb = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = st->buf, .offset = 0, .size = VK_WHOLE_SIZE,
        };
        pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                              0, 0, NULL, 1, &hb, 0, NULL);
        rc = vk_submit_and_wait();
        if (!rc) {
            vk_invalidate(st);
            vk_eng_take_guest_pixels((const u8*)st->ptr, z, &area, x, y, w, h, 4u, out, out_pitch);
        }
    }
    return rc ? -1 : 0;
}
/* ---- E2: pipelines and draws ---------------------------------------------
 * A pipeline handle carries the two translated modules and the render state
 * the engine keyed it on. Topology is not part of that key (Metal sets it on
 * the encoder), but Vulkan 1.0 bakes it into the pipeline, so each handle
 * builds its VkPipeline per topology on first use.
 *
 * Bindings are the translator's contract (rsx_shader_spirv.h), and the set
 * layout, pipeline layout, descriptor set and constant UBO are the ones the
 * vtable guest path already creates. Vertex inputs are the engine's compact
 * layout: slot n is a float4 at n*16, at location n, as Metal reads it.
 * Known gaps, stated rather than guessed: vertex-texture units (their
 * samplers s0..s3 would alias the pixel samplers' binding), colour targets
 * other than RGBA8 and RGBA16F, depth-only passes, and stencil (the depth format
 * has no stencil aspect yet, so the test is inert). */
/* As many as the engine keeps (ENG_MAX_PIPELINES in rsx_draw_engine.c). God of
 * War: Ascension selects ~740 distinct fragment programs in its first level on
 * top of the menu's; with 512 slots every later pipeline failed silently and the
 * level drew nothing but its clears. */
#define VK_ENG_MAX_PIPE   8192
#define VK_ENG_TOPOLOGIES 5
#define VK_ENG_SRGB_SETS  3   /* mnc: sets of units with an sRGB view, besides all of them. The first is always none */
/* mnc: was 64. Midnight Club LA draws a car's damage, the shadows and the light maps into some fifty small targets
 * and changes the depth target under them, so a race goes through more pairs than that. A full cache waits for the
 * GPU to finish everything and then starts empty, which came 35 times a second at 1 to 2 ms. */
#define VK_ENG_FB_CACHE   512
#define VK_ENG_FB_SLOTS   2048u          /* of the hash table over it, a power of two */
#define VK_ENG_FB_FEW     64u            /* with SPURS_AB=fbs off: as many as before */

typedef struct vk_eng_pipe {
    int                 used;
    VkShaderModule      vs, fs;
    rsx_be_render_state rs;
    u32                 nslots, stride, rt_count;
    VkFormat            rt_fmt;          /* picks the render pass it is built against */
    u32                 cube_mask;       /* TextureCube units: the split set layout */
    int                 camera;          /* mnc: the vertex program reads the matrix to the screen (s_scene) */
    u32                 lift;            /* mnc: see vk_up_lift */
    /* mnc: the units whose gamma a view can undo (rsx_vk_texture_gamma.h). `variant` is for all of them; `other` for
     * other sets, when a texture has no such view. */
    u32                 srgb_units;
    VkPipeline          variant[VK_ENG_TOPOLOGIES];
    struct { u32 units; VkPipeline variant[VK_ENG_TOPOLOGIES]; } other[VK_ENG_SRGB_SETS];
    u32                 others;
} vk_eng_pipe;

static vk_eng_pipe s_epipe[VK_ENG_MAX_PIPE];

/* mnc: rsx_vk_upscale.h */
static u32 vk_up_before_draw(const vk_eng_pipe* P, u32* was);
static void vk_up_recorded(rsx_topology topology, u32 stride, int kept, VkBuffer vertices, VkDeviceSize first_vertex, u32 vertex_count,
                           VkBuffer indices, VkDeviceSize first_index, u32 index_count, const float depth_bias[2]);
static void vk_up_shift(const vk_eng_pipe* P, const vk_eng_obj* t, float* x, float* y);
static u32 vk_up_lift(const char* program);

/* VK_ENG_VTEX: the vertex texture units the engine path binds (vk_vertex_texture_bindings) */
static struct {
    VkRenderPass rp[VK_ENG_RT_FORMATS][RSX_BE_MAX_COLOR_TARGETS + 1]; /* by format, colour count */
    struct { u32 key[RSX_BE_MAX_COLOR_TARGETS + 1]; VkFramebuffer fb; } fb[VK_ENG_FB_CACHE];
    u32          fb_count;
    vk_image     scratch_depth;                          /* when no zeta is bound */
    u32          scratch_w, scratch_h;
    u32          pipeline;
    u32          vs_bytes, ps_bytes;
    /* mnc: the rows of the bound vertex constants that hold values (vk_eng_take_vs_constants);
     * vs_whole when every row does */
    int          vs_whole;
    u32          vs_run_count;
    rsx_be_constant_run vs_runs[RSX_BE_MAX_CONSTANT_RUNS];
    u8*          ucpu;                /* the constants, in the shared UBO's layout */
    u32          tex[RSX_BE_MAX_TEXTURES];
    rsx_be_sampler_desc samp[RSX_BE_MAX_TEXTURES];
    u32          tex_mask;
    u32          srgb;                /* mnc: those of the draw being recorded with an sRGB view */
    /* mnc: vertex texture units (rsx_vtexN, register tN+16 / sN+16 after vk_eng_translate) */
    u32          vtex[VK_ENG_VTEX];
    rsx_be_sampler_desc vsamp[VK_ENG_VTEX];
    u32          vtex_mask;
    float        vp[4];
    u32          sc[4];
    int          have_vp, have_sc;
    u32          stencil_ref;
    float        depth_bounds[2];     /* min, max for the next draw */
    float        depth_bias[2];       /* constant, slope for the next draw */
    float        blend_color[4];      /* r, g, b, a blend constant for the next draw */
    vk_buffer    indices;
    u32          warned;
    /* The split set layout (vk_eng_split_layout) and its one set, made the
     * first time a pipeline samples a cube map; the 1x1 cube a cube unit
     * with nothing bound samples. */
    VkDescriptorSetLayout split_layout;
    VkDescriptorPool      split_pool;
    VkDescriptorSet       split_set;
    VkPipelineLayout      split_pipe_layout;
    u32                   dummy_cube;
    u32                   dummy_2d;
    int                   dummies_made;   /* mnc: both are there, see vk_eng_texture_create_beside */
} s_e2;

#define VK_ENG_SAMP_CACHE 254   /* mnc: was 64. A place in it has to fit a byte, below VK_ENG_SAMP_NONE */
static struct { u64 key; VkSampler s; } s_esamp[VK_ENG_SAMP_CACHE];
static u32 s_esamp_count;
#define VK_ENG_SAMP_SLOTS 1024u  /* a power of two */
static u8 s_esamp_at[VK_ENG_SAMP_SLOTS];   /* mnc: hash table over s_esamp's keys: place + 1, 0 = empty */

/* mnc: nothing recorded or executing may use one, and no kept descriptor set may hold one */
static void vk_eng_drop_samplers(void)
{
    for (u32 i = 0; i < s_esamp_count; i++) pvkDestroySampler(s_vk.device, s_esamp[i].s, NULL);
    s_esamp_count = 0;
    memset(s_esamp_at, 0, sizeof s_esamp_at);
}

static u16 s_efb_at[VK_ENG_FB_SLOTS];     /* mnc: hash table over s_e2.fb's keys: place + 1, 0 = empty */
volatile int g_vk_few_framebuffers;      /* mnc: in-run comparison SPURS_AB=fbs, see VK_ENG_FB_CACHE */

static void vk_eng_drop_framebuffers(void)
{
    vk_eng_flush();
    for (u32 i = 0; i < s_e2.fb_count; i++)
        if (s_e2.fb[i].fb) pvkDestroyFramebuffer(s_vk.device, s_e2.fb[i].fb, NULL);
    s_e2.fb_count = 0;
    memset(s_efb_at, 0, sizeof s_efb_at);
}

/* The render pass for `n` colour attachments of format `cf` plus depth,
 * LOAD/STORE in GENERAL like the vtable path's: clears are separate
 * operations. An MRT set shares target A's format (engine contract). */
static VkRenderPass vk_eng_render_pass(VkFormat cf, u32 n)
{
    const int fi = vk_eng_rt_index(cf);
    if (fi < 0 || n < 1 || n > RSX_BE_MAX_COLOR_TARGETS) return VK_NULL_HANDLE;
    if (s_e2.rp[fi][n]) return s_e2.rp[fi][n];
    VkAttachmentDescription att[RSX_BE_MAX_COLOR_TARGETS + 1];
    VkAttachmentReference   cref[RSX_BE_MAX_COLOR_TARGETS];
    for (u32 i = 0; i <= n; i++) {
        att[i] = (VkAttachmentDescription){
            .format = (i < n) ? cf : s_vk.depth_format,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            /* Stencil lives across draws like depth does (a title writes it in
             * one pass and tests it in the next); ignored for colour and for
             * depth formats without stencil. */
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
            .stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE,
            .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL };
        if (i < n) cref[i] = (VkAttachmentReference){ i, VK_IMAGE_LAYOUT_GENERAL };
    }
    VkAttachmentReference dref = { n, VK_IMAGE_LAYOUT_GENERAL };
    VkSubpassDescription sub = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                 .colorAttachmentCount = n, .pColorAttachments = cref,
                                 .pDepthStencilAttachment = &dref };
    VkRenderPassCreateInfo rci = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                   .attachmentCount = n + 1, .pAttachments = att,
                                   .subpassCount = 1, .pSubpasses = &sub };
    if (pvkCreateRenderPass(s_vk.device, &rci, NULL, &s_e2.rp[fi][n]) != VK_SUCCESS)
        s_e2.rp[fi][n] = VK_NULL_HANDLE;
    return s_e2.rp[fi][n];
}

/* Tables carried from the Metal backend, itself copied from the D3D12 live
 * draw engine a title has shipped on. */
static VkBlendFactor vk_gcm_blend_factor(u32 f)
{
    switch (f) {
    case 0x0000: return VK_BLEND_FACTOR_ZERO;
    case 0x0001: return VK_BLEND_FACTOR_ONE;
    case 0x0300: return VK_BLEND_FACTOR_SRC_COLOR;
    case 0x0301: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 0x0302: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 0x0303: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 0x0304: return VK_BLEND_FACTOR_DST_ALPHA;
    case 0x0305: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 0x0306: return VK_BLEND_FACTOR_DST_COLOR;
    case 0x0307: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 0x0308: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    /* The blend constant (vk_eng_set_blend_color). These four used to fall
     * to ONE: a decal faded by the constant came out as a plain add, and a
     * bloom pass weighted by it went in at full strength. */
    case 0x8001: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x8002: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x8003: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x8004: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default:     return VK_BLEND_FACTOR_ONE;
    }
}
static VkBlendOp vk_gcm_blend_op(u32 e)
{
    switch (e) {
    case 0x8007: return VK_BLEND_OP_MIN;
    case 0x8008: return VK_BLEND_OP_MAX;
    case 0x800A: return VK_BLEND_OP_SUBTRACT;
    case 0x800B: return VK_BLEND_OP_REVERSE_SUBTRACT;
    default:     return VK_BLEND_OP_ADD;                  /* FUNC_ADD 0x8006 */
    }
}
static VkCompareOp vk_gcm_compare(u32 f)
{
    return (f >= 0x0200u && f <= 0x0206u) ? (VkCompareOp)(f - 0x0200u) : VK_COMPARE_OP_ALWAYS;
}
static VkStencilOp vk_gcm_stencil_op(u32 op)
{
    switch (op) {
    case 0x0000: return VK_STENCIL_OP_ZERO;
    case 0x1E01: return VK_STENCIL_OP_REPLACE;
    case 0x1E02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 0x1E03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 0x150A: return VK_STENCIL_OP_INVERT;
    case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default:     return VK_STENCIL_OP_KEEP;               /* GL_KEEP 0x1E00 */
    }
}
static VkStencilOpState vk_gcm_stencil_face(u32 func, u32 fail, u32 zfail, u32 zpass,
                                            u32 cmp_mask, u32 write_mask)
{
    VkStencilOpState s = { .failOp = vk_gcm_stencil_op(fail), .passOp = vk_gcm_stencil_op(zpass),
                           .depthFailOp = vk_gcm_stencil_op(zfail),
                           .compareOp = vk_gcm_compare(func),
                           .compareMask = cmp_mask & 0xFFu, .writeMask = write_mask & 0xFFu,
                           .reference = 0 };                /* dynamic */
    return s;
}

/* mnc: a vertex program's sampler register sN becomes s16+N (see
 * vk_eng_bind_vertex_textures). Returns a malloc'd copy, or NULL when there is
 * nothing to move. */
static char* vk_eng_move_vertex_samplers(const char* hlsl)
{
    if (!strstr(hlsl, "rsx_vsamp")) return NULL;
    const size_t n = strlen(hlsl);
    char* out = (char*)malloc(n + 64u);
    if (!out) return NULL;
    size_t o = 0;
    const char* p = hlsl;
    while (*p) {
        unsigned unit = 0;
        int used = 0;
        if (!strncmp(p, "SamplerState rsx_vsamp", 22) &&
            sscanf(p, "SamplerState rsx_vsamp%u : register(s%*u);%n", &unit, &used) == 1 && used > 0) {
            o += (size_t)sprintf(out + o, "SamplerState rsx_vsamp%u : register(s%u);", unit, 16u + unit);
            p += used;
            continue;
        }
        out[o++] = *p++;
        if (o + 48u > n + 64u) break;   /* cannot happen: at most 4 lines grow by 1 */
    }
    out[o] = 0;
    return out;
}

static int vk_eng_translate(const char* hlsl, int stage, VkShaderModule* out)
{
    char* moved = stage == RSX_SHADER_STAGE_VERTEX ? vk_eng_move_vertex_samplers(hlsl) : NULL;
    if (moved) hlsl = moved;
    u32 words = 0;
    const int failed = rsx_hlsl_to_spirv(hlsl, stage, s_g.spv, VK_SPV_WORDS, &words, s_g.log, sizeof s_g.log) || !words;
    free(moved);
    if (failed) {
        VK_LOG("engine: %s translation failed: %s\n",
               stage == RSX_SHADER_STAGE_VERTEX ? "vertex" : "fragment", s_g.log);
        return -1;
    }
    VkShaderModuleCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                    .codeSize = (size_t)words * 4u, .pCode = s_g.spv };
    return pvkCreateShaderModule(s_vk.device, &ci, NULL, out) == VK_SUCCESS ? 0 : -1;
}

/* A pixel program with a cube unit declares all sixteen units one by one
 * (TextureCube or Texture2D rsx_texN : register(tN)) instead of the
 * Texture2D array, and register(tN) is binding RSX_SPIRV_TEXTURE_BINDING + N
 * (rsx_shader_spirv.h): sixteen single bindings, where the shared layout has
 * one binding of sixteen. Those pipelines use this layout, made on first use
 * so a title without cube maps never builds it. */
static VkPipelineLayout vk_eng_split_layout(void)
{
    if (s_e2.split_pipe_layout) return s_e2.split_pipe_layout;
    const VkShaderStageFlags both = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutBinding b[3 + RSX_MAX_TEXTURES + 2 * VK_ENG_VTEX];
    b[0] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_VPCONST_BINDING, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, both, NULL };   /* mnc: see vk_guest_init */
    b[1] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_PSCONST_BINDING, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, both, NULL };
    b[2] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_SAMPLER_BINDING, VK_DESCRIPTOR_TYPE_SAMPLER,
                                           RSX_MAX_TEXTURES, VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++)
        b[3 + u] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_TEXTURE_BINDING + u,
                                                   VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1,
                                                   VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    vk_vertex_texture_bindings(b + 3 + RSX_MAX_TEXTURES);   /* mnc */
    VkDescriptorSetLayoutCreateInfo lci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                            .bindingCount = 3 + RSX_MAX_TEXTURES + 2 * VK_ENG_VTEX, .pBindings = b };
    VkDescriptorPoolSize ps[3] = {
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 2 },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, RSX_MAX_TEXTURES + VK_ENG_VTEX },
        { VK_DESCRIPTOR_TYPE_SAMPLER, RSX_MAX_TEXTURES + VK_ENG_VTEX },
    };
    VkDescriptorPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                       .maxSets = 1, .poolSizeCount = 3, .pPoolSizes = ps };
    if (pvkCreateDescriptorSetLayout(s_vk.device, &lci, NULL, &s_e2.split_layout) != VK_SUCCESS ||
        pvkCreateDescriptorPool(s_vk.device, &pci, NULL, &s_e2.split_pool) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                        .descriptorPool = s_e2.split_pool, .descriptorSetCount = 1,
                                        .pSetLayouts = &s_e2.split_layout };
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                        .setLayoutCount = 1, .pSetLayouts = &s_e2.split_layout };
    if (pvkAllocateDescriptorSets(s_vk.device, &dai, &s_e2.split_set) != VK_SUCCESS ||
        pvkCreatePipelineLayout(s_vk.device, &plci, NULL, &s_e2.split_pipe_layout) != VK_SUCCESS) {
        s_e2.split_pipe_layout = VK_NULL_HANDLE;
        return VK_NULL_HANDLE;
    }
    return s_e2.split_pipe_layout;
}

/* Which units a pixel program declares as TextureCube. */
static u32 vk_eng_cube_units(const char* ps_hlsl)
{
    u32 mask = 0;
    char decl[40];
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) {
        snprintf(decl, sizeof decl, "TextureCube rsx_tex%u ", u);
        if (strstr(ps_hlsl, decl)) mask |= 1u << u;
    }
    return mask;
}

static u32 vk_eng_pipeline_create(void* user, const char* vs_hlsl, const char* ps_hlsl,
                                  const rsx_be_render_state* rs, const rsx_vertex_layout_plan* layout,
                                  u32 vertex_stride, rsx_be_format rt_fmt, u32 rt_count)
{
    (void)user;
    /* Same gate as Metal: no guest programs, no engine pipelines. */
    if (!s_g.on || !vs_hlsl || !ps_hlsl || !rs || !layout || !vertex_stride) return 0;
    u32 rt_bpp;
    const VkFormat cf = vk_eng_format(rt_fmt, &rt_bpp);
    if (vk_eng_rt_index(cf) < 0) {
        if (!(s_e2.warned & 1u)) { VK_LOG("engine: colour format %d not supported yet\n", (int)rt_fmt); s_e2.warned |= 1u; }
        return 0;
    }
    if (!rt_count) rt_count = 1;
    if (rt_count > RSX_BE_MAX_COLOR_TARGETS) rt_count = RSX_BE_MAX_COLOR_TARGETS;
    u32 slot = VK_ENG_MAX_PIPE;
    for (u32 i = 0; i < VK_ENG_MAX_PIPE; i++) if (!s_epipe[i].used) { slot = i; break; }
    if (slot == VK_ENG_MAX_PIPE) {
        if (!(s_e2.warned & 128u)) {
            VK_LOG("engine: pipeline table full (%u), draws will drop\n", (unsigned)VK_ENG_MAX_PIPE);
            s_e2.warned |= 128u;
        }
        return 0;
    }
    vk_eng_pipe* P = &s_epipe[slot];
    memset(P, 0, sizeof *P);
    if (vk_eng_translate(vs_hlsl, RSX_SHADER_STAGE_VERTEX, &P->vs)) return 0;
    P->srgb_units = s_vk.srgb_views_ok ? vk_srgb_program_units(ps_hlsl) : 0u;   /* mnc */
    char* const by_view = P->srgb_units ? vk_srgb_program(ps_hlsl, P->srgb_units) : NULL;
    if (!by_view) P->srgb_units = 0;
    P->others = 1;
    const int failed = vk_eng_translate(by_view ? by_view : ps_hlsl, RSX_SHADER_STAGE_FRAGMENT, &P->fs);
    free(by_view);
    if (failed) {
        pvkDestroyShaderModule(s_vk.device, P->vs, NULL); memset(P, 0, sizeof *P); return 0;
    }
    P->rs = *rs;
    P->nslots = layout->count;
    P->stride = vertex_stride;
    P->rt_count = rt_count;
    P->rt_fmt = cf;
    P->cube_mask = vk_eng_cube_units(ps_hlsl);
    if (s_scene.width) {   /* mnc */
        char first[24], last[24];
        snprintf(first, sizeof first, "vp_c[%u]", s_scene.screen_register);
        snprintf(last, sizeof last, "vp_c[%u]", s_scene.screen_register + 3u);
        P->camera = strstr(vs_hlsl, first) && strstr(vs_hlsl, last);
        P->lift = vk_up_lift(vs_hlsl);
    }
    P->used = 1;
    return slot + 1u;
}

static void vk_eng_pipeline_release(void* user, u32 pipeline)
{
    (void)user;
    vk_eng_flush();
    if (!pipeline || pipeline > VK_ENG_MAX_PIPE || !s_epipe[pipeline - 1].used) return;
    vk_eng_pipe* P = &s_epipe[pipeline - 1];
    for (u32 t = 0; t < VK_ENG_TOPOLOGIES; t++) {
        if (P->variant[t]) pvkDestroyPipeline(s_vk.device, P->variant[t], NULL);
        for (u32 i = 0; i < P->others; i++)   /* mnc */
            if (P->other[i].variant[t]) pvkDestroyPipeline(s_vk.device, P->other[i].variant[t], NULL);
    }
    if (P->vs) pvkDestroyShaderModule(s_vk.device, P->vs, NULL);
    if (P->fs) pvkDestroyShaderModule(s_vk.device, P->fs, NULL);
    memset(P, 0, sizeof *P);
    if (s_e2.pipeline == pipeline) s_e2.pipeline = 0;
}

/* mnc: `srgb`: the units that are read through an sRGB view, some of P->srgb_units (vk_eng_srgb_units) */
static VkPipeline vk_eng_variant(vk_eng_pipe* P, u32 topo_idx, u32 srgb)
{
    static const VkPrimitiveTopology topo[VK_ENG_TOPOLOGIES] = {
        VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
        VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
        VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP };
    VkPipeline* made = &P->variant[topo_idx];
    if (srgb != P->srgb_units) {   /* mnc */
        u32 i = 0;
        while (i < P->others && P->other[i].units != srgb) i++;
        if (i == P->others) P->other[P->others++].units = srgb;   /* vk_eng_srgb_units has seen to the room */
        made = &P->other[i].variant[topo_idx];
    }
    if (*made) return *made;
    VkRenderPass rp = vk_eng_render_pass(P->rt_fmt, P->rt_count);
    if (!rp || P->nslots > VK_GUEST_ATTRS) return VK_NULL_HANDLE;
    const VkPipelineLayout layout = P->cube_mask ? vk_eng_split_layout() : s_g.pipe_layout;
    if (!layout) return VK_NULL_HANDLE;
    const rsx_be_render_state* rs = &P->rs;

    VkPipelineShaderStageCreateInfo st[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = P->vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = P->fs, .pName = "main" } };
    const VkSpecializationMapEntry unit_bits = { VK_SRGB_UNITS_CONSTANT, 0, sizeof srgb };   /* mnc */
    const VkSpecializationInfo constants = { 1, &unit_bits, sizeof srgb, &srgb };
    if (P->srgb_units) st[1].pSpecializationInfo = &constants;
    VkVertexInputBindingDescription vb = { 0, P->stride, VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va[VK_GUEST_ATTRS];
    for (u32 s = 0; s < P->nslots; s++)
        va[s] = (VkVertexInputAttributeDescription){ s, 0, VK_FORMAT_R32G32B32A32_SFLOAT, s * 16u };
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &vb,
        .vertexAttributeDescriptionCount = P->nslots, .pVertexAttributeDescriptions = va };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = topo[topo_idx] };
    VkPipelineViewportStateCreateInfo vps = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .scissorCount = 1 };
    /* CULL_FACE FRONT 0x0404 / BACK 0x0405 / FRONT_AND_BACK 0x0408 (front, as
     * in D3D12 and Metal); FRONT_FACE CCW 0x0901 maps directly: both APIs
     * judge winding on screen, and the Y flip in the vertex stage makes this
     * screen the same one D3D's viewport produces. */
    VkPipelineRasterizationStateCreateInfo ras = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .depthClampEnable = (rs->depth_clamp && s_vk.depth_clamp_ok) ? VK_TRUE : VK_FALSE,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = !rs->cull_enable ? VK_CULL_MODE_NONE
                  : (rs->cull_face == 0x0404u || rs->cull_face == 0x0408u) ? VK_CULL_MODE_FRONT_BIT
                                                                           : VK_CULL_MODE_BACK_BIT,
        .frontFace = (rs->front_face == 0x0901u) ? VK_FRONT_FACE_COUNTER_CLOCKWISE
                                                 : VK_FRONT_FACE_CLOCKWISE,
        .depthBiasEnable = VK_TRUE,   /* the values are dynamic (vk_eng_set_depth_bias) */
        .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkStencilOpState front = vk_gcm_stencil_face(rs->s_func, rs->s_fail, rs->s_zfail, rs->s_zpass,
                                                 rs->s_func_mask, rs->s_write_mask);
    VkStencilOpState back = rs->stencil_two_sided
        ? vk_gcm_stencil_face(rs->bs_func, rs->bs_fail, rs->bs_zfail, rs->bs_zpass,
                              rs->s_func_mask, rs->s_write_mask)
        : front;
    VkPipelineDepthStencilStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = rs->depth_test ? VK_TRUE : VK_FALSE,
        .depthWriteEnable = (rs->depth_test && rs->depth_write) ? VK_TRUE : VK_FALSE,
        .depthCompareOp = vk_gcm_compare(rs->depth_func),
        .stencilTestEnable = rs->stencil_enable ? VK_TRUE : VK_FALSE,
        .front = front, .back = back,
        /* The bounds themselves are dynamic (vk_eng_set_depth_bounds). */
        .depthBoundsTestEnable = (rs->depth_bounds_test && s_vk.depth_bounds_ok) ? VK_TRUE : VK_FALSE,
        .minDepthBounds = 0.0f, .maxDepthBounds = 1.0f };
    if (rs->depth_bounds_test && !s_vk.depth_bounds_ok && !(s_e2.warned & 64u)) {
        VK_LOG("engine: the device has no depthBounds; the depth bounds test is ignored\n");
        s_e2.warned |= 64u;
    }
    /* nv40 COLOR_MASK: B [0:7], G [8:15], R [16:23], A [24:31], any bit set.
     * Target A takes COLOR_MASK and BLEND_ENABLE; targets B..D their own
     * nibble of COLOR_MASK_MRT (A,R,G,B at bits 0..3) and bit of
     * BLEND_ENABLE_MRT, the hardware rule the Metal backend follows. With A's
     * state on every target, a light pass that adds into A with B and C
     * masked off added every light into the G-buffer, and a material pass
     * that writes B and C's alpha with A's alpha masked left them stale.
     * PS3RECOMP_VK_MRT_MASK takes the same values as PS3RECOMP_METAL_MRT_MASK:
     * 1 (default) the hardware rule; 0 target A's state everywhere, the old
     * behaviour; 2 only a target masked off entirely is off, with per-target
     * blend. A device without independentBlend keeps A's state everywhere. */
    VkColorComponentFlags wm = 0;
    if ((rs->color_mask >> 16) & 0xFFu) wm |= VK_COLOR_COMPONENT_R_BIT;
    if ((rs->color_mask >>  8) & 0xFFu) wm |= VK_COLOR_COMPONENT_G_BIT;
    if ((rs->color_mask >>  0) & 0xFFu) wm |= VK_COLOR_COMPONENT_B_BIT;
    if ((rs->color_mask >> 24) & 0xFFu) wm |= VK_COLOR_COMPONENT_A_BIT;
    static int mrt_mode = -1;
    if (mrt_mode < 0) { const char* e = getenv("PS3RECOMP_VK_MRT_MASK"); mrt_mode = e ? atoi(e) : 1; }
    VkPipelineColorBlendAttachmentState cba[RSX_BE_MAX_COLOR_TARGETS];
    /* A device without blending on a float target draws it unblended; that is
     * reported once, never silently. */
    const int blendable = vk_eng_rt_blendable(P->rt_fmt);
    for (u32 r = 0; r < P->rt_count; r++) {
        VkColorComponentFlags twm = wm;
        int tblend = rs->blend_enable != 0;
        if (r > 0 && mrt_mode != 0 && s_vk.indep_blend_ok) {
            const u32 nib = (rs->color_mask_mrt >> (r * 4u)) & 0xFu;
            if (mrt_mode == 1 || nib == 0) {
                twm = 0;
                if (nib & 1u) twm |= VK_COLOR_COMPONENT_A_BIT;
                if (nib & 2u) twm |= VK_COLOR_COMPONENT_R_BIT;
                if (nib & 4u) twm |= VK_COLOR_COMPONENT_G_BIT;
                if (nib & 8u) twm |= VK_COLOR_COMPONENT_B_BIT;
            }
            tblend = (rs->blend_mrt >> r) & 1u;
        }
        if (tblend && !blendable) {
            tblend = 0;
            if (!(s_e2.warned & 256u)) {
                VK_LOG("engine: blending unsupported for colour format %d on this device; drawing unblended\n",
                       (int)P->rt_fmt);
                s_e2.warned |= 256u;
            }
        }
        cba[r] = (VkPipelineColorBlendAttachmentState){
            .blendEnable = tblend ? VK_TRUE : VK_FALSE,
            .srcColorBlendFactor = vk_gcm_blend_factor(rs->sf_rgb),
            .dstColorBlendFactor = vk_gcm_blend_factor(rs->df_rgb),
            .colorBlendOp = vk_gcm_blend_op(rs->eq_rgb),
            .srcAlphaBlendFactor = vk_gcm_blend_factor(rs->sf_a),
            .dstAlphaBlendFactor = vk_gcm_blend_factor(rs->df_a),
            .alphaBlendOp = vk_gcm_blend_op(rs->eq_a),
            .colorWriteMask = twm };
    }
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = P->rt_count, .pAttachments = cba };
    VkDynamicState dyn[6] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
                              VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_DEPTH_BIAS,
                              VK_DYNAMIC_STATE_BLEND_CONSTANTS,
                              VK_DYNAMIC_STATE_DEPTH_BOUNDS };
    VkPipelineDynamicStateCreateInfo dy = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = s_vk.depth_bounds_ok ? 6u : 5u, .pDynamicStates = dyn };
    VkGraphicsPipelineCreateInfo gci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vps, .pRasterizationState = &ras, .pMultisampleState = &ms,
        .pDepthStencilState = &ds, .pColorBlendState = &cb, .pDynamicState = &dy,
        .layout = layout, .renderPass = rp, .subpass = 0 };
    if (pvkCreateGraphicsPipelines(s_vk.device, VK_NULL_HANDLE, 1, &gci, NULL, made) != VK_SUCCESS) {
        VK_LOG("engine: vkCreateGraphicsPipelines failed\n");
        *made = VK_NULL_HANDLE;
    }
    return *made;
}

/* mnc: rsx_draw_backend.pipeline_prepare */
static void vk_eng_pipeline_prepare(void* user, u32 pipeline, rsx_topology topology)
{
    (void)user;
    if (!pipeline || pipeline > VK_ENG_MAX_PIPE || !s_epipe[pipeline - 1].used ||
        (u32)topology - 1u >= VK_ENG_TOPOLOGIES) return;
    vk_eng_variant(&s_epipe[pipeline - 1], (u32)topology - 1u, s_epipe[pipeline - 1].srgb_units);
}

static void vk_eng_bind_pipeline(void* user, u32 pipeline) { (void)user; s_e2.pipeline = pipeline; }

static void vk_eng2_shutdown(void* user)
{
    for (u32 i = 1; i <= VK_ENG_MAX_PIPE; i++) vk_eng_pipeline_release(user, i);
    vk_eng_drop_framebuffers();
    for (u32 f = 0; f < VK_ENG_RT_FORMATS; f++)
        for (u32 n = 0; n <= RSX_BE_MAX_COLOR_TARGETS; n++)
            if (s_e2.rp[f][n]) pvkDestroyRenderPass(s_vk.device, s_e2.rp[f][n], NULL);
    vk_destroy_image(&s_e2.scratch_depth);
    vk_destroy_buffer(&s_e2.indices);
    if (s_e2.split_pipe_layout) pvkDestroyPipelineLayout(s_vk.device, s_e2.split_pipe_layout, NULL);
    if (s_e2.split_pool)        pvkDestroyDescriptorPool(s_vk.device, s_e2.split_pool, NULL);
    if (s_e2.split_layout)      pvkDestroyDescriptorSetLayout(s_vk.device, s_e2.split_layout, NULL);
    free(s_e2.ucpu);
    memset(&s_e2, 0, sizeof s_e2);
    vk_eng_drop_samplers();
}

/* Constants are kept in ordinary memory laid out like the shared UBO (vertex
 * at 0, pixel at ps_off) and copied to the GPU per draw: into the draw's ring
 * slice when batched, into the shared UBO otherwise (every such draw is waited
 * on, so overwriting it is safe). Writing them straight into the UBO meant a
 * batched draw read them back out of it, and that memory is host-coherent,
 * i.e. write-combined and uncached on most drivers. */
static u8* vk_eng_ucpu(void)
{
    if (!s_e2.ucpu && s_g.ubo.size) s_e2.ucpu = (u8*)calloc(1, (size_t)s_g.ubo.size);
    return s_e2.ucpu;
}
/* mnc: where the rows after the 512 transform constants start in the vertex block */
#define VK_VS_TAIL_AT (RSX_MAX_VERTEX_CONSTANTS * 16u)

/* mnc: `runs` of the 512 transform constants and the rows after them, from one block laid
 * out like the vertex uniform block to another, `bytes` long (more than VK_VS_TAIL_AT) */
static void vk_eng_copy_vs_runs(u8* dst, const u8* src, u32 bytes,
                                const rsx_be_constant_run* runs, u32 run_count)
{
    for (u32 i = 0; i < run_count; i++)
        memcpy(dst + runs[i].first * 16u, src + runs[i].first * 16u, runs[i].count * 16u);
    memcpy(dst + VK_VS_TAIL_AT, src + VK_VS_TAIL_AT, bytes - VK_VS_TAIL_AT);
}

/* mnc: bind_vs_constants (`runs` NULL: the whole block) and bind_vs_constants_runs.
 * `runs` are the rows of the 512 transform constants the bound pipeline's vertex program
 * can read. Only those and the rows after the constants are taken into the block kept
 * here, and vk_eng_copy_vs_constants copies the same pieces into a draw's slice. The
 * other rows keep whatever an earlier draw left in them: no instruction of the program
 * names them. Runs that do not lie inside the 512 rows make it the whole block. */
static void vk_eng_take_vs_constants(const void* data, u32 bytes,
                                     const rsx_be_constant_run* runs, u32 run_count)
{
    if (!s_g.on || !data || !vk_eng_ucpu()) { s_e2.vs_bytes = 0; return; }
    vk_up_take_constants(data, bytes);
    /* The engine's block ends in the Metal translator's vp_pointsize row (one
     * float4), which this backend's shaders do not declare
     * (RSX_POINT_SIZE_BUILTIN is not defined for them): never read, so it is
     * dropped here. A block longer than that is still reported below. */
    if (bytes > VK_VPCONST_BYTES) {
        if (bytes > VK_VPCONST_BYTES + 16u && !(s_e2.warned & 2u)) {
            VK_LOG("engine: VS constants truncated\n");
            s_e2.warned |= 2u;
        }
        bytes = VK_VPCONST_BYTES;
    }
    const u32 cap = (u32)s_g.ps_off;
    if (bytes > cap) { bytes = cap; if (!(s_e2.warned & 2u)) { VK_LOG("engine: VS constants truncated\n"); s_e2.warned |= 2u; } }
    int whole = !runs || run_count > RSX_BE_MAX_CONSTANT_RUNS || bytes <= VK_VS_TAIL_AT;
    for (u32 i = 0; !whole && i < run_count; i++)
        whole = (u32)runs[i].first + runs[i].count > RSX_MAX_VERTEX_CONSTANTS;
    if (whole) {
        memcpy(s_e2.ucpu, data, bytes);
    } else {
        vk_eng_copy_vs_runs(s_e2.ucpu, (const u8*)data, bytes, runs, run_count);
        memcpy(s_e2.vs_runs, runs, run_count * sizeof runs[0]);
        s_e2.vs_run_count = run_count;
    }
    s_e2.vs_whole = whole;
    s_e2.vs_bytes = bytes;
}
static void vk_eng_bind_vs_constants(void* user, const void* data, u32 bytes)
{
    (void)user;
    vk_eng_take_vs_constants(data, bytes, NULL, 0);
}
static void vk_eng_bind_vs_constants_runs(void* user, const void* data, u32 bytes,
                                          const rsx_be_constant_run* runs, u32 run_count)
{
    (void)user;
    vk_eng_take_vs_constants(data, bytes, runs, run_count);
}
/* mnc: the bound vertex constants into `dst`, `vsb` bytes of a mapped uniform buffer: the
 * whole block, or the pieces vk_eng_take_vs_constants took. A draw's slice is `vsb` bytes
 * either way; what is not written is not read. */
static void vk_eng_copy_vs_constants(u8* dst, u32 vsb)
{
    if (s_e2.vs_whole || vsb <= VK_VS_TAIL_AT)
        memcpy(dst, s_e2.ucpu, vsb);
    else
        vk_eng_copy_vs_runs(dst, s_e2.ucpu, vsb, s_e2.vs_runs, s_e2.vs_run_count);
}
static void vk_eng_bind_ps_constants(void* user, const void* data, u32 bytes)
{
    (void)user;
    if (!s_g.on || !data || !vk_eng_ucpu()) { s_e2.ps_bytes = 0; return; }
    const u32 cap = (u32)(s_g.ubo.size - s_g.ps_off);
    if (bytes > cap) { bytes = cap; if (!(s_e2.warned & 4u)) { VK_LOG("engine: PS constants truncated\n"); s_e2.warned |= 4u; } }
    memcpy(s_e2.ucpu + s_g.ps_off, data, bytes);
    s_e2.ps_bytes = bytes;
}
static void vk_eng_bind_textures(void* user, const u32* textures,
                                 const rsx_be_sampler_desc* samplers, u32 mask)
{
    (void)user;
    for (u32 u = 0; u < RSX_BE_MAX_TEXTURES; u++) {
        const int on = (mask >> u) & 1u;
        s_e2.tex[u] = on ? textures[u] : 0;
        if (on && samplers) s_e2.samp[u] = samplers[u];
    }
    s_e2.tex_mask = mask;
}
/* mnc: vertex textures, which this backend used to drop with a warning. The
 * vertex decompiler declares unit N as rsx_vtexN : register(t16+N), binding
 * RSX_SPIRV_TEXTURE_BINDING + 16 + N, and its sampler as register(sN), which
 * vk_eng_translate moves to s16+N so it cannot alias fragment sampler N in the
 * shared sampler array: binding RSX_SPIRV_SAMPLER_BINDING + 16 + N. Midnight
 * Club LA's car paint vertex shader reads a per-car map on unit 0 that sets how
 * much of the scrape layer shows; read as the dummy, every car was streaked. */
static void vk_eng_bind_vertex_textures(void* user, const u32* textures,
                                        const rsx_be_sampler_desc* samplers, u32 mask)
{
    (void)user;
    for (u32 u = 0; u < VK_ENG_VTEX; u++) {
        const int on = (mask >> u) & 1u;
        s_e2.vtex[u] = on && textures ? textures[u] : 0;
        if (on && samplers) {
            s_e2.vsamp[u] = samplers[u];
            /* The RSX vertex fetch unit does not filter. */
            s_e2.vsamp[u].min_linear = s_e2.vsamp[u].mag_linear = s_e2.vsamp[u].mip_linear = 0;
            s_e2.vsamp[u].mip_present = 0;
        }
    }
    s_e2.vtex_mask = mask & ((1u << VK_ENG_VTEX) - 1u);
}
static void vk_eng_set_viewport(void* user, float x, float y, float w, float h)
{
    (void)user;
    s_e2.vp[0] = x; s_e2.vp[1] = y; s_e2.vp[2] = w; s_e2.vp[3] = h; s_e2.have_vp = 1;
}
static void vk_eng_set_scissor(void* user, u32 x, u32 y, u32 w, u32 h)
{
    (void)user;
    s_e2.sc[0] = x; s_e2.sc[1] = y; s_e2.sc[2] = w; s_e2.sc[3] = h; s_e2.have_sc = 1;
}
static void vk_eng_set_stencil_ref(void* user, u32 ref) { (void)user; s_e2.stencil_ref = ref; }
static void vk_eng_set_blend_color(void* user, const float rgba[4])
{
    (void)user;
    memcpy(s_e2.blend_color, rgba, sizeof s_e2.blend_color);
}

/* Vulkan wants the bounds inside [0, 1] without VK_EXT_depth_range_unrestricted;
 * a NaN clamps to the open end so a garbage register cannot reject a draw. */
static float vk_depth_bound(float v, float open)
{
    if (!(v == v)) return open;
    return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v;
}

static void vk_eng_set_depth_bounds(void* user, float min, float max)
{
    (void)user;
    s_e2.depth_bounds[0] = vk_depth_bound(min, 0.0f);
    s_e2.depth_bounds[1] = vk_depth_bound(max, 1.0f);
}

/* Polygon offset. glPolygonOffset's units are steps of the guest depth buffer,
 * 2^-16 for Z16 and 2^-24 for Z24S8. On the D32F targets a Vulkan unit is
 * 2^(e-23) for a primitive whose largest depth has exponent e: 2^-24 over
 * [0.5, 1), where nearly all of a perspective scene's depth sits, so Z24 units
 * carry over as they are and a Z16 unit is 256 of them. */
static void vk_eng_set_depth_bias(void* user, float slope, float units, u32 depth_bits)
{
    (void)user;
    s_e2.depth_bias[0] = depth_bits == 16u ? units * 256.0f : units;
    s_e2.depth_bias[1] = slope;
}

static VkFramebuffer vk_eng_framebuffer(VkRenderPass rp, const u32* rt, u32 n, VkImageView dview,
                                        u32 dkey, u32 w, u32 h)
{
    u32 key[RSX_BE_MAX_COLOR_TARGETS + 1] = { 0 };
    for (u32 i = 0; i < n; i++) key[i] = rt[i];
    key[RSX_BE_MAX_COLOR_TARGETS] = dkey;
    /* mnc: most often the draw before had the same */
    static u32 last;
    if (g_vk_few_framebuffers && s_e2.fb_count > VK_ENG_FB_FEW) vk_eng_drop_framebuffers();   /* kept while it was on */
    if (last < s_e2.fb_count && !memcmp(s_e2.fb[last].key, key, sizeof key)) return s_e2.fb[last].fb;
    u64 mixed = 0;
    for (u32 i = 0; i <= RSX_BE_MAX_COLOR_TARGETS; i++) mixed = (mixed ^ key[i]) * 0x9E3779B97F4A7C15ull, mixed ^= mixed >> 29;
    u32 at = (u32)(mixed >> 32) & (VK_ENG_FB_SLOTS - 1u);
    for (; s_efb_at[at]; at = (at + 1u) & (VK_ENG_FB_SLOTS - 1u)) {
        const u32 place = s_efb_at[at] - 1u;
        if (!memcmp(s_e2.fb[place].key, key, sizeof key)) { last = place; return s_e2.fb[place].fb; }
    }
    if (s_e2.fb_count >= (g_vk_few_framebuffers ? VK_ENG_FB_FEW : VK_ENG_FB_CACHE)) {
        vk_eng_drop_framebuffers();
        at = (u32)(mixed >> 32) & (VK_ENG_FB_SLOTS - 1u);
    }
    VkImageView views[RSX_BE_MAX_COLOR_TARGETS + 1];
    for (u32 i = 0; i < n; i++) views[i] = s_eobj[rt[i]].im.view;
    views[n] = dview;
    VkFramebufferCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                    .renderPass = rp, .attachmentCount = n + 1, .pAttachments = views,
                                    .width = w, .height = h, .layers = 1 };
    VkFramebuffer fb = VK_NULL_HANDLE;
    if (pvkCreateFramebuffer(s_vk.device, &fci, NULL, &fb) != VK_SUCCESS) return VK_NULL_HANDLE;
    memcpy(s_e2.fb[s_e2.fb_count].key, key, sizeof key);
    s_e2.fb[s_e2.fb_count++].fb = fb;
    s_efb_at[at] = (u16)s_e2.fb_count;
    return fb;
}

/* Depth when the draw names no zeta: one scratch image, grown as needed and
 * cleared to the far plane when (re)created. Key 0xFFFFFFFF in the cache. */
static VkImageView vk_eng_scratch_depth(u32 w, u32 h)
{
    vk_rp_close();   /* mnc: end a merged render pass first (vk_eng_draw) */
    if (s_e2.scratch_depth.view && s_e2.scratch_w >= w && s_e2.scratch_h >= h)
        return s_e2.scratch_depth.view;
    vk_eng_drop_framebuffers();
    vk_destroy_image(&s_e2.scratch_depth);
    if (vk_create_image(&s_e2.scratch_depth, s_vk.depth_format, w, h,
                        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                        s_vk.depth_aspect) || vk_begin())
        return VK_NULL_HANDLE;
    vk_barrier_image(s_e2.scratch_depth.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_UNDEFINED);
    VkClearDepthStencilValue far_plane = { 1.0f, 0 };
    VkImageSubresourceRange r = { s_vk.depth_aspect, 0, 1, 0, 1 };
    pvkCmdClearDepthStencilImage(s_vk.cmd, s_e2.scratch_depth.img, VK_IMAGE_LAYOUT_GENERAL, &far_plane, 1, &r);
    if (vk_submit_and_wait()) return VK_NULL_HANDLE;
    s_e2.scratch_w = w; s_e2.scratch_h = h;
    return s_e2.scratch_depth.view;
}

/* mnc: the render pass for a depth target alone, kept where the one for no colour attachments would be. */
static VkRenderPass vk_eng_depth_pass(void)
{
    if (s_e2.rp[0][0]) return s_e2.rp[0][0];
    const VkAttachmentDescription att = {
        .format = s_vk.depth_format, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE,
        .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL };
    const VkAttachmentReference dref = { 0, VK_IMAGE_LAYOUT_GENERAL };
    const VkSubpassDescription sub = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                       .pDepthStencilAttachment = &dref };
    const VkRenderPassCreateInfo rci = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                         .attachmentCount = 1, .pAttachments = &att,
                                         .subpassCount = 1, .pSubpasses = &sub };
    if (pvkCreateRenderPass(s_vk.device, &rci, NULL, &s_e2.rp[0][0]) != VK_SUCCESS)
        s_e2.rp[0][0] = VK_NULL_HANDLE;
    return s_e2.rp[0][0];
}

/* mnc: clears a rectangle (x, y, w, h, in the title's pixels) of target `o`, the one attachment `what` names, in
 * a render pass of its own: vkCmdClear*Image only clears whole images. `full` is the size of the framebuffer. */
static void vk_eng_clear_part(vk_eng_obj* o, VkRenderPass rp, VkFramebuffer fb, VkExtent2D full,
                              const VkClearAttachment* what, const u32 rect[4])
{
    const u32 x0 = vk_px_w(o, rect[0]), y0 = vk_px_h(o, rect[1]);
    u32 x1 = vk_px_w(o, rect[0] + rect[2]), y1 = vk_px_h(o, rect[1] + rect[3]);
    if (x1 > full.width) x1 = full.width;
    if (y1 > full.height) y1 = full.height;
    if (!rp || !fb || x0 >= x1 || y0 >= y1) return;
    const int batched = vk_eb_active();
    if (batched ? (!s_eb_pending && vk_begin()) : vk_begin()) return;
    vk_cmd_after_everything(s_vk.cmd);
    vk_gt_mark("clear part", x1 - x0, y1 - y0);
    const VkRect2D area = { { (int32_t)x0, (int32_t)y0 }, { x1 - x0, y1 - y0 } };
    const VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                        .renderPass = rp, .framebuffer = fb, .renderArea = area };
    const VkClearRect cleared = { area, 0, 1 };
    pvkCmdBeginRenderPass(s_vk.cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    pvkCmdClearAttachments(s_vk.cmd, 1, what, 1, &cleared);
    pvkCmdEndRenderPass(s_vk.cmd);
    if (batched) vk_eb_recorded();
    else vk_submit_and_wait();
}

/* mnc: rsx_draw_backend.clear_color_rect */
static void vk_eng_clear_color_rect(void* user, u32 surface, const float rgba[4], u32 x, u32 y, u32 w, u32 h)
{
    vk_rp_close();
    (void)user;
    vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    if (!o) return;
    const VkExtent2D full = { vk_px_w(o, o->w), vk_px_h(o, o->h) };
    const VkImageView dview = vk_eng_scratch_depth(full.width, full.height);
    if (!dview) return;
    const VkRenderPass rp = vk_eng_render_pass(o->fmt, 1);
    const VkFramebuffer fb = rp ? vk_eng_framebuffer(rp, &surface, 1, dview, 0xFFFFFFFFu, full.width, full.height) : VK_NULL_HANDLE;
    VkClearAttachment what = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .colorAttachment = 0 };
    memcpy(what.clearValue.color.float32, rgba, sizeof what.clearValue.color.float32);
    vk_eng_clear_part(o, rp, fb, full, &what, (const u32[4]){ x, y, w, h });
}

/* mnc: rsx_draw_backend.clear_depth_stencil_rect */
static void vk_eng_clear_depth_stencil_rect(void* user, u32 depth, u32 flags, float depth_value, u8 stencil,
                                            u32 x, u32 y, u32 w, u32 h)
{
    vk_rp_close();
    (void)user;
    vk_eng_obj* o = vk_eng_get(depth, VK_ENG_DEPTH);
    VkImageAspectFlags aspect = 0;
    if (flags & RSX_BE_CLEAR_DEPTH) aspect |= VK_IMAGE_ASPECT_DEPTH_BIT;
    if (flags & RSX_BE_CLEAR_STENCIL) aspect |= s_vk.depth_aspect & VK_IMAGE_ASPECT_STENCIL_BIT;
    if (!o || !aspect) return;
    /* the image's size, whatever scale the last pass drew at: one framebuffer for each target */
    const VkExtent2D full = { vk_px_across(o->w, o->image_scale, o->image_pack ? o->image_pack : VK_PACK_ONE), vk_px(o->h, o->image_scale) };
    const VkRenderPass rp = vk_eng_depth_pass();
    const VkFramebuffer fb = rp ? vk_eng_framebuffer(rp, NULL, 0, o->im.view, depth, full.width, full.height) : VK_NULL_HANDLE;
    const VkClearAttachment what = { .aspectMask = aspect, .clearValue.depthStencil = { depth_value, stencil } };
    vk_eng_clear_part(o, rp, fb, full, &what, (const u32[4]){ x, y, w, h });
}

static int vk_eng_ensure_indices(VkDeviceSize bytes)
{
    if (s_e2.indices.buf && s_e2.indices.size >= bytes) return 0;
    VkDeviceSize size = s_e2.indices.size ? s_e2.indices.size : 64 * 1024;
    while (size < bytes) size *= 2;
    vk_destroy_buffer(&s_e2.indices);
    if (vk_create_host_buffer(&s_e2.indices, size, VK_BUFFER_USAGE_INDEX_BUFFER_BIT)) return -1;
    return s_e2.indices.coherent ? 0 : -1;
}

/* rsx_be_sampler_desc is the registers decoded the D3D12 way; the wrap codes
 * stay the guest's 1..8, which vk_gcm_wrap already translates. */
/* mnc: its place in s_esamp, or VK_ENG_SAMP_NONE for the plain sampler (the cache is full) */
#define VK_ENG_SAMP_NONE 0xFFu
/* mnc: 1 while draws of an upscaled scene take their samplers: those choose the levels of a texture that the
 * whole picture would show, not the scene's fewer pixels (rsx_vk_upscale.h) */
static u32 s_scene_samplers;
static float s_scene_lod_bias;
static u32 vk_eng_sampler_index(const rsx_be_sampler_desc* d)
{
    u32 lo, hi;
    memcpy(&lo, &d->min_lod, 4); memcpy(&hi, &d->max_lod, 4);
    const u64 key = (u64)d->min_linear | ((u64)d->mag_linear << 1) | ((u64)d->mip_linear << 2)
                  | ((u64)d->mip_present << 3) | ((u64)(d->wrap_s & 0xF) << 4)
                  | ((u64)(d->wrap_t & 0xF) << 8) | ((u64)(d->wrap_r & 0xF) << 12)
                  | ((u64)(lo >> 16) << 16) | ((u64)(hi >> 16) << 32)
                  | ((u64)(d->border & 3u) << 48)    /* mnc: the border colour class is part of the sampler */
                  | ((u64)s_scene_samplers << 50);   /* mnc */
    u32 at = (u32)((key * 0x9E3779B97F4A7C15ull) >> 54);   /* the top bits, for VK_ENG_SAMP_SLOTS */
    for (; s_esamp_at[at]; at = (at + 1u) & (VK_ENG_SAMP_SLOTS - 1u))
        if (s_esamp[s_esamp_at[at] - 1u].key == key) return s_esamp_at[at] - 1u;
    if (s_esamp_count >= VK_ENG_SAMP_CACHE) {
        static int said;
        if (!said) { said = 1; VK_LOG("more than %u samplers: some textures are drawn unfiltered\n", VK_ENG_SAMP_CACHE); }
        return VK_ENG_SAMP_NONE;
    }
    float min_lod = d->min_lod, max_lod = d->mip_present ? d->max_lod : d->min_lod;
    if (max_lod < min_lod) max_lod = min_lod;
    VkSamplerCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = d->mag_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .minFilter = d->min_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .mipmapMode = d->mip_linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = vk_gcm_wrap(d->wrap_s), .addressModeV = vk_gcm_wrap(d->wrap_t),
        .addressModeW = vk_gcm_wrap(d->wrap_r),
        .minLod = min_lod, .maxLod = max_lod,
        .mipLodBias = s_scene_samplers ? s_scene_lod_bias : 0.0f,   /* mnc */
        /* mnc: only where the title filters between texels anyway and the texture has smaller levels */
        .anisotropyEnable = s_vk.anisotropy > 1u && d->min_linear && d->mag_linear && max_lod > min_lod,
        .maxAnisotropy = (float)s_vk.anisotropy,
        .borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK };
    /* mnc: honour SET_TEXTURE_BORDER_COLOR (the engine's border class) for the BORDER
     * wrap instead of always transparent black. Midnight Club LA blurs its player-car
     * shadow mask with BORDER and a white border: read as black, every tap past the
     * mask's edge darkened it, and the edge texels smeared a dark box around the car. */
    switch (d->border) {
    case 1: sci.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK; break;
    case 2: sci.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE; break;
    case 3:   /* not expressible: the nearest edge texel, as the class promises */
        if (sci.addressModeU == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER) sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        if (sci.addressModeV == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER) sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        if (sci.addressModeW == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER) sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        break;
    default: break;
    }
    VkSampler smp;
    if (pvkCreateSampler(s_vk.device, &sci, NULL, &smp) != VK_SUCCESS) return VK_ENG_SAMP_NONE;
    s_esamp[s_esamp_count].key = key;
    s_esamp[s_esamp_count].s = smp;
    s_esamp_at[at] = (u8)++s_esamp_count;
    return s_esamp_count - 1u;
}
static VkSampler vk_eng_sampler(const rsx_be_sampler_desc* d)
{
    const u32 at = vk_eng_sampler_index(d);
    return at == VK_ENG_SAMP_NONE ? s_vk.sampler : s_esamp[at].s;
}

/* The view a bound engine handle samples through: an uploaded texture, a
 * colour target (bound directly when surface_view was not asked), or a view.
 * A unit gets a view of its own kind only -- a cube for a TextureCube unit, a
 * 2D one otherwise -- and NULL for anything else, which then samples the
 * dummy of the unit's kind. */
static VkImageView vk_eng_sample_view(u32 handle, int want_cube)
{
    if (!handle || handle >= VK_ENG_MAX_OBJ) return VK_NULL_HANDLE;
    const vk_eng_obj* o = &s_eobj[handle];
    if (o->kind != VK_ENG_TEXTURE && o->kind != VK_ENG_COLOR && o->kind != VK_ENG_VIEW)
        return VK_NULL_HANDLE;
    return ((int)o->cube == want_cube) ? o->im.view : VK_NULL_HANDLE;
}

/* mnc: the view that reads a bound texture's texels as sRGB, made when the first draw wants it; NULL if it can have none:
 * other formats, or a crossbar that mixes alpha and colours. `o` is an object vk_eng_sample_view gives a view of. */
static VkImageView vk_eng_srgb_view(vk_eng_obj* o)
{
    if (o->im.srgb || o->no_srgb) return o->im.srgb;
    const VkFormat format = vk_srgb_format(o->fmt);
    const vk_eng_obj* const from = o->kind == VK_ENG_VIEW ? vk_eng_get(o->surface, VK_ENG_COLOR) : o;
    const VkComponentMapping plain = { VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A };
    const VkComponentMapping map = o->kind == VK_ENG_COLOR ? plain : vk_remap(o->remap, o->rsx_fmt);
    o->no_srgb = 1;
    if (!from || format == VK_FORMAT_UNDEFINED || !vk_srgb_crossbar(map)) return VK_NULL_HANDLE;
    /* an image the upscaler writes has a use that the sRGB format does not know */
    const VkImageViewUsageCreateInfo usage = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, .usage = VK_IMAGE_USAGE_SAMPLED_BIT };
    const VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .pNext = &usage, .image = from->im.img,
        .viewType = o->cube ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D, .format = format, .components = map,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, o->kind == VK_ENG_TEXTURE ? o->mips : 1u, 0, o->cube ? 6u : 1u },
    };
    if (pvkCreateImageView(s_vk.device, &vci, NULL, &o->im.srgb) != VK_SUCCESS) { o->im.srgb = VK_NULL_HANDLE; return VK_NULL_HANDLE; }
    o->im.srgb_serial = vk_next_view();
    o->no_srgb = 0;
    return o->im.srgb;
}

/* Set: the pixel programs decode gamma themselves, to compare while the game runs (SPURS_AB=srgb). */
volatile int g_vk_srgb_views_off;

/* mnc: the units of the draw's textures that are read through an sRGB view. A unit with nothing bound reads zeros either
 * way. Never more different sets than the pipeline has room for. */
static u32 vk_eng_srgb_units(const vk_eng_pipe* P)
{
    if (!P->srgb_units || g_vk_srgb_views_off) return 0;
    u32 units = P->srgb_units;
    for (u32 left = units & s_e2.tex_mask; left; left &= left - 1u) {
        const u32 u = (u32)__builtin_ctz(left);
        if (vk_eng_sample_view(s_e2.tex[u], (P->cube_mask >> u) & 1u) && !vk_eng_srgb_view(&s_eobj[s_e2.tex[u]])) units &= ~(1u << u);
    }
    if (units == P->srgb_units) return units;
    for (u32 i = 0; i < P->others; i++) if (P->other[i].units == units) return units;
    return P->others < VK_ENG_SRGB_SETS ? units : 0u;
}

/* What an engine draw samples on a unit with nothing bound: transparent
 * black (0,0,0,0), the Metal backend's placeholder, as a 1x1 2D texture and
 * a 1x1 cube, each made on first use. A material that reads a unit the title
 * never binds then adds nothing, as it does on Metal; the magenta "not bound"
 * colour it read before showed through as a pink cast. The fixed-function
 * path keeps its magenta s_vk.dummy. */
static const u8 s_eng_unbound_texel[4] = { 0x00, 0x00, 0x00, 0x00 };
static VkImageView vk_eng_dummy_cube_view(void)
{
    if (!vk_eng_get(s_e2.dummy_cube, VK_ENG_TEXTURE)) {
        s_e2.dummy_cube = vk_eng_texture_create(NULL, RSX_BE_FMT_R8G8B8A8, 1, 1, 1, 6,
                                                0xAAE4u, 0x85u);
        if (!s_e2.dummy_cube) return VK_NULL_HANDLE;
        for (u32 f = 0; f < 6; f++)
            vk_eng_texture_upload(NULL, s_e2.dummy_cube, f, 0, 1, 1, s_eng_unbound_texel, 4, 1);
        if (s_e2.dummy_2d) __atomic_store_n(&s_e2.dummies_made, 1, __ATOMIC_RELEASE);
    }
    return s_eobj[s_e2.dummy_cube].im.view;
}
static VkImageView vk_eng_dummy_2d_view(void)
{
    if (!vk_eng_get(s_e2.dummy_2d, VK_ENG_TEXTURE)) {
        s_e2.dummy_2d = vk_eng_texture_create(NULL, RSX_BE_FMT_R8G8B8A8, 1, 1, 1, 1,
                                              0xAAE4u, 0x85u);
        if (!s_e2.dummy_2d) return VK_NULL_HANDLE;
        vk_eng_texture_upload(NULL, s_e2.dummy_2d, 0, 0, 1, 1, s_eng_unbound_texel, 4, 1);
        if (s_e2.dummy_cube) __atomic_store_n(&s_e2.dummies_made, 1, __ATOMIC_RELEASE);
    }
    return s_eobj[s_e2.dummy_2d].im.view;
}

/* ---------------------------------------------------------------------------
 * Draw batching (VK_DRAW_BATCH=1)
 *
 * Every vk_eng_draw used to submit its own command buffer and wait on a
 * fence, because the vertex, index and uniform buffers and the descriptor set
 * are single objects rewritten per draw. In God of War: Ascension's first level
 * that was 54,759 draws in 20 s at ~168 us each: the FIFO walker spent 46% of
 * its time blocked on the GPU, the RSX ring drained one draw at a time and the
 * SPU geometry jobs waited for ring space. Batched, a draw takes slices of
 * three ring buffers and a descriptor set from a pool, records into the open
 * command buffer, and only s_eb_pending grows. vk_eng_flush() submits, waits
 * once, and resets the rings and the pool; vk_begin, every object destroy, the
 * present and the engine's own submit point call it first, so all other work
 * keeps seeing everything before it complete. Between batched draws a full
 * memory barrier keeps render-to-texture ordering without tracking.
 * VK_DRAW_BATCH_MAX (default 1000) caps the draws per submission.
 * -------------------------------------------------------------------------*/
/* mnc: smaller than they were, since there are more sets of them now. A batch of Midnight Club LA's took at most
 * 20, 2 and 9 MB of the first three in a race, and 6 MB of texels; a scene that loads fills the last one. */
#define VK_EB_VB_BYTES   (32u << 20)
#define VK_EB_IB_BYTES   (8u << 20)
#define VK_EB_UB_BYTES   (16u << 20)
#define VK_EB_SB_BYTES   (16u << 20)   /* texture upload staging */
#define VK_EB_MAX_SETS   1024u

static struct {
    int              on;            /* -1 undecided, 0 off, 1 on */
    u32              max_draws;
    vk_buffer        vb, ib, ub, sb;
    VkDeviceSize     vb_head, ib_head, ub_head, sb_head, ub_align;
    VkDescriptorPool pool;
    u32              sets;
    unsigned long long draws, flushes;
    unsigned long long copied;      /* mnc: draws whose vertices vk_eng_draw had to copy itself */
    unsigned long long sets_made, sets_found;   /* mnc: draws that needed a new kept set, and the others (vk_set_cached) */
} s_eb = { .on = -1 };

/* mnc: a descriptor pool for `max_sets` sets: one batch's (one for each, see vk_eng_flush_async),
 * or that of the sets that are kept (vk_set_cached). */
static int vk_eb_create_pool(VkDescriptorPool* out, u32 max_sets)
{
    VkDescriptorPoolSize ps[3] = {
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 2 * max_sets },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, (RSX_MAX_TEXTURES + VK_ENG_VTEX) * max_sets },
        { VK_DESCRIPTOR_TYPE_SAMPLER, (RSX_MAX_TEXTURES + VK_ENG_VTEX) * max_sets },
    };
    VkDescriptorPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                       .maxSets = max_sets, .poolSizeCount = 3, .pPoolSizes = ps };
    return pvkCreateDescriptorPool(s_vk.device, &pci, NULL, out) == VK_SUCCESS ? 0 : -1;
}

/* mnc: asynchronous batch flush.
 *
 * A full batch used to be submitted and waited for before the next draw was recorded, so the
 * GPU sat idle while the walker recorded and the walker sat idle while the GPU drew: in
 * Midnight Club's free roam that wait was about a tenth of the RSX thread's time. Nothing the
 * next batch records needs the previous one finished. The GPU executes submissions of one
 * queue in order, and the barriers each draw records order its memory after everything
 * before it, whichever command buffer that was in.
 *
 * What does need it is the host side: a batch's ring slices, descriptor sets and command
 * buffer must not be rewritten while it executes. So there are several sets of those (rings,
 * pool, command buffer, fence). The current one is s_vk.cmd, s_vk.fence and the members of
 * s_eb; the spares are here. vk_eng_flush_async submits the current set without waiting and
 * exchanges it for the spare submitted longest ago; before that it waits for the submission
 * VK_EB_RUNNING batches old, almost always done, and so for all before that one. (With a single spare the walker
 * of Midnight Club still waited 6% of the time: a batch takes the GPU as long as the CPU.)
 *
 * Every other path keeps what it had: "everything submitted before is complete". vk_eng_flush
 * waits for a batch in flight even when none is pending, and every waited submission
 * (vk_submit_and_wait) collects it, so object destroys, readbacks, uploads with their own
 * submission, the present and the engine's submit point all see an idle queue.
 * PS3RECOMP_VK_ASYNC_FLUSH=0 turns it off. */
typedef struct {
    int              in_flight;   /* submitted and not yet waited for */
    VkCommandBuffer  cmd;
    VkFence          fence;
    vk_buffer        vb, ib, ub, sb;
    VkDescriptorPool pool;
    VkCommandBuffer  fill;        /* s_fill's */
    u32              batch;       /* the batch (s_eb_batch) the rings were filled for */
    u32              read_by;     /* the last batch besides that one that reads them, or 0 */
} vk_eb_set;

static struct {
    int              on;          /* -1 undecided, 0 off, 1 on */
    u32              oldest;      /* the spare submitted longest ago, the next to be recorded into */
    vk_eb_set        spare[VK_EB_SPARES];
    unsigned long long flushes;
} s_eba = { .on = -1 };

static int vk_eb_on(void)
{
    if (s_eb.on >= 0) return s_eb.on;
    const char* e = getenv("VK_DRAW_BATCH");
    s_eb.on = 0;
    if (!e || *e != '1' || !s_g.on) return 0;
    const char* m = getenv("VK_DRAW_BATCH_MAX");
    s_eb.max_draws = m && atoi(m) > 0 ? (u32)atoi(m) : 1000u;   /* mnc: was 512. Midnight Club LA: 1000 up to 20% more frames, 2000 fewer again */
    if (s_eb.max_draws > VK_EB_MAX_SETS) s_eb.max_draws = VK_EB_MAX_SETS;
    VkPhysicalDeviceProperties p;
    pvkGetPhysicalDeviceProperties(s_vk.phys, &p);
    s_eb.ub_align = p.limits.minUniformBufferOffsetAlignment ? p.limits.minUniformBufferOffsetAlignment : 256;
    if (vk_create_host_buffer(&s_eb.vb, VK_EB_VB_BYTES, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT) || !s_eb.vb.coherent ||
        vk_create_host_buffer(&s_eb.ib, VK_EB_IB_BYTES, VK_BUFFER_USAGE_INDEX_BUFFER_BIT) || !s_eb.ib.coherent ||
        vk_create_host_buffer(&s_eb.ub, VK_EB_UB_BYTES, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) || !s_eb.ub.coherent ||
        vk_create_host_buffer(&s_eb.sb, VK_EB_SB_BYTES, VK_BUFFER_USAGE_TRANSFER_SRC_BIT) || !s_eb.sb.coherent ||
        vk_eb_create_pool(&s_eb.pool, VK_EB_MAX_SETS)) {
        VK_LOG("draw batching: no host-coherent ring memory, staying off\n");
        return 0;
    }
    VK_LOG("draw batching: on (up to %u draws per submission)\n", s_eb.max_draws);
    s_eb.on = 1;
    return 1;
}

/* mnc: rsx_draw_backend.readback_later: a small rectangle's copy is recorded into the open batch, and its
 * rows are handed over once that batch is known to be complete. They wait on the same lists as the released
 * textures: `list` is VK_RETIRED_PENDING until the batch is submitted. A ring, oldest first. */
#define VK_LATER_SLOTS 16u
#define VK_LATER_BYTES 16384u    /* of one slot */
#define VK_LATER_CONTEXT 64u
static struct {
    vk_buffer buf;
    u32 first, count;
    struct {
        u32 list;
        rsx_be_readback_done done;
        u8 context[VK_LATER_CONTEXT];
    } slot[VK_LATER_SLOTS];
} s_later;

/* The rings and the pool live until the engine shuts down; a later vk_eb_on
 * decides again. Also frees what a failed vk_eb_on had already created. */
static void vk_eb_release(void)
{
    vk_eng_flush();
    vk_mesh_release();   /* mnc */
    vk_destroy_buffer(&s_later.buf);   /* mnc: vk_eng_flush above has handed over what it held */
    vk_sets_release();   /* mnc */
    vk_destroy_buffer(&s_eb.vb);
    vk_destroy_buffer(&s_eb.ib);
    vk_destroy_buffer(&s_eb.ub);
    vk_destroy_buffer(&s_eb.sb);
    if (s_eb.pool) pvkDestroyDescriptorPool(s_vk.device, s_eb.pool, NULL);
    memset(&s_eb, 0, sizeof s_eb);
    s_eb.on = -1;
    /* mnc: the spare sets (vk_eng_flush_async); their command buffers and fences stay */
    for (u32 i = 0; i < VK_EB_SPARES; i++) {
        vk_eb_set* spare = &s_eba.spare[i];
        vk_destroy_buffer(&spare->vb);
        vk_destroy_buffer(&spare->ib);
        vk_destroy_buffer(&spare->ub);
        vk_destroy_buffer(&spare->sb);
        if (spare->pool) pvkDestroyDescriptorPool(s_vk.device, spare->pool, NULL);
        spare->pool = VK_NULL_HANDLE;
    }
    s_eba.on = -1;
}

static int vk_eb_active(void) { return s_eb.on == 1; }
static u32 vk_eb_max(void) { return s_eb.max_draws; }
static void vk_eb_recorded(void) { if (++s_eb_pending >= s_eb.max_draws) vk_eng_flush_async(); }

/* mnc: make the spare sets on first use. 0 leaves flushes synchronous. */
static int vk_eba_on(void)
{
    if (s_eba.on >= 0) return s_eba.on;
    if (!vk_eb_active()) return 0;             /* decided once batching is */
    s_eba.on = 0;
    const char* e = getenv("PS3RECOMP_VK_ASYNC_FLUSH");
    if (e && *e == '0') return 0;
    VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                        .commandPool = s_vk.pool,
                                        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                        .commandBufferCount = 1 };
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    /* The command buffer and the fence outlive a vk_eb_release (they go with the device). */
    for (u32 i = 0; i < VK_EB_SPARES; i++) {
        vk_eb_set* spare = &s_eba.spare[i];
        if ((!spare->cmd && pvkAllocateCommandBuffers(s_vk.device, &cai, &spare->cmd) != VK_SUCCESS) ||
            (!spare->fence && pvkCreateFence(s_vk.device, &fci, NULL, &spare->fence) != VK_SUCCESS) ||
            vk_create_host_buffer(&spare->vb, VK_EB_VB_BYTES, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT) || !spare->vb.coherent ||
            vk_create_host_buffer(&spare->ib, VK_EB_IB_BYTES, VK_BUFFER_USAGE_INDEX_BUFFER_BIT) || !spare->ib.coherent ||
            vk_create_host_buffer(&spare->ub, VK_EB_UB_BYTES, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) || !spare->ub.coherent ||
            vk_create_host_buffer(&spare->sb, VK_EB_SB_BYTES, VK_BUFFER_USAGE_TRANSFER_SRC_BIT) || !spare->sb.coherent ||
            vk_eb_create_pool(&spare->pool, VK_EB_MAX_SETS)) {
            VK_LOG("draw batching: no memory for more ring sets, flushes stay synchronous\n");
            return 0;
        }
    }
    VK_LOG("draw batching: asynchronous flush on\n");
    s_eba.on = 1;
    return 1;
}

/* mnc: textures the engine released, kept until no batch that may sample them is left.
 * VK_RETIRED_PENDING: released while a batch was being recorded, which may name them.
 * VK_RETIRED_SUBMITTED + i: the batch submitted from spare set i was the last that may name them.
 * vk_eng_flush_async moves the first list to one of the others along with the batch. */
#define VK_RETIRED_MAX 4096u   /* a new scene throws a thousand out of a full texture cache */
static struct { vk_image im[VK_RETIRED_MAX]; u32 n; } s_retired[VK_RETIRED_LISTS];

/* mnc: destroy what is on one list. Only once the batch it waits for is complete. */
static void vk_retired_free(u32 list)
{
    vk_later_finish(list);
    for (u32 i = 0; i < s_retired[list].n; i++) {
        const vk_image* im = &s_retired[list].im[i];
        if (im->view) pvkDestroyImageView(s_vk.device, im->view, NULL);
        if (im->srgb) pvkDestroyImageView(s_vk.device, im->srgb, NULL);   /* mnc: rsx_vk_texture_gamma.h */
        if (im->img)  pvkDestroyImage(s_vk.device, im->img, NULL);
        vk_image_memory_free(im);
    }
    s_retired[list].n = 0;
}

static void vk_later_submitted(u32 list)
{
    for (u32 i = 0; i < s_later.count; i++) {
        const u32 at = (s_later.first + i) % VK_LATER_SLOTS;
        if (s_later.slot[at].list == VK_RETIRED_PENDING) s_later.slot[at].list = list;
    }
}

static void vk_later_finish(u32 list)
{
    while (s_later.count && s_later.slot[s_later.first].list == list) {
        const u32 at = s_later.first;
        s_later.first = (at + 1u) % VK_LATER_SLOTS;
        s_later.count--;
        s_later.slot[at].done(s_later.slot[at].context, (const u8*)s_later.buf.ptr + (size_t)at * VK_LATER_BYTES);
    }
}

static int vk_eng_readback_later(void* user, u32 surface, u32 w, u32 h, rsx_be_readback_done done,
                                 const void* context, u32 context_bytes)
{
    (void)user;
    const vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    if (!o || !w || !h || w > o->w || h > o->h || !vk_unscaled(o) || (u64)w * h * o->bpp > VK_LATER_BYTES ||
        context_bytes > VK_LATER_CONTEXT || g_vk_old_waits || !vk_eba_on()) return 0;
    if (s_later.count == VK_LATER_SLOTS) return 0;
    if (!s_later.buf.ptr && (vk_create_host_buffer(&s_later.buf, VK_LATER_SLOTS * VK_LATER_BYTES,
                                                   VK_BUFFER_USAGE_TRANSFER_DST_BIT) || !s_later.buf.coherent)) return 0;
    vk_rp_close();
    if (!s_eb_pending && vk_begin()) return 0;
    const u32 at = (s_later.first + s_later.count) % VK_LATER_SLOTS;
    vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    VkBufferImageCopy region = {
        .bufferOffset = (VkDeviceSize)at * VK_LATER_BYTES,
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { w, h, 1 },
    };
    pvkCmdCopyImageToBuffer(s_vk.cmd, o->im.img, VK_IMAGE_LAYOUT_GENERAL, s_later.buf.buf, 1, &region);
    VkBufferMemoryBarrier host = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = s_later.buf.buf, .offset = region.bufferOffset, .size = VK_LATER_BYTES,
    };
    pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                          0, 0, NULL, 1, &host, 0, NULL);
    s_later.slot[at].list = VK_RETIRED_PENDING;
    s_later.slot[at].done = done;
    memcpy(s_later.slot[at].context, context, context_bytes);
    s_later.count++;
    vk_eb_recorded();
    return 1;
}

/* mnc: wait for the batch last submitted from a spare set, if it is still executing. */
static void vk_eb_wait_spare(u32 index)
{
    vk_eb_set* spare = &s_eba.spare[index];
    if (spare->in_flight) {
        const double wait_start = vk_now_seconds();
        pvkWaitForFences(s_vk.device, 1, &spare->fence, VK_TRUE, UINT64_MAX);
        vk_wait_count(__LINE__, wait_start);
        spare->in_flight = 0;
    }
    vk_retired_free(VK_RETIRED_SUBMITTED + index);
}

/* mnc: whether the rings still hold what a batch was recorded with. Then they stay as they are until the open
 * batch is done, so it can read them too. Not those of the oldest set: the next flush would have to wait for the
 * open batch at once. */
static int vk_eb_still_there(u32 batch)
{
    if (batch == s_eb_batch) return 1;
    if (s_eba.on != 1) return 0;
    for (u32 i = 1; i < VK_EB_SPARES; i++) {
        vk_eb_set* spare = &s_eba.spare[(s_eba.oldest + i) % VK_EB_SPARES];
        if (spare->batch == batch) { spare->read_by = s_eb_batch; return 1; }
    }
    return 0;
}

/* mnc: wait for a batch that was submitted, and all before it. */
static void vk_eb_wait_batch(u32 batch)
{
    for (u32 i = 0; i < VK_EB_SPARES; i++) {
        const u32 at = (s_eba.oldest + i) % VK_EB_SPARES;
        if (s_eba.spare[at].batch && (int32_t)(s_eba.spare[at].batch - batch) <= 0) vk_eb_wait_spare(at);
    }
}

/* mnc: wait for every batch vk_eng_flush_async left executing. */
static void vk_eb_wait_in_flight(void)
{
    for (u32 i = 0; i < VK_EB_SPARES; i++) vk_eb_wait_spare((s_eba.oldest + i) % VK_EB_SPARES);
}

/* mnc: submit the pending batch and go on recording into the other set, without waiting for
 * the GPU. Only for the places that flush because a batch is full (the draw cap, a full ring)
 * and carry straight on with more batched work. */
static VkDeviceSize vk_eb_take(VkDeviceSize* head, VkDeviceSize cap, VkDeviceSize bytes, VkDeviceSize align);

/* ---- mnc: new textures ahead of the batch -----------------------------------
 *
 * The first frame of a new scene in Midnight Club LA brings over 1100 textures with 6300 levels.
 * Among the draws, each level had a copy command of its own with a barrier in front, one behind and
 * the end of the open render pass: 16 ms of recording in that frame, and a GPU that stopped at each.
 *
 * No draw has seen the texels of a texture that is new. So its move to GENERAL and the first copy of
 * each of its levels are only written down here, and go into a command buffer of their own that is
 * submitted together with the batch, in front of it: one barrier for all the new images, one copy
 * command per image, one barrier behind them all. Texels that replace others still take their turn
 * among the draws (vk_eb_upload).
 *
 * The texels lie in the batch's staging ring. A batch that has only these is opened when it is
 * flushed (vk_fill_open_batch).
 *
 * None of this touches the batch's own command buffer, so the thread that makes the textures need
 * not wait for the one that records the draws (rsx_draw_backend.texture_create_beside). What both
 * use, which is this list, the ring and their change of place at a submission, is under the mutex;
 * the command buffers come from a pool of their own, since a pool belongs to one thread at a time.
 * PS3RECOMP_VK_FILL=0 turns it off. */
enum { VK_FILL_IMAGES = 512, VK_FILL_COPIES = 512, VK_FILL_REGIONS = 4096 };
static struct {
    int                  on;                       /* -1 undecided */
    pthread_mutex_t      mutex;
    VkCommandPool        pool;
    int                  open;                     /* cmd is being recorded */
    VkCommandBuffer      cmd;                      /* changes place with the spare set's, like s_vk.cmd */
    u32                  n_images, n_copies, n_regions;
    VkImageMemoryBarrier images[VK_FILL_IMAGES];   /* the images' moves to GENERAL */
    struct { VkImage img; u32 first, count; } copies[VK_FILL_COPIES];   /* runs of regions[] */
    VkBufferImageCopy    regions[VK_FILL_REGIONS];
} s_fill = { .on = -1, .mutex = PTHREAD_MUTEX_INITIALIZER };

static void vk_fill_lock(void)   { pthread_mutex_lock(&s_fill.mutex); }
static void vk_fill_unlock(void) { pthread_mutex_unlock(&s_fill.mutex); }

/* Something is written down that has not been submitted. */
static int vk_fill_waiting(void)
{
    vk_fill_lock();
    const int waiting = s_fill.open || s_fill.n_images || s_fill.n_copies;
    vk_fill_unlock();
    return waiting;
}

/* For a flush: is a batch pending, or was one opened now because new textures wait for it? */
static int vk_fill_open_batch(void)
{
    if (s_eb_pending) return 1;
    if (vk_fill_waiting()) {
        if (vk_begin()) return 0;
        s_eb_pending = 1;
        return 1;
    }
    /* Submissions of other commands have taken the new textures along: nothing uses the ring now. */
    vk_fill_lock();
    if (!s_fill.open && !s_fill.n_images && !s_fill.n_copies) s_eb.sb_head = 0;
    vk_fill_unlock();
    return 0;
}

static int vk_fill_on(void)
{
    if (s_fill.on >= 0) return s_fill.on;
    if (!vk_eb_active()) return 0;             /* decided once batching is */
    s_fill.on = 0;
    const char* e = getenv("PS3RECOMP_VK_FILL");
    if (e && *e == '0') return 0;
    VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                    .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                    .queueFamilyIndex = s_vk.queue_family };
    if (!s_fill.pool && pvkCreateCommandPool(s_vk.device, &pci, NULL, &s_fill.pool) != VK_SUCCESS) return 0;
    VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                        .commandPool = s_fill.pool,
                                        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                        .commandBufferCount = 1 };
    if (!s_fill.cmd && pvkAllocateCommandBuffers(s_vk.device, &cai, &s_fill.cmd) != VK_SUCCESS) return 0;
    for (u32 i = 0; i < VK_EB_SPARES; i++)
        if (!s_eba.spare[i].fill &&
            pvkAllocateCommandBuffers(s_vk.device, &cai, &s_eba.spare[i].fill) != VK_SUCCESS) return 0;
    __atomic_store_n(&s_fill.on, 1, __ATOMIC_RELEASE);
    return 1;
}

/* Turn what is written down into commands. This and vk_fill_end: with the mutex held. */
static int vk_fill_record(void)
{
    if (!s_fill.open) {
        VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
        VK_CHECK(pvkResetCommandBuffer(s_fill.cmd, 0), "vkResetCommandBuffer (fill)");
        VK_CHECK(pvkBeginCommandBuffer(s_fill.cmd, &bi), "vkBeginCommandBuffer (fill)");
        s_fill.open = 1;
    }
    if (s_fill.n_images)
        pvkCmdPipelineBarrier(s_fill.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              0, 0, NULL, 0, NULL, s_fill.n_images, s_fill.images);
    for (u32 i = 0; i < s_fill.n_copies; i++)
        pvkCmdCopyBufferToImage(s_fill.cmd, s_eb.sb.buf, s_fill.copies[i].img, VK_IMAGE_LAYOUT_GENERAL,
                                s_fill.copies[i].count, &s_fill.regions[s_fill.copies[i].first]);
    s_fill.n_images = s_fill.n_copies = s_fill.n_regions = 0;
    return 0;
}

/* The batch is about to be submitted: finish the commands and put them at cmds[0]. Returns how many
 * command buffers that makes, 0 when there is nothing new. */
static u32 vk_fill_end(VkCommandBuffer* cmds)
{
    if (!s_fill.open && !s_fill.n_images && !s_fill.n_copies) return 0;
    const int failed = vk_fill_record();
    s_fill.n_images = s_fill.n_copies = s_fill.n_regions = 0;
    if (failed) return 0;
    s_fill.open = 0;
    VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                           .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                           .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT };
    pvkCmdPipelineBarrier(s_fill.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          0, 1, &mb, 0, NULL, 0, NULL);
    if (pvkEndCommandBuffer(s_fill.cmd) != VK_SUCCESS) return 0;
    cmds[0] = s_fill.cmd;
    return 1;
}

/* A new image needs its move to GENERAL. Nonzero: not here, do it in the batch. */
static int vk_fill_image(VkImage img)
{
    if (!vk_fill_on()) return -1;
    vk_fill_lock();
    if (s_fill.n_images == VK_FILL_IMAGES && vk_fill_record()) {
        vk_fill_unlock();
        return -1;
    }
    s_fill.images[s_fill.n_images++] = (VkImageMemoryBarrier){
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS },
    };
    vk_fill_unlock();
    return 0;
}

/* vk_fill_level_try, with the mutex held. */
static int vk_fill_level_locked(VkImage img, const VkBufferImageCopy* region, const void* src, size_t tight,
                                u32 rows, u32 row_bytes)
{
    const VkDeviceSize off = vk_eb_take(&s_eb.sb_head, VK_EB_SB_BYTES, (VkDeviceSize)tight * rows, 16u);
    if (off == (VkDeviceSize)-1) return -1;
    for (u32 y = 0; y < rows; y++)
        memcpy((u8*)s_eb.sb.ptr + off + (size_t)y * tight, (const u8*)src + (size_t)y * row_bytes, tight);
    if ((s_fill.n_regions == VK_FILL_REGIONS || s_fill.n_copies == VK_FILL_COPIES) && vk_fill_record()) return -1;
    if (!s_fill.n_copies || s_fill.copies[s_fill.n_copies - 1u].img != img) {
        s_fill.copies[s_fill.n_copies].img = img;
        s_fill.copies[s_fill.n_copies].first = s_fill.n_regions;
        s_fill.copies[s_fill.n_copies++].count = 0;
    }
    s_fill.copies[s_fill.n_copies - 1u].count++;
    s_fill.regions[s_fill.n_regions] = *region;
    s_fill.regions[s_fill.n_regions++].bufferOffset = off;
    return 0;
}

/* The first texels of one level of a texture, when the ring has room for them. Nonzero: it has not. */
static int vk_fill_level_try(VkImage img, const VkBufferImageCopy* region, const void* src, size_t tight,
                             u32 rows, u32 row_bytes)
{
    vk_fill_lock();
    const int rc = vk_fill_level_locked(img, region, src, tight, rows, row_bytes);
    vk_fill_unlock();
    return rc;
}

/* The same, and it makes room. Nonzero: not here, do it in the batch. */
static int vk_fill_level(VkImage img, const VkBufferImageCopy* region, const void* src, size_t tight,
                         u32 rows, u32 row_bytes)
{
    const VkDeviceSize bytes = (VkDeviceSize)tight * rows;
    if (!vk_fill_on() || !bytes || bytes > VK_EB_SB_BYTES) return -1;
    if (vk_fill_level_try(img, region, src, tight, rows, row_bytes) == 0) return 0;
    vk_eng_flush_async();
    return vk_fill_level_try(img, region, src, tight, rows, row_bytes);
}

/* rsx_draw_backend.texture_create_beside. The two stand-ins for unbound units are made by the thread
 * that records, at its first draw; until they are there, only one thread may take object slots. */
static u32 vk_eng_texture_create_beside(void* user, rsx_be_format fmt, u32 w, u32 h,
                                        u32 mips, u32 faces, u32 remap, u32 rsx_fmt)
{
    (void)user;
    if (__atomic_load_n(&s_fill.on, __ATOMIC_ACQUIRE) != 1 || !__atomic_load_n(&s_e2.dummies_made, __ATOMIC_ACQUIRE))
        return 0;
    return vk_eng_texture_make(fmt, w, h, mips, faces, remap, rsx_fmt, 1);
}

/* rsx_draw_backend.texture_upload_beside: only a level's first texels, and only into free room. */
static int vk_eng_texture_upload_beside(void* user, u32 texture, u32 face, u32 mip, u32 w, u32 h,
                                        const void* src, u32 row_bytes, u32 rows)
{
    (void)user;
    vk_eng_obj* o = vk_eng_get(texture, VK_ENG_TEXTURE);
    if (__atomic_load_n(&s_fill.on, __ATOMIC_ACQUIRE) != 1 || !o || !src || !row_bytes || !rows ||
        face >= (o->cube ? 6u : 1u) || mip >= o->mips || mip >= 16u) return 0;
    const u32 bit = face * 16u + mip;
    if (o->filled[bit >> 5] >> (bit & 31u) & 1u) return 0;
    const size_t tight = o->block ? (size_t)((w + 3u) / 4u) * o->block : (size_t)w * o->bpp;
    const VkBufferImageCopy region = {
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, mip, face, 1 },
        .imageExtent = { w, h, 1 },
    };
    if (!tight || vk_fill_level_try(o->im.img, &region, src, tight < row_bytes ? tight : row_bytes, rows, row_bytes))
        return 0;
    o->filled[bit >> 5] |= 1u << (bit & 31u);
    return 1;
}

/* Take over the image of a texture that is released: free it once the GPU is done with every draw
 * that can name it (see s_retired). */
static void vk_retire_image(vk_image* im)
{
    const u32 newest = (s_eba.oldest + VK_EB_SPARES - 1u) % VK_EB_SPARES;
    vk_fill_lock();   /* the pending list moves on at a submission, like the new textures */
    /* the image may be one of the new ones */
    const int pending = s_eb_pending || s_fill.open || s_fill.n_images || s_fill.n_copies;
    const u32 list = pending ? VK_RETIRED_PENDING : VK_RETIRED_SUBMITTED + newest;
    const int now = (!pending && !s_eba.spare[newest].in_flight) || s_retired[list].n == VK_RETIRED_MAX;
    if (!now) s_retired[list].im[s_retired[list].n++] = *im;
    vk_fill_unlock();
    if (now) vk_destroy_image(im);
    memset(im, 0, sizeof *im);
}

/* rsx_draw_backend.texture_release_beside. The batch being recorded is submitted after every one that
 * can name the texture, so its list is always late enough, also when that batch is still empty. */
static int vk_eng_texture_release_beside(void* user, u32 texture)
{
    (void)user;
    vk_eng_obj* o = vk_eng_get(texture, VK_ENG_TEXTURE);
    if (__atomic_load_n(&s_fill.on, __ATOMIC_ACQUIRE) != 1 || !o) return 0;
    vk_fill_lock();
    const int taken = s_retired[VK_RETIRED_PENDING].n < VK_RETIRED_MAX;
    if (taken) s_retired[VK_RETIRED_PENDING].im[s_retired[VK_RETIRED_PENDING].n++] = o->im;
    vk_fill_unlock();
    if (taken) memset(o, 0, sizeof *o);
    return taken;
}

static void vk_eng_flush_async(void)
{
    if (!vk_fill_open_batch()) return;
    if (!vk_eba_on()) { vk_eng_flush(); return; }
    if (s_eng_submit_hook) s_eng_submit_hook();
    s_eb_pending = 0;               /* first, as in vk_eng_flush */
    s_eb_batch++;                   /* mnc */
    vk_rp_close();
    vk_gt_batch_ends();             /* mnc */
    vk_fill_lock();                 /* until another staging ring and fill command buffer are in place */
    VkCommandBuffer cmds[2];
    const u32 filled = vk_fill_end(cmds);   /* new textures go first */
    cmds[filled] = s_vk.cmd;
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                        .commandBufferCount = filled + 1u, .pCommandBuffers = cmds };
    const int submitted = pvkEndCommandBuffer(s_vk.cmd) == VK_SUCCESS &&
                          pvkResetFences(s_vk.device, 1, &s_vk.fence) == VK_SUCCESS &&
                          vk_queue_submit(&si, s_vk.fence) == VK_SUCCESS;
    /* The oldest spare set is about to be recorded into again: its own submission has to be
     * done. The batches after it keep the GPU busy meanwhile. */
    const u32 index = s_eba.oldest;
    vk_eb_set* spare = &s_eba.spare[index];
    if (g_vk_old_waits) vk_eb_wait_in_flight();
    for (u32 i = 0; i < VK_EB_SPARES; i++) {
        const u32 at = (index + i) % VK_EB_SPARES;
        if (i <= VK_EB_SPARES - VK_EB_RUNNING || (spare->read_by && s_eba.spare[at].batch == spare->read_by)) vk_eb_wait_spare(at);
    }
    /* That emptied its list; what was released during this batch waits for it now. */
    memcpy(s_retired[VK_RETIRED_SUBMITTED + index].im, s_retired[VK_RETIRED_PENDING].im,
           s_retired[VK_RETIRED_PENDING].n * sizeof(vk_image));
    s_retired[VK_RETIRED_SUBMITTED + index].n = s_retired[VK_RETIRED_PENDING].n;
    s_retired[VK_RETIRED_PENDING].n = 0;
    vk_later_submitted(VK_RETIRED_SUBMITTED + index);
    if (submitted) {
        const VkCommandBuffer cmd = s_vk.cmd;    s_vk.cmd = spare->cmd;     spare->cmd = cmd;
        const VkFence fence = s_vk.fence;        s_vk.fence = spare->fence; spare->fence = fence;
        const VkCommandBuffer fill = s_fill.cmd; s_fill.cmd = spare->fill;  spare->fill = fill;
        const vk_buffer vb = s_eb.vb;            s_eb.vb = spare->vb;       spare->vb = vb;
        const vk_buffer ib = s_eb.ib;            s_eb.ib = spare->ib;       spare->ib = ib;
        const vk_buffer ub = s_eb.ub;            s_eb.ub = spare->ub;       spare->ub = ub;
        const vk_buffer sb = s_eb.sb;            s_eb.sb = spare->sb;       spare->sb = sb;
        const VkDescriptorPool pool = s_eb.pool; s_eb.pool = spare->pool;   spare->pool = pool;
        spare->in_flight = 1;
        spare->batch = s_eb_batch - 1u;
        spare->read_by = 0;
        s_eba.oldest = (index + 1u) % VK_EB_SPARES;
        s_eba.flushes++;
    } else {
        VK_LOG("draw batching: asynchronous submit failed\n");
    }
    /* The set now current is idle: empty rings, empty pool. */
    s_eb.vb_head = s_eb.ib_head = s_eb.ub_head = s_eb.sb_head = 0;
    vk_fill_unlock();
    pvkResetDescriptorPool(s_vk.device, s_eb.pool, 0);
    s_eb.sets = 0;
    if ((++s_eb.flushes & 0x3FFFu) == 0) {
        VK_LOG("draw batching: %llu draws in %llu submissions (%llu not waited for), %llu with their vertices copied here, "
               "%llu descriptor sets made for %llu draws\n",
               s_eb.draws, s_eb.flushes, s_eba.flushes, s_eb.copied, s_eb.sets_made, s_eb.sets_made + s_eb.sets_found);
        vk_wait_log();
    }
}

/* A texture upload as one more batched operation: rows staged in the ring, the
 * copy recorded behind a full memory barrier (earlier draws of the batch may
 * still sample the old texels) and followed by one on the image (later draws
 * sample the new ones). Each used to allocate a host buffer and wait on its own
 * submission, ~3000 times in 20 s of God of War: Ascension's first level. */
static int vk_eb_upload(VkImage img, VkBufferImageCopy* region, const void* src, size_t tight,
                        u32 rows, u32 row_bytes)
{
    vk_rp_close();   /* mnc: end a merged render pass first (vk_eng_draw) */
    if (!vk_eb_active()) return -2;
    const VkDeviceSize bytes = (VkDeviceSize)tight * rows;
    if (!bytes || bytes > VK_EB_SB_BYTES) return -2;
    VkDeviceSize off = vk_eb_take(&s_eb.sb_head, VK_EB_SB_BYTES, bytes, 16u);
    if (off == (VkDeviceSize)-1) {
        vk_eng_flush_async();
        off = vk_eb_take(&s_eb.sb_head, VK_EB_SB_BYTES, bytes, 16u);
        if (off == (VkDeviceSize)-1) return -2;
    }
    for (u32 y = 0; y < rows; y++)
        memcpy((u8*)s_eb.sb.ptr + off + (size_t)y * tight, (const u8*)src + (size_t)y * row_bytes, tight);
    if (!s_eb_pending && vk_begin()) return -1;
    vk_cmd_after_everything(s_vk.cmd);
    region->bufferOffset = off;
    pvkCmdCopyBufferToImage(s_vk.cmd, s_eb.sb.buf, img, VK_IMAGE_LAYOUT_GENERAL, 1, region);
    vk_barrier_image(img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    if (++s_eb_pending >= s_eb.max_draws) vk_eng_flush_async();
    return 0;
}

static void vk_eng_flush_at(int line)
{
    /* mnc: callers rely on "everything submitted is complete", pending batch or not */
    if (!vk_fill_open_batch()) { vk_eb_wait_in_flight(); return; }
    if (s_eng_submit_hook) s_eng_submit_hook();
    s_eb_pending = 0;               /* first: the submit below must not re-enter */
    s_eb_batch++;                   /* mnc */
    vk_rp_close();
    vk_fill_lock();   /* mnc: until the staging ring is empty again */
    vk_submit_and_wait_locked(line);
    s_eb.vb_head = s_eb.ib_head = s_eb.ub_head = s_eb.sb_head = 0;
    vk_fill_unlock();
    if (s_eb.sets) { pvkResetDescriptorPool(s_vk.device, s_eb.pool, 0); s_eb.sets = 0; }
    if ((++s_eb.flushes & 0x3FFFu) == 0)
        VK_LOG("draw batching: %llu draws in %llu submissions\n", s_eb.draws, s_eb.flushes);
}

static VkDeviceSize vk_eb_take(VkDeviceSize* head, VkDeviceSize cap, VkDeviceSize bytes, VkDeviceSize align)
{
    const VkDeviceSize at = (*head + align - 1u) / align * align;
    if (at + bytes > cap) return (VkDeviceSize)-1;
    *head = at + bytes;
    return at;
}

static VkDescriptorSet vk_eng_write_descriptors_to(const vk_eng_pipe* P, VkDescriptorSet set, VkBuffer ubo,
                                                   VkDeviceSize vs_off, VkDeviceSize vs_range,
                                                   VkDeviceSize ps_off, VkDeviceSize ps_range);

/* Fill the set the bound pipeline uses: the shared one (sixteen textures in
 * one binding), or for a pipeline with cube units the split one (one binding
 * per unit). Returns the set, or VK_NULL_HANDLE. */
static VkDescriptorSet vk_eng_write_descriptors(const vk_eng_pipe* P)
{
    const VkDescriptorSet set = P->cube_mask ? s_e2.split_set : s_g.set;
    return vk_eng_write_descriptors_to(P, set, s_g.ubo.buf, 0, s_e2.vs_bytes ? s_e2.vs_bytes : 16u,
                                       s_g.ps_off, s_e2.ps_bytes ? s_e2.ps_bytes : 16u);
}

static VkDescriptorSet vk_eng_write_descriptors_to(const vk_eng_pipe* P, VkDescriptorSet set, VkBuffer ubo,
                                                   VkDeviceSize vs_off, VkDeviceSize vs_range,
                                                   VkDeviceSize ps_off, VkDeviceSize ps_range)
{
    const int split = P->cube_mask != 0;
    if (!set) return VK_NULL_HANDLE;
    const VkImageView dummy_cube = split ? vk_eng_dummy_cube_view() : VK_NULL_HANDLE;
    if (split && !dummy_cube) return VK_NULL_HANDLE;
    const VkImageView dummy_2d = vk_eng_dummy_2d_view();
    if (!dummy_2d) return VK_NULL_HANDLE;
    VkDescriptorBufferInfo bi[2] = {
        { ubo, vs_off, vs_range },
        { ubo, ps_off, ps_range },
    };
    VkDescriptorImageInfo ii[RSX_MAX_TEXTURES], si[RSX_MAX_TEXTURES];
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) {
        const int cube = (P->cube_mask >> u) & 1u;
        VkImageView v = ((s_e2.tex_mask >> u) & 1u) ? vk_eng_sample_view(s_e2.tex[u], cube)
                                                     : VK_NULL_HANDLE;
        VkSampler smp = v ? vk_eng_sampler(&s_e2.samp[u]) : s_vk.sampler;
        if (v && (s_e2.srgb >> u & 1u)) v = s_eobj[s_e2.tex[u]].im.srgb;   /* mnc */
        ii[u] = (VkDescriptorImageInfo){ VK_NULL_HANDLE,
                                         v ? v : (cube ? dummy_cube : dummy_2d),
                                         VK_IMAGE_LAYOUT_GENERAL };
        si[u] = (VkDescriptorImageInfo){ smp, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
    }
    /* mnc: the vertex texture units, a dummy where nothing is bound */
    VkDescriptorImageInfo vii[VK_ENG_VTEX], vsi[VK_ENG_VTEX];
    for (u32 u = 0; u < VK_ENG_VTEX; u++) {
        VkImageView v = ((s_e2.vtex_mask >> u) & 1u) ? vk_eng_sample_view(s_e2.vtex[u], 0) : VK_NULL_HANDLE;
        vii[u] = (VkDescriptorImageInfo){ VK_NULL_HANDLE, v ? v : dummy_2d, VK_IMAGE_LAYOUT_GENERAL };
        vsi[u] = (VkDescriptorImageInfo){ v ? vk_eng_sampler(&s_e2.vsamp[u]) : s_vk.sampler,
                                          VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
    }
    VkWriteDescriptorSet w[3 + RSX_MAX_TEXTURES + 2];
    u32 n = 0;
    w[n++] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
          .dstBinding = RSX_SPIRV_TEXTURE_BINDING + RSX_MAX_TEXTURES, .descriptorCount = VK_ENG_VTEX,
          .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = vii };
    w[n++] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
          .dstBinding = RSX_SPIRV_SAMPLER_BINDING + RSX_MAX_TEXTURES, .descriptorCount = VK_ENG_VTEX,
          .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = vsi };
    w[n++] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
          .dstBinding = RSX_SPIRV_VPCONST_BINDING, .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, .pBufferInfo = &bi[0] };
    w[n++] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
          .dstBinding = RSX_SPIRV_PSCONST_BINDING, .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, .pBufferInfo = &bi[1] };
    w[n++] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
          .dstBinding = RSX_SPIRV_SAMPLER_BINDING, .descriptorCount = RSX_MAX_TEXTURES,
          .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = si };
    if (split) {
        for (u32 u = 0; u < RSX_MAX_TEXTURES; u++)
            w[n++] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                  .dstSet = set, .dstBinding = RSX_SPIRV_TEXTURE_BINDING + u, .descriptorCount = 1,
                  .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &ii[u] };
    } else {
        w[n++] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
              .dstBinding = RSX_SPIRV_TEXTURE_BINDING, .descriptorCount = RSX_MAX_TEXTURES,
              .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = ii };
    }
    pvkUpdateDescriptorSets(s_vk.device, n, w, 0, NULL);
    return set;
}

/* ---- mnc: descriptor sets that are kept --------------------------------------
 *
 * Every batched draw used to allocate a descriptor set and write all 42 descriptors of it, for
 * textures and samplers that a few hundred draws of every frame have in common. Now the two
 * constant blocks are dynamic (where they are is said when the set is bound), and what is left
 * in a set depends only on the uniform ring, the pipeline's cube units, and the view and the
 * sampler of each unit. Sets are found by those and never rewritten, so one may be used while
 * the GPU still reads it for an earlier draw.
 *
 * A view is known by its serial (vk_image.serial). A set whose view is gone is never found
 * again, and stays in the pool until the pool is full; then everything submitted is waited for
 * and the pool starts over empty. */
#define VK_SETS_MAX   16384u
#define VK_SET_SLOTS  32768u          /* hash table; a power of two */
#define VK_SET_UNITS  (RSX_MAX_TEXTURES + VK_ENG_VTEX)
typedef struct vk_set_key {
    u32 cube_mask;                    /* vk_eng_pipe.cube_mask: the layout, and the unbound units' dummy */
    u32 view[VK_SET_UNITS];           /* serials; 0: nothing bound */
    u8  sampler[VK_SET_UNITS];        /* places in s_esamp */
    VkBuffer ubo;                     /* the uniform ring, one for each batch set (vk_eng_flush_async) */
} vk_set_key;
_Static_assert(sizeof(vk_set_key) % 8u == 0, "hashed as 64 bit words");
static struct {
    VkDescriptorPool pool;
    u32 count;                        /* sets taken from the pool */
    int failed;                       /* no pool: every draw writes a set of its own, as before */
    vk_set_key last;                  /* the last draw's set, and what it was found by */
    VkDescriptorSet last_set;
    /* per unit, the last sampler asked for and its place in s_esamp + 1 (0: none yet); by s_scene_samplers */
    rsx_be_sampler_desc desc[2][VK_SET_UNITS];
    u32 desc_at[2][VK_SET_UNITS];
    struct { vk_set_key key; VkDescriptorSet set; } slot[VK_SET_SLOTS];
} s_sets;
/* Set: a set per draw and every state command per draw again, to compare while the game runs. */
volatile int g_vk_draw_cache_off;

static u32 vk_set_sampler(u32 unit, const rsx_be_sampler_desc* desc)
{
    u32* const at = &s_sets.desc_at[s_scene_samplers][unit];
    rsx_be_sampler_desc* const last = &s_sets.desc[s_scene_samplers][unit];
    if (!*at || memcmp(last, desc, sizeof *desc)) {
        *last = *desc;
        *at = vk_eng_sampler_index(desc) + 1u;
    }
    return *at - 1u;
}

/* The bytes of the pixel constants' block a set gives access to: all there can be. */
static VkDeviceSize vk_set_ps_range(void) { return s_g.ubo.size - s_g.ps_off; }

/* Forget every set. Nothing recorded or executing may use one. */
static void vk_sets_reset(void)
{
    if (s_sets.pool) pvkResetDescriptorPool(s_vk.device, s_sets.pool, 0);
    for (u32 i = 0; i < VK_SET_SLOTS; i++) s_sets.slot[i].set = VK_NULL_HANDLE;
    s_sets.count = 0;
    s_sets.last_set = VK_NULL_HANDLE;
}

/* Forget every set and which samplers they were made with. Nothing recorded or executing may use one. */
static void vk_sets_forget_samplers(void)
{
    vk_sets_reset();
    memset(s_sets.desc_at, 0, sizeof s_sets.desc_at);
}

static void vk_sets_release(void)
{
    vk_sets_forget_samplers();   /* the samplers go as well */
    if (s_sets.pool) pvkDestroyDescriptorPool(s_vk.device, s_sets.pool, NULL);
    s_sets.pool = VK_NULL_HANDLE;
    s_sets.failed = 0;
}

/* The set for what is bound now, with the uniform ring in use. VK_NULL_HANDLE when there is no
 * room for a new one (vk_sets_reset, after a flush) or it cannot be made. */
static VkDescriptorSet vk_set_cached(const vk_eng_pipe* P)
{
    vk_set_key key;
    memset(&key, 0, sizeof key);
    key.cube_mask = P->cube_mask;
    key.ubo = s_eb.ub.buf;
    for (u32 left = s_e2.tex_mask & ((1u << RSX_MAX_TEXTURES) - 1u); left; left &= left - 1u) {
        const u32 u = (u32)__builtin_ctz(left);
        if (!vk_eng_sample_view(s_e2.tex[u], (P->cube_mask >> u) & 1u)) continue;
        key.view[u] = s_e2.srgb >> u & 1u ? s_eobj[s_e2.tex[u]].im.srgb_serial : s_eobj[s_e2.tex[u]].im.serial;
        key.sampler[u] = (u8)vk_set_sampler(u, &s_e2.samp[u]);
    }
    for (u32 left = s_e2.vtex_mask; left; left &= left - 1u) {
        const u32 u = (u32)__builtin_ctz(left), at = RSX_MAX_TEXTURES + u;
        if (!vk_eng_sample_view(s_e2.vtex[u], 0)) continue;
        key.view[at] = s_eobj[s_e2.vtex[u]].im.serial;
        key.sampler[at] = (u8)vk_set_sampler(at, &s_e2.vsamp[u]);
    }
    if (s_sets.last_set && !memcmp(&key, &s_sets.last, sizeof key)) { s_eb.sets_found++; return s_sets.last_set; }

    u64 words[sizeof key / 8u], hash = 0x9E3779B97F4A7C15ull;
    memcpy(words, &key, sizeof key);
    for (u32 i = 0; i < sizeof key / 8u; i++) {
        hash = (hash ^ words[i]) * 0xFF51AFD7ED558CCDull;
        hash ^= hash >> 32;
    }
    u32 at = (u32)hash & (VK_SET_SLOTS - 1u);
    while (s_sets.slot[at].set && memcmp(&s_sets.slot[at].key, &key, sizeof key)) at = (at + 1u) & (VK_SET_SLOTS - 1u);
    if (!s_sets.slot[at].set) {
        if (s_sets.count >= VK_SETS_MAX) return VK_NULL_HANDLE;
        const VkDescriptorSetLayout layout = P->cube_mask ? s_e2.split_layout : s_g.set_layout;
        const VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                                  .descriptorPool = s_sets.pool, .descriptorSetCount = 1,
                                                  .pSetLayouts = &layout };
        VkDescriptorSet set;
        if (pvkAllocateDescriptorSets(s_vk.device, &dai, &set) != VK_SUCCESS) return VK_NULL_HANDLE;
        s_sets.count++;
        if (!vk_eng_write_descriptors_to(P, set, s_eb.ub.buf, 0, VK_VPCONST_BYTES, 0, vk_set_ps_range()))
            return VK_NULL_HANDLE;
        s_sets.slot[at].key = key;
        s_sets.slot[at].set = set;
        s_eb.sets_made++;
    } else {
        s_eb.sets_found++;
    }
    s_sets.last = key;
    return s_sets.last_set = s_sets.slot[at].set;
}

/* Whether draws use kept sets; makes the pool on first use. */
static int vk_sets_on(void)
{
    if (s_sets.failed || g_vk_draw_cache_off) return 0;
    if (!s_sets.pool && vk_eb_create_pool(&s_sets.pool, VK_SETS_MAX)) {
        VK_LOG("no pool for kept descriptor sets\n");
        s_sets.pool = VK_NULL_HANDLE;
        s_sets.failed = 1;
    }
    return !s_sets.failed;
}

/* mnc: what the open render pass has bound and set already (vk_eng_draw_record): a command that
 * would set the same again is left out. Any other recording ends the pass first
 * (vk_rp_close), and with a new pass everything is set anew. */
static struct {
    VkPipeline pipe;
    VkDescriptorSet set;
    u32 offsets[2];
    VkViewport vp;
    VkRect2D sc;
    u32 stencil_ref;
    float blend_color[4], depth_bounds[2], depth_bias[2];
    VkBuffer vbuf, ibuf;
    VkDeviceSize voff, ioff;
} s_bound;

/* mnc: rsx_draw_backend.vertex_space: the slices vk_eng_draw will take next. Refused when the
 * next draw is likely to flush the batch first (few descriptor sets or constants left) or when
 * a ring is nearly full, since the draw's slices would then be somewhere else. */
#define VK_EB_SPACE_LEAST (1u << 20)
static int vk_eng_vertex_space(void* user, rsx_be_vertex_space* out)
{
    (void)user;
    if (!vk_eb_on() || s_eb.sets + 1u >= VK_EB_MAX_SETS) return 0;
    const VkDeviceSize vb = (s_eb.vb_head + 15u) & ~(VkDeviceSize)15u;
    const VkDeviceSize ib = (s_eb.ib_head + 15u) & ~(VkDeviceSize)15u;
    if (vb + VK_EB_SPACE_LEAST > VK_EB_VB_BYTES || ib + VK_EB_SPACE_LEAST > VK_EB_IB_BYTES ||
        s_eb.ub_head + VK_EB_SPACE_LEAST > VK_EB_UB_BYTES) return 0;
    out->vertices = (u8*)s_eb.vb.ptr + vb;
    out->indices = (u32*)(void*)((u8*)s_eb.ib.ptr + ib);
    out->vertex_bytes = VK_EB_VB_BYTES - vb;
    out->index_bytes = VK_EB_IB_BYTES - ib;
    return 1;
}

/* ---- mnc: meshes that stay in GPU memory ------------------------------------
 *
 * One buffer in the GPU's own memory that the CPU can write (resizable BAR; without it, in system
 * memory). Room is only ever handed out, until mesh_reset takes all of it back. */
#define VK_MESH_BYTES (2048u << 20)
static struct {
    vk_buffer buf;
    u32 head;
    int failed;
} s_mesh;

static int vk_create_mesh_buffer(vk_buffer* b, VkDeviceSize size)
{
    const VkBufferUsageFlags usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                               .size = size, .usage = usage,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VK_CHECK(pvkCreateBuffer(s_vk.device, &bci, NULL, &b->buf), "vkCreateBuffer(meshes)");
    VkMemoryRequirements req;
    pvkGetBufferMemoryRequirements(s_vk.device, b->buf, &req);
    u32 type;
    const VkMemoryPropertyFlags coherent = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    if (vk_find_memory_type(req.memoryTypeBits, coherent | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type) &&
        vk_find_memory_type(req.memoryTypeBits, coherent, &type)) { VK_LOG("no memory for the meshes\n"); return -1; }
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = req.size, .memoryTypeIndex = type };
    VK_CHECK(pvkAllocateMemory(s_vk.device, &mai, NULL, &b->mem), "vkAllocateMemory(meshes)");
    VK_CHECK(pvkBindBufferMemory(s_vk.device, b->buf, b->mem, 0), "vkBindBufferMemory(meshes)");
    VK_CHECK(pvkMapMemory(s_vk.device, b->mem, 0, VK_WHOLE_SIZE, 0, &b->ptr), "vkMapMemory(meshes)");
    b->coherent = 1;
    b->size = size;
    return 0;
}

static int vk_eng_mesh_space(void* user, u32 vertex_bytes, u32 index_bytes, rsx_be_mesh* mesh,
                             rsx_be_vertex_space* out)
{
    (void)user;
    if (s_mesh.failed) return 0;
    if (!s_mesh.buf.ptr && vk_create_mesh_buffer(&s_mesh.buf, VK_MESH_BYTES)) { s_mesh.failed = 1; return 0; }
    const u64 vertices = (s_mesh.head + 15u) & ~15u;
    const u64 indices = (vertices + vertex_bytes + 15u) & ~(u64)15u;
    if (indices + index_bytes > VK_MESH_BYTES) return 0;
    s_mesh.head = (u32)(indices + index_bytes);
    mesh->vertex_offset = (u32)vertices;
    mesh->index_offset = (u32)indices;
    out->vertices = (u8*)s_mesh.buf.ptr + vertices;
    out->indices = (u32*)(void*)((u8*)s_mesh.buf.ptr + indices);
    out->vertex_bytes = vertex_bytes;
    out->index_bytes = index_bytes;
    return 1;
}

static void vk_mesh_release(void)
{
    vk_destroy_buffer(&s_mesh.buf);
    s_mesh.head = 0;
}

static void vk_eng_mesh_reset(void* user)
{
    (void)user;
    vk_eng_flush();
    s_mesh.head = 0;
}

/* mnc: `later` NULL: rsx_draw_backend.draw, the return value means nothing. Otherwise draw_later:
 * vertices and indices are not looked at, vertex_count and index_count are the room to keep for
 * them, and *later says where it is. `mesh`: vertices and indices lie in the mesh buffer, at its
 * offsets, and are drawn from there; with `later` only the indices do. */
static int vk_eng_draw_record_now(rsx_topology topology, const void* vertices, u32 vertex_count,
                                  u32 stride, const u32* indices, u32 index_count, rsx_be_vertex_space* later,
                                  const rsx_be_mesh* mesh)
{
    if (later) {
        memset(later, 0, sizeof *later);   /* the draw is dropped, until it is not */
        /* A full batch goes before this draw: at its end the vertices would not be there yet. */
        if (s_eb_pending && s_eb_pending >= s_eb.max_draws) vk_eng_flush_async();
    }
    if (!s_e2.pipeline || (!vertices && !later) || !vertex_count || !stride) return 1;
    if (topology < RSX_TOPOLOGY_POINTS || topology > RSX_TOPOLOGY_TRIANGLE_STRIP) return 1;
    vk_eng_pipe* P = &s_epipe[s_e2.pipeline - 1];
    if (!P->used || stride != P->stride) return 1;

    /* Targets: every member of a set is target A's size (engine contract). */
    const u32 n = s_eng_bound.nrt;
    if (n < 1 || n != P->rt_count) {
        if (!(s_e2.warned & 16u)) { VK_LOG("engine: draw with %u colour targets for a %u-target pipeline skipped\n", n, P->rt_count); s_e2.warned |= 16u; }
        return 1;
    }
    vk_eng_obj* rt0 = vk_eng_get(s_eng_bound.rt[0], VK_ENG_COLOR);
    if (!rt0) return 1;
    vk_aa_watch(s_eng_bound.rt[0]);   /* mnc: before anything is taken from the batch, which this may end */
    for (u32 i = 1; i < n; i++)
        if (!vk_eng_get(s_eng_bound.rt[i], VK_ENG_COLOR)) return 1;
    if (rt0->fmt != P->rt_fmt) {
        if (!(s_e2.warned & 32u)) { VK_LOG("engine: draw into colour format %d with a pipeline built for %d skipped\n", (int)rt0->fmt, (int)P->rt_fmt); s_e2.warned |= 32u; }
        return 1;
    }
    const u32 res = vk_scale_of(rt0);   /* mnc: everything below is in pixels of the image */
    const u32 w = vk_px_w(rt0, rt0->w), h = vk_px_h(rt0, rt0->h);
    vk_eng_obj* zo = vk_eng_get(s_eng_bound.depth, VK_ENG_DEPTH);
    /* The depth image may be made for a higher scale than this target draws at (the title shares one
     * depth buffer between targets): the pass then uses its corner, and whoever reads the depth goes by
     * the scale of that pass. A reflection may be drawn at a higher one than the depth image is made for,
     * where that has the pixels, being larger; nothing reads that depth. */
    const int depth_fits = zo && zo->w >= rt0->w && zo->h >= rt0->h && vk_px_across(zo->w, zo->image_scale, zo->image_pack ? zo->image_pack : VK_PACK_ONE) >= w && vk_px(zo->h, zo->image_scale) >= h;
    if (depth_fits) { zo->scale = res < zo->image_scale ? res : zo->image_scale; zo->pack = rt0->pack; }
    else if (zo && !(s_e2.warned & 256u)) {
        VK_LOG("engine: a %ux%u colour target drawn at %u%% without its depth target (%ux%u at %u%%)\n", rt0->w, rt0->h, res, zo->w, zo->h, zo->image_scale);
        s_e2.warned |= 256u;
    }
    VkImageView dview = depth_fits ? zo->im.view : vk_eng_scratch_depth(w, h);
    if (!dview) return 1;
    const u32 dkey = (zo && dview == zo->im.view) ? s_eng_bound.depth : 0xFFFFFFFFu;

    s_e2.srgb = vk_eng_srgb_units(P);   /* mnc: before the set and the pipeline are looked for */
    VkPipeline pipe = vk_eng_variant(P, (u32)topology - 1u, s_e2.srgb);
    VkRenderPass rp = vk_eng_render_pass(P->rt_fmt, n);
    VkFramebuffer fb = vk_eng_framebuffer(rp, s_eng_bound.rt, n, dview, dkey, w, h);
    if (!pipe || !rp || !fb) return 1;

    const VkDeviceSize vbytes = (VkDeviceSize)vertex_count * stride;
    const VkDeviceSize ibytes = ((indices || later) && index_count) ? (VkDeviceSize)index_count * 4u : 0;
    VkBuffer vbuf = s_vk.vertices.buf, ibuf = s_e2.indices.buf;
    VkDeviceSize voff = 0, ioff = 0;
    VkDescriptorSet set = VK_NULL_HANDLE;
    int merged = 0;   /* mnc: joined the render pass the previous draw left open */
    u32 set_offsets[2] = { 0, 0 };   /* mnc: the two constant blocks from where the set has them */
    const u32 vsb = s_e2.vs_bytes ? s_e2.vs_bytes : 16u, psb = s_e2.ps_bytes ? s_e2.ps_bytes : 16u;
    int batched = vk_eb_on() && vbytes <= VK_EB_VB_BYTES && ibytes <= VK_EB_IB_BYTES;
    /* The unbound-unit dummies are made on first use, which submits and may
     * flush a batch: before any slice, and before either path records. */
    if (P->cube_mask && !vk_eng_dummy_cube_view()) return 1;
    if (!vk_eng_dummy_2d_view()) return 1;
    if (batched) {
        /* Slices of the rings and a set from the pool; a full one flushes the
         * batch (which empties them all) and the draw takes its slices again. */
        const int keep_sets = vk_sets_on();   /* mnc */
        /* mnc: a kept set reaches past a draw's own blocks: up to the longest ones there are */
        const VkDeviceSize ub_cap = keep_sets ? VK_EB_UB_BYTES - VK_VPCONST_BYTES - vk_set_ps_range() : VK_EB_UB_BYTES;
        for (int tries = 0; tries < 2; tries++) {
            VkDeviceSize vh = s_eb.vb_head, ih = s_eb.ib_head, uh = s_eb.ub_head;
            voff = mesh && !later ? mesh->vertex_offset : vk_eb_take(&vh, VK_EB_VB_BYTES, vbytes, 16u);
            ioff = mesh ? mesh->index_offset : ibytes ? vk_eb_take(&ih, VK_EB_IB_BYTES, ibytes, 16u) : 0;
            const VkDeviceSize uvs = vk_eb_take(&uh, ub_cap, vsb, s_eb.ub_align);
            const VkDeviceSize ups = uvs == (VkDeviceSize)-1 ? uvs : vk_eb_take(&uh, ub_cap, psb, s_eb.ub_align);
            if (keep_sets && voff != (VkDeviceSize)-1 && ioff != (VkDeviceSize)-1 && ups != (VkDeviceSize)-1) {   /* mnc */
                set = vk_set_cached(P);
                if (set) {
                    s_eb.vb_head = vh; s_eb.ib_head = ih; s_eb.ub_head = uh;
                    if (!vk_eng_ucpu()) return 1;
                    vk_eng_copy_vs_constants((u8*)s_eb.ub.ptr + uvs, vsb);
                    memcpy((u8*)s_eb.ub.ptr + ups, s_e2.ucpu + s_g.ps_off, psb);
                    set_offsets[0] = (u32)uvs; set_offsets[1] = (u32)ups;
                    break;
                }
                if (tries) { batched = 0; break; }
                /* the pool is full: no draw may be left that uses one of its sets */
                vk_eng_flush();
                vk_sets_reset();
                continue;
            }
            if (!keep_sets && voff != (VkDeviceSize)-1 && ioff != (VkDeviceSize)-1 && ups != (VkDeviceSize)-1 &&
                s_eb.sets < VK_EB_MAX_SETS) {
                VkDescriptorSetLayout lay = P->cube_mask ? s_e2.split_layout : s_g.set_layout;
                VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                                    .descriptorPool = s_eb.pool, .descriptorSetCount = 1,
                                                    .pSetLayouts = &lay };
                if (pvkAllocateDescriptorSets(s_vk.device, &dai, &set) == VK_SUCCESS) {
                    s_eb.sets++;
                    s_eb.vb_head = vh; s_eb.ib_head = ih; s_eb.ub_head = uh;
                    if (!vk_eng_ucpu()) return 1;
                    vk_eng_copy_vs_constants((u8*)s_eb.ub.ptr + uvs, vsb);   /* mnc: the rows the program reads */
                    memcpy((u8*)s_eb.ub.ptr + ups, s_e2.ucpu + s_g.ps_off, psb);
                    if (!vk_eng_write_descriptors_to(P, set, s_eb.ub.buf, uvs, vsb, ups, psb)) return 1;
                    break;
                }
                set = VK_NULL_HANDLE;
            }
            if (tries || !s_eb_pending) { batched = 0; break; }
            vk_eng_flush_async();
        }
        if (batched && !set) batched = 0;
    }
    if (later) {   /* mnc */
        if (!batched) return 0;
        later->vertices = (u8*)s_eb.vb.ptr + voff;
        later->indices = mesh ? NULL : (u32*)(void*)((u8*)s_eb.ib.ptr + ioff);
        later->vertex_bytes = vbytes;
        later->index_bytes = mesh ? 0 : ibytes;
    }
    if (batched) {
        /* mnc: nothing to copy when the engine wrote them here itself (vk_eng_vertex_space). A
         * flush since then has moved the slices: then they are copied from where they were
         * written, which is slow memory to read, but rare. */
        if (!later && !mesh && (const u8*)vertices != (u8*)s_eb.vb.ptr + voff) {
            memmove((u8*)s_eb.vb.ptr + voff, vertices, (size_t)vbytes);
            s_eb.copied++;
        }
        if (!later && !mesh && ibytes && (const u8*)indices != (u8*)s_eb.ib.ptr + ioff)
            memmove((u8*)s_eb.ib.ptr + ioff, indices, (size_t)ibytes);
        vbuf = mesh && !later ? s_mesh.buf.buf : s_eb.vb.buf;
        ibuf = mesh ? s_mesh.buf.buf : s_eb.ib.buf;
        if (!s_eb_pending && vk_begin()) { if (later) later->vertices = NULL; return 1; }
        /* mnc: render pass merging. The previous batched draw left its render
         * pass open; when this draw goes into the same framebuffer and nothing
         * else was recorded since (every other recording ends the pass, see
         * vk_rp_close), it joins that pass: no barrier, no second load and
         * store of every attachment. Draws inside one pass keep their order
         * for blending and depth (rasterization order), and anything a draw
         * samples that an earlier draw rendered is a copy the engine made
         * first (a feedback snapshot), which ended the pass. Before this every
         * draw was a render pass of its own behind a full barrier: thousands of
         * full-target loads and stores a frame. PS3RECOMP_VK_RP_MERGE=0 turns
         * it off. */
        merged = vk_rp_merge_on() && s_rp.open && s_rp.rp == rp && s_rp.fb == fb &&
                 s_rp.w == w && s_rp.h == h;
        if (!merged) {
            vk_rp_close();
            /* Earlier draws of this batch may have rendered what this one samples
             * or blends over: order it after all of them. */
            vk_cmd_after_everything(s_vk.cmd);
        }
    } else {
        vk_eng_flush();
        if (vk_ensure_vertex_buffer(vbytes)) return 1;
        memcpy(s_vk.vertices.ptr, vertices, (size_t)vbytes);
        if (ibytes) {
            if (vk_eng_ensure_indices(ibytes)) return 1;
            memcpy(s_e2.indices.ptr, indices, (size_t)ibytes);
        }
        vbuf = s_vk.vertices.buf; ibuf = s_e2.indices.buf; voff = ioff = 0;
        if (!vk_eng_ucpu()) return 1;
        vk_eng_copy_vs_constants((u8*)s_g.ubo.ptr, vsb);   /* mnc */
        memcpy((u8*)s_g.ubo.ptr + s_g.ps_off, s_e2.ucpu + s_g.ps_off, psb);
        set = vk_eng_write_descriptors(P);
        if (!set) return 1;
        if (vk_begin()) return 1;
    }
    if (!merged) {
        /* Everything submitted before is complete (each submission is waited
         * on); this orders memory for the surfaces this draw touches. */
        for (u32 i = 0; i < n; i++)
            vk_barrier_image(s_eobj[s_eng_bound.rt[i]].im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                      .renderPass = rp, .framebuffer = fb,
                                      .renderArea = { { 0, 0 }, { w, h } } };
        vk_gt_target(s_eng_bound.rt[0]);
        vk_gt_mark("draws into", w, h);   /* mnc */
        pvkCmdBeginRenderPass(s_vk.cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    }
    /* mnc: in a pass that goes on, only what differs from the last draw is recorded */
    const int fresh = !merged || g_vk_draw_cache_off;
    if (fresh || s_bound.pipe != pipe) pvkCmdBindPipeline(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    VkViewport vp = { 0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f };
    if (s_e2.have_vp && s_e2.vp[2] > 0.0f && s_e2.vp[3] > 0.0f) {
        const float s = (float)res / (float)VK_SCALE_ONE, sx = s * (float)VK_PACK_ONE / (float)vk_pack_of(rt0);
        vp.x = s_e2.vp[0] * sx; vp.y = s_e2.vp[1] * s; vp.width = s_e2.vp[2] * sx; vp.height = s_e2.vp[3] * s;
    }
    vk_up_shift(P, rt0, &vp.x, &vp.y);   /* mnc */
    VkRect2D sc = { { 0, 0 }, { w, h } };
    if (s_e2.have_sc) {                       /* clamped: Vulkan rejects negative or over-size */
        u32 x0 = vk_px_w(rt0, s_e2.sc[0]) < w ? vk_px_w(rt0, s_e2.sc[0]) : w, y0 = vk_px_h(rt0, s_e2.sc[1]) < h ? vk_px_h(rt0, s_e2.sc[1]) : h;
        u32 x1 = vk_px_w(rt0, s_e2.sc[0] + s_e2.sc[2]), y1 = vk_px_h(rt0, s_e2.sc[1] + s_e2.sc[3]);
        if (x1 > w) x1 = w;
        if (y1 > h) y1 = h;
        sc.offset.x = (int32_t)x0; sc.offset.y = (int32_t)y0;
        sc.extent.width = x1 > x0 ? x1 - x0 : 0; sc.extent.height = y1 > y0 ? y1 - y0 : 0;
    }
    if (fresh || memcmp(&s_bound.vp, &vp, sizeof vp)) pvkCmdSetViewport(s_vk.cmd, 0, 1, &vp);
    if (fresh || memcmp(&s_bound.sc, &sc, sizeof sc)) pvkCmdSetScissor(s_vk.cmd, 0, 1, &sc);
    if (fresh || s_bound.stencil_ref != s_e2.stencil_ref)
        pvkCmdSetStencilReference(s_vk.cmd, VK_STENCIL_FACE_FRONT_AND_BACK, s_e2.stencil_ref & 0xFFu);
    if (fresh || memcmp(s_bound.blend_color, s_e2.blend_color, sizeof s_bound.blend_color))
        pvkCmdSetBlendConstants(s_vk.cmd, s_e2.blend_color);
    if (s_vk.depth_bounds_ok && (fresh || memcmp(s_bound.depth_bounds, s_e2.depth_bounds, sizeof s_bound.depth_bounds)))
        pvkCmdSetDepthBounds(s_vk.cmd, s_e2.depth_bounds[0], s_e2.depth_bounds[1]);
    /* mnc: the slope part of the bias is the depth step from one pixel to the next, times the title's factor.
     * With twice the host pixels for a guest pixel that step is half as big, so the factor grows with
     * it. Without this Midnight Club LA's shadow maps had half their bias at 1440P: sunlit road shadowed
     * itself, in the pattern of the title's shadow filter, a fine grid all over it. */
    const float depth_bias[2] = { s_e2.depth_bias[0], s_e2.depth_bias[1] * (float)res / (float)VK_SCALE_ONE };
    if (fresh || memcmp(s_bound.depth_bias, depth_bias, sizeof s_bound.depth_bias))
        pvkCmdSetDepthBias(s_vk.cmd, depth_bias[0], 0.0f, depth_bias[1]);
    if (fresh || s_bound.set != set || memcmp(s_bound.offsets, set_offsets, sizeof set_offsets))
        pvkCmdBindDescriptorSets(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                 P->cube_mask ? s_e2.split_pipe_layout : s_g.pipe_layout,
                                 0, 1, &set, 2, set_offsets);
    if (fresh || s_bound.vbuf != vbuf || s_bound.voff != voff) pvkCmdBindVertexBuffers(s_vk.cmd, 0, 1, &vbuf, &voff);
    if (fresh) s_bound.ibuf = VK_NULL_HANDLE;
    const int same_indices = s_bound.ibuf == ibuf && s_bound.ioff == ioff;
    s_bound.pipe = pipe; s_bound.set = set; s_bound.vp = vp; s_bound.sc = sc;
    memcpy(s_bound.offsets, set_offsets, sizeof set_offsets);
    s_bound.stencil_ref = s_e2.stencil_ref;
    memcpy(s_bound.blend_color, s_e2.blend_color, sizeof s_bound.blend_color);
    memcpy(s_bound.depth_bounds, s_e2.depth_bounds, sizeof s_bound.depth_bounds);
    memcpy(s_bound.depth_bias, depth_bias, sizeof s_bound.depth_bias);
    s_bound.vbuf = vbuf; s_bound.voff = voff;
    if (ibytes) {
        s_bound.ibuf = ibuf; s_bound.ioff = ioff;
        if (!same_indices) pvkCmdBindIndexBuffer(s_vk.cmd, ibuf, ioff, VK_INDEX_TYPE_UINT32);
        pvkCmdDrawIndexed(s_vk.cmd, index_count, 1, 0, 0, 0);
    } else {
        pvkCmdDraw(s_vk.cmd, vertex_count, 1, 0, 0);
    }
    if (!batched) { pvkCmdEndRenderPass(s_vk.cmd); vk_submit_and_wait(); return 1; }
    /* mnc: a batched draw leaves its pass open for the next one (see above) */
    s_rp.open = 1; s_rp.rp = rp; s_rp.fb = fb; s_rp.w = w; s_rp.h = h;
    vk_up_recorded(topology, stride, mesh && !later, vbuf, voff, vertex_count, ibytes ? ibuf : VK_NULL_HANDLE, ioff, index_count, depth_bias);   /* mnc */
    s_eb.draws++;
    if (++s_eb_pending >= s_eb.max_draws && !later) vk_eng_flush_async();
    return 1;
}

/* mnc: a draw that puts the scene on show reads the upscaled one, if there is one. */
static int vk_eng_draw_record(rsx_topology topology, const void* vertices, u32 vertex_count,
                              u32 stride, const u32* indices, u32 index_count, rsx_be_vertex_space* later,
                              const rsx_be_mesh* mesh)
{
    u32 was = 0;
    const u32 unit = s_e2.pipeline ? vk_up_before_draw(&s_epipe[s_e2.pipeline - 1], &was) : 0;
    const int result = vk_eng_draw_record_now(topology, vertices, vertex_count, stride, indices, index_count, later, mesh);
    if (unit) s_e2.tex[unit - 1u] = was;
    return result;
}

static void vk_eng_draw(void* user, rsx_topology topology, const void* vertices, u32 vertex_count,
                        u32 stride, const u32* indices, u32 index_count)
{
    (void)user;
    vk_eng_draw_record(topology, vertices, vertex_count, stride, indices, index_count, NULL, NULL);
}

/* mnc: rsx_draw_backend.draw_mesh */
static int vk_eng_draw_mesh(void* user, const rsx_be_mesh* mesh, rsx_be_vertex_space* moved)
{
    (void)user;
    if (moved) memset(moved, 0, sizeof *moved);
    if (!s_mesh.buf.ptr) return 1;
    return vk_eng_draw_record(RSX_TOPOLOGY_TRIANGLES, (const u8*)s_mesh.buf.ptr + mesh->vertex_offset, mesh->vertex_count,
                              mesh->stride, (const u32*)(const void*)((const u8*)s_mesh.buf.ptr + mesh->index_offset),
                              mesh->index_count, moved, mesh);
}

/* mnc: rsx_draw_backend.draw_later: only inside a batch */
static int vk_eng_draw_later(void* user, rsx_topology topology, u32 max_vertices, u32 stride,
                             u32 index_count, rsx_be_vertex_space* out)
{
    (void)user;
    if (!vk_eb_on()) return 0;
    return vk_eng_draw_record(topology, NULL, max_vertices, stride, NULL, index_count, out, NULL);
}

static void vk_eng_set_submit_hook(void* user, void (*hook)(void))
{
    (void)user;
    s_eng_submit_hook = hook;
}

/* ---- mnc: depth_as_color --------------------------------------------------
 * A Z24S8 depth target read as a linear A8R8G8B8 texture: a deferred renderer
 * rebuilding depth from the bytes of the zeta. Without this hook the engine
 * stores the depth into guest memory for every such read (a wait for the GPU,
 * a conversion on the CPU, then a decode and an upload of the whole texture),
 * several times a frame. Here one fullscreen pass samples the depth target and
 * writes the texels that decode would give, in command order inside the open
 * batch, so nothing waits.
 *
 * The texel is the big-endian zeta word read as A,R,G,B, in an R8G8B8A8
 * target: R = depth bits 15..8, G = bits 7..0, B = 0 (the stencil byte),
 * A = bits 23..16, of round(depth * 0xFFFFFF) taken exactly as the engine's
 * double-precision store takes it. A float holds depth = m * 2^-s with a
 * 24-bit m, so depth * (2^24 - 1) = (m * 2^24 - m) * 2^-s; split at bit 24
 * that is ((m - 1) * 2^24 + (2^24 - m)) * 2^-s, and adding half and shifting
 * needs only 32-bit integers: the low part is under 2^24 and cannot carry,
 * except when no bits are shifted out of the high part (depth in [0.5, 1)),
 * where it rounds up only for depth = 0.5.
 *
 * Each depth target keeps ONE converted texture per size (the engine gets the
 * same handle back on every request and keeps it), refilled each time: its
 * views, its framebuffer and its descriptor set stay as they are, so a
 * conversion is a render pass of one triangle and nothing else. The set of a
 * slot is written only when the slot is taken, after a full flush, never
 * under a batch that uses it.
 *
 * DEPTH16 of a Z16 zeta reports 0 (R16 is not a format the passes here render
 * into); the engine then stores through guest memory as before.
 * PS3RECOMP_VK_DEPTH_AS_COLOR=0 turns the hook off. */
#define VK_DAC_MAX 8

static const char* const kVkDacVertexHLSL =
    "float4 main(uint vid : SV_VertexID) : SV_Position\n"
    "{\n"
    "    const float2 p = float2(float((vid << 1) & 2u), float(vid & 2u));\n"
    "    return float4(p * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";

static const char* const kVkDacFragmentHLSL =
    "Texture2D<float> dac_depth : register(t0);\n"
    "float4 main(float4 pos : SV_Position) : SV_Target\n"
    "{\n"
    "    const float d = dac_depth.Load(int3(int2(pos.xy), 0));\n"
    "    uint v = 0u;\n"
    "    if (d >= 1.0) {\n"
    "        v = 0xFFFFFFu;\n"
    "    } else if (d > 0.0) {\n"
    "        const uint bits = asuint(d);\n"
    "        const uint exponent = bits >> 23;\n"
    "        const uint fraction = bits & 0x7FFFFFu;\n"
    "        const uint high = (fraction | 0x800000u) - 1u;\n"
    "        if (exponent == 126u) {\n"
    "            v = high + (fraction == 0u ? 1u : 0u);\n"
    "        } else if (exponent >= 102u && exponent < 126u) {\n"
    "            const uint shift = 126u - exponent;\n"
    "            v = (high + (1u << (shift - 1u))) >> shift;\n"
    "        }\n"
    "    }\n"
    "    return float4(float((v >> 8) & 0xFFu), float(v & 0xFFu), 0.0, float(v >> 16)) / 255.0;\n"
    "}\n";

static struct {
    int                   state;        /* 0 not tried yet, 1 ready, -1 cannot */
    VkRenderPass          rp;           /* one R8G8B8A8 attachment, nothing loaded */
    VkDescriptorSetLayout set_layout;   /* the depth texture at register t0 */
    VkPipelineLayout      pipe_layout;
    VkDescriptorPool      pool;
    VkPipeline            pipe;
    struct {
        u32             conv;           /* the converted texture's handle, 0 = slot free */
        u32             depth;          /* the depth target it is made from */
        VkImageView     depth_view;     /* that target's depth aspect alone */
        VkFramebuffer   fb;             /* the converted texture as an attachment */
        VkDescriptorSet set;            /* stays with the slot; names depth_view */
        int             fresh;          /* the image is still in UNDEFINED layout */
    } e[VK_DAC_MAX];
} s_dac;

/* Nonzero when the depth format can be sampled; depth targets are then created
 * with SAMPLED usage so the conversion pass can read them. */
static int vk_depth_sampled_ok(void)
{
    VkFormatProperties fp;
    pvkGetPhysicalDeviceFormatProperties(s_vk.phys, s_vk.depth_format, &fp);
    return (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;
}

/* Destroys what every slot shares. The device is idle and no slot is in use. */
static void vk_dac_destroy_shared(void)
{
    if (s_dac.pipe)        pvkDestroyPipeline(s_vk.device, s_dac.pipe, NULL);
    if (s_dac.pipe_layout) pvkDestroyPipelineLayout(s_vk.device, s_dac.pipe_layout, NULL);
    if (s_dac.pool)        pvkDestroyDescriptorPool(s_vk.device, s_dac.pool, NULL);   /* and the sets */
    if (s_dac.set_layout)  pvkDestroyDescriptorSetLayout(s_vk.device, s_dac.set_layout, NULL);
    if (s_dac.rp)          pvkDestroyRenderPass(s_vk.device, s_dac.rp, NULL);
    s_dac.pipe = VK_NULL_HANDLE; s_dac.pipe_layout = VK_NULL_HANDLE; s_dac.pool = VK_NULL_HANDLE;
    s_dac.set_layout = VK_NULL_HANDLE; s_dac.rp = VK_NULL_HANDLE;
}

/* Builds the pass, the pipeline and one descriptor set per slot, once.
 * Returns 0 when ready. Any failure leaves the hook off for the run. */
static int vk_dac_build(void)
{
    const char* e = getenv("PS3RECOMP_VK_DEPTH_AS_COLOR");
    if (e && *e == '0') return -1;
    /* The conversion reads 32-bit float depth, like depth_readback. */
    if ((s_vk.depth_format != VK_FORMAT_D32_SFLOAT && s_vk.depth_format != VK_FORMAT_D32_SFLOAT_S8_UINT) ||
        !vk_depth_sampled_ok())
        return -1;

    VkAttachmentDescription att = {
        .format = VK_FORMAT_R8G8B8A8_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT,
        /* The triangle covers every texel: nothing to load. */
        .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL };
    VkAttachmentReference cref = { 0, VK_IMAGE_LAYOUT_GENERAL };
    VkSubpassDescription sub = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                 .colorAttachmentCount = 1, .pColorAttachments = &cref };
    VkRenderPassCreateInfo rci = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                   .attachmentCount = 1, .pAttachments = &att,
                                   .subpassCount = 1, .pSubpasses = &sub };
    if (pvkCreateRenderPass(s_vk.device, &rci, NULL, &s_dac.rp) != VK_SUCCESS) return -1;

    /* register(t0) is binding RSX_SPIRV_TEXTURE_BINDING (the translator's contract). */
    VkDescriptorSetLayoutBinding bind = { RSX_SPIRV_TEXTURE_BINDING, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1,
                                          VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    VkDescriptorSetLayoutCreateInfo lci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                            .bindingCount = 1, .pBindings = &bind };
    if (pvkCreateDescriptorSetLayout(s_vk.device, &lci, NULL, &s_dac.set_layout) != VK_SUCCESS) return -1;
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                        .setLayoutCount = 1, .pSetLayouts = &s_dac.set_layout };
    if (pvkCreatePipelineLayout(s_vk.device, &plci, NULL, &s_dac.pipe_layout) != VK_SUCCESS) return -1;
    VkDescriptorPoolSize psz = { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DAC_MAX };
    VkDescriptorPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                       .maxSets = VK_DAC_MAX, .poolSizeCount = 1, .pPoolSizes = &psz };
    if (pvkCreateDescriptorPool(s_vk.device, &pci, NULL, &s_dac.pool) != VK_SUCCESS) return -1;
    for (u32 i = 0; i < VK_DAC_MAX; i++) {
        VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                            .descriptorPool = s_dac.pool, .descriptorSetCount = 1,
                                            .pSetLayouts = &s_dac.set_layout };
        if (pvkAllocateDescriptorSets(s_vk.device, &dai, &s_dac.e[i].set) != VK_SUCCESS) return -1;
    }

    VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
    if (vk_eng_translate(kVkDacVertexHLSL, RSX_SHADER_STAGE_VERTEX, &vs)) return -1;
    if (vk_eng_translate(kVkDacFragmentHLSL, RSX_SHADER_STAGE_FRAGMENT, &fs)) {
        pvkDestroyShaderModule(s_vk.device, vs, NULL);
        return -1;
    }
    VkPipelineShaderStageCreateInfo st[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main" } };
    /* No vertex buffers: the three corners come from the vertex index. */
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkPipelineViewportStateCreateInfo vps = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .scissorCount = 1 };
    VkPipelineRasterizationStateCreateInfo ras = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineColorBlendAttachmentState cba = {
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                          VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT };
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &cba };
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dy = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2, .pDynamicStates = dyn };
    VkGraphicsPipelineCreateInfo gci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vps, .pRasterizationState = &ras, .pMultisampleState = &ms,
        .pColorBlendState = &cb, .pDynamicState = &dy,
        .layout = s_dac.pipe_layout, .renderPass = s_dac.rp, .subpass = 0 };
    const VkResult made = pvkCreateGraphicsPipelines(s_vk.device, VK_NULL_HANDLE, 1, &gci, NULL, &s_dac.pipe);
    pvkDestroyShaderModule(s_vk.device, vs, NULL);
    pvkDestroyShaderModule(s_vk.device, fs, NULL);
    return made == VK_SUCCESS ? 0 : -1;
}

/* Frees slot i's view and framebuffer; its descriptor set stays with the slot.
 * Waits for the GPU first: an open batch may still draw with them. */
static void vk_dac_slot_free(u32 i)
{
    vk_rp_close();
    vk_eng_flush();
    if (s_dac.e[i].fb)         pvkDestroyFramebuffer(s_vk.device, s_dac.e[i].fb, NULL);
    if (s_dac.e[i].depth_view) pvkDestroyImageView(s_vk.device, s_dac.e[i].depth_view, NULL);
    const VkDescriptorSet keep = s_dac.e[i].set;
    memset(&s_dac.e[i], 0, sizeof s_dac.e[i]);
    s_dac.e[i].set = keep;
}

/* An engine object is being released (vk_eng_release): drop every slot made
 * from it (a depth target) or holding it (a converted texture). A converted
 * texture whose depth target went first stays the engine's to release; it is
 * an ordinary image by then. */
static void vk_dac_forget(u32 handle)
{
    for (u32 i = 0; i < VK_DAC_MAX; i++)
        if (s_dac.e[i].conv && (s_dac.e[i].conv == handle || s_dac.e[i].depth == handle))
            vk_dac_slot_free(i);
}

/* Engine shutdown, after every object was released. */
static void vk_dac_shutdown(void)
{
    for (u32 i = 0; i < VK_DAC_MAX; i++)
        if (s_dac.e[i].conv) vk_dac_slot_free(i);
    vk_dac_destroy_shared();
    memset(&s_dac, 0, sizeof s_dac);
}

/* Takes slot i for depth target "depth" at w x h: the converted texture (an
 * engine COLOR object, marked so it is never bound as a target), a view of
 * the depth aspect, a framebuffer, and the slot's set written to that view.
 * Returns 0 on success; on failure the slot is left free. */
static int vk_dac_slot_take(void* user, u32 i, u32 depth, u32 w, u32 h)
{
    /* The slot's set is rewritten below: no batch may still use it. */
    vk_rp_close();
    vk_eng_flush();
    const u32 hd = vk_eng_alloc();
    if (!hd) return -1;
    vk_eng_obj* o = &s_eobj[hd];
    const u32 s = vk_scale_of(&s_eobj[depth]), pw = vk_px_w(&s_eobj[depth], w), ph = vk_px_h(&s_eobj[depth], h);
    if (vk_create_image(&o->im, VK_FORMAT_R8G8B8A8_UNORM, pw, ph,
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) {
        vk_destroy_image(&o->im);
        memset(o, 0, sizeof *o);
        return -1;
    }
    o->kind = VK_ENG_COLOR; o->snapshot = VK_ENG_SNAPSHOT_DEPTH;
    o->fmt = VK_FORMAT_R8G8B8A8_UNORM; o->bpp = 4; o->w = w; o->h = h; o->scale = s; o->pack = s_eobj[depth].pack;

    VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = s_eobj[depth].im.img,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = s_vk.depth_format,
        /* Depth alone: a view of depth and stencil together cannot be sampled. */
        .subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 } };
    VkFramebufferCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                    .renderPass = s_dac.rp, .attachmentCount = 1, .pAttachments = &o->im.view,
                                    .width = pw, .height = ph, .layers = 1 };
    if (pvkCreateImageView(s_vk.device, &vci, NULL, &s_dac.e[i].depth_view) != VK_SUCCESS ||
        pvkCreateFramebuffer(s_vk.device, &fci, NULL, &s_dac.e[i].fb) != VK_SUCCESS) {
        s_dac.e[i].conv = hd;           /* so the release below frees the slot too */
        vk_eng_release(user, hd);
        return -1;
    }
    VkDescriptorImageInfo ii = { VK_NULL_HANDLE, s_dac.e[i].depth_view, VK_IMAGE_LAYOUT_GENERAL };
    VkWriteDescriptorSet wr = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s_dac.e[i].set,
                                .dstBinding = RSX_SPIRV_TEXTURE_BINDING, .descriptorCount = 1,
                                .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &ii };
    pvkUpdateDescriptorSets(s_vk.device, 1, &wr, 0, NULL);
    s_dac.e[i].conv = hd; s_dac.e[i].depth = depth; s_dac.e[i].fresh = 1;
    return 0;
}

/* rsx_draw_backend.depth_as_color. The top-left w x h of depth target "depth"
 * as the texels its zeta bytes decode to; see the block comment above.
 * Returns the converted texture (the same handle for the same target and
 * size), or 0 for the engine's store through guest memory. */
static u32 vk_eng_depth_as_color(void* user, u32 depth, u32 w, u32 h, u32 rsx_fmt)
{
    const vk_eng_obj* z = vk_eng_get(depth, VK_ENG_DEPTH);
    if (!z || rsx_fmt != RSX_TEX_FMT_A8R8G8B8 || !w || !h || w > z->w || h > z->h) return 0;
    if (!s_dac.state) {
        s_dac.state = vk_dac_build() ? -1 : 1;
        if (s_dac.state < 0) {
            vk_dac_destroy_shared();
            VK_LOG("engine: depth read as colour goes through guest memory (no conversion pass)\n");
        } else {
            VK_LOG("engine: depth read as colour converts on the GPU\n");
        }
    }
    if (s_dac.state < 0) return 0;

    const u32 s = vk_scale_of(z), pw = vk_px_w(z, w), ph = vk_px_h(z, h);
    int at = -1, spare = -1;
    for (u32 i = 0; i < VK_DAC_MAX; i++) {
        if (!s_dac.e[i].conv) { if (spare < 0) spare = (int)i; continue; }
        if (s_dac.e[i].depth == depth && s_eobj[s_dac.e[i].conv].w == w && s_eobj[s_dac.e[i].conv].h == h &&
            vk_scale_of(&s_eobj[s_dac.e[i].conv]) == s && vk_pack_of(&s_eobj[s_dac.e[i].conv]) == vk_pack_of(z)) {
            at = (int)i;
            break;
        }
    }
    if (at < 0) {
        if (spare < 0 || vk_dac_slot_take(user, (u32)spare, depth, w, h)) return 0;
        at = spare;
    }
    const VkImage conv_img = s_eobj[s_dac.e[at].conv].im.img;

    /* Into the open batch when there is one, like a depth snapshot: after the
     * draws that wrote the depth, before the draws that sample the result. */
    const int batch = vk_eb_active();
    if (!(batch && s_eb_pending) && vk_begin()) return 0;
    vk_cmd_after_everything(s_vk.cmd);
    if (s_dac.e[at].fresh) {
        vk_barrier_image(conv_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
        s_dac.e[at].fresh = 0;
    }
    VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                  .renderPass = s_dac.rp, .framebuffer = s_dac.e[at].fb,
                                  .renderArea = { { 0, 0 }, { pw, ph } } };
    vk_gt_mark("depth as colour", pw, ph);   /* mnc */
    pvkCmdBeginRenderPass(s_vk.cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    pvkCmdBindPipeline(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_dac.pipe);
    VkViewport vp = { 0.0f, 0.0f, (float)pw, (float)ph, 0.0f, 1.0f };
    VkRect2D sc = { { 0, 0 }, { pw, ph } };
    pvkCmdSetViewport(s_vk.cmd, 0, 1, &vp);
    pvkCmdSetScissor(s_vk.cmd, 0, 1, &sc);
    pvkCmdBindDescriptorSets(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_dac.pipe_layout,
                             0, 1, &s_dac.e[at].set, 0, NULL);
    pvkCmdDraw(s_vk.cmd, 3, 1, 0, 0);
    pvkCmdEndRenderPass(s_vk.cmd);
    /* The texels, made visible to whatever samples them next. */
    vk_barrier_image(conv_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    if (batch) {
        const u32 conv = s_dac.e[at].conv;
        vk_eb_recorded();
        return conv;
    }
    return vk_submit_and_wait() ? 0 : s_dac.e[at].conv;
}

#include "rsx_vk_antialias.h"   /* mnc */
#include "rsx_vk_upscale.h"     /* mnc */
#include "rsx_vk_notice.h"      /* mnc */

static const rsx_draw_backend s_vk_engine_backend = {
    .user                 = NULL,
    .init                 = vk_eng_init,
    .shutdown             = vk_eng_shutdown,
    .submit_and_wait      = vk_eng_submit_and_wait,
    .readback_later       = vk_eng_readback_later,
    .texture_create       = vk_eng_texture_create,
    .texture_upload       = vk_eng_texture_upload,
    .texture_create_beside = vk_eng_texture_create_beside,
    .texture_upload_beside = vk_eng_texture_upload_beside,
    .texture_release_beside = vk_eng_texture_release_beside,
    .pipeline_prepare     = vk_eng_pipeline_prepare,
    .texture_release      = vk_eng_texture_release,
    .color_target_create  = vk_eng_color_target_create,
    .color_target_release = vk_eng_color_target_release,
    .surface_view         = vk_eng_surface_view,
    .surface_view_known   = vk_eng_surface_view_known,
    .depth_target_create  = vk_eng_depth_target_create,
    .depth_target_release = vk_eng_depth_target_release,
    .depth_snapshot       = vk_eng_depth_snapshot,
    .depth_view           = vk_eng_depth_view,       /* mnc */
    .depth_as_color       = vk_eng_depth_as_color,   /* mnc */
    .color_snapshot       = vk_eng_color_snapshot,
    .color_corner         = vk_eng_color_corner,     /* mnc */
    .target_scale         = vk_eng_target_scale,
    .target_samples       = vk_eng_target_samples,
    .take_settings        = vk_eng_take_settings,
    .target_outdated      = vk_eng_target_outdated,
    .pipeline_create      = vk_eng_pipeline_create,
    .pipeline_release     = vk_eng_pipeline_release,
    .bind_targets         = vk_eng_bind_targets,
    .bind_pipeline        = vk_eng_bind_pipeline,
    .bind_vs_constants    = vk_eng_bind_vs_constants,
    .bind_vs_constants_runs = vk_eng_bind_vs_constants_runs,   /* mnc */
    .bind_ps_constants    = vk_eng_bind_ps_constants,
    .bind_textures        = vk_eng_bind_textures,
    .bind_vertex_textures = vk_eng_bind_vertex_textures,
    .set_viewport         = vk_eng_set_viewport,
    .set_scissor          = vk_eng_set_scissor,
    .set_stencil_ref      = vk_eng_set_stencil_ref,
    .set_depth_bounds     = vk_eng_set_depth_bounds,
    .set_depth_bias       = vk_eng_set_depth_bias,
    .set_blend_color      = vk_eng_set_blend_color,
    .draw                 = vk_eng_draw,
    .vertex_space         = vk_eng_vertex_space,
    .draw_later           = vk_eng_draw_later,         /* mnc */
    .set_submit_hook      = vk_eng_set_submit_hook,
    .mesh_space           = vk_eng_mesh_space,         /* mnc */
    .draw_mesh            = vk_eng_draw_mesh,
    .mesh_reset           = vk_eng_mesh_reset,
    .clear_color          = vk_eng_clear_color,
    .clear_depth_stencil  = vk_eng_clear_depth_stencil,
    .clear_color_rect     = vk_eng_clear_color_rect,   /* mnc */
    .clear_depth_stencil_rect = vk_eng_clear_depth_stencil_rect,
    .present              = vk_eng_present,
    .readback             = vk_eng_readback,
    .depth_readback       = vk_eng_depth_readback,
    .color_target_write   = vk_eng_color_target_write,
    /* Every draw and every upload submits and waits, so an upload runs after
     * each earlier draw that sampled the old bytes has completed. */
    .texture_upload_ordered = 1,
};

static rsx_backend s_vulkan_backend = {
    .userdata           = &s_vk,
    .set_render_target  = vk_cb_track_state,
    .set_vertex_attribs = vk_cb_track_state,
    .set_depth_stencil  = vk_cb_track_state,
    .clear              = vk_cb_clear,
    .draw_arrays        = vk_cb_draw_arrays,
    .draw_indexed       = vk_cb_draw_indexed,
    .bind_texture       = vk_cb_bind_texture,
    .present            = vk_cb_present,
};

/* ---------------------------------------------------------------------------
 * Public entry points
 * -------------------------------------------------------------------------*/
/* mnc: switches on what FSR 3.1 asks for (rsx_fsr3_create): features go into `want` and into the chain that is
 * returned (NULL: nothing to chain), extensions are added to `exts`. s_vk.upscaler_ok says whether it is all
 * there. The upscaler asks the device what it can do and takes that for switched on, so its two extras,
 * 16 bit floats and the choice of the subgroup size, have to be on wherever the device has them. */
static const void* vk_upscaler_features(u32 api, const VkPhysicalDeviceFeatures* have, VkPhysicalDeviceFeatures* want,
                                        const char** exts, u32* ext_count)
{
    s_vk.upscaler_ok = 0;
#ifdef PS3RECOMP_FSR3
    VkPhysicalDeviceProperties device;
    pvkGetPhysicalDeviceProperties(s_vk.phys, &device);
    const PFN_vkGetPhysicalDeviceFeatures2 get =
        (PFN_vkGetPhysicalDeviceFeatures2)pvkGetInstanceProcAddr(s_vk.instance, "vkGetPhysicalDeviceFeatures2");
    if (api < VK_API_VERSION_1_2 || device.apiVersion < VK_API_VERSION_1_2 || !get ||
        !have->shaderStorageImageWriteWithoutFormat || !have->shaderStorageImageExtendedFormats)
        return NULL;
    static VkPhysicalDeviceSubgroupSizeControlFeaturesEXT subgroups;
    static VkPhysicalDeviceShaderFloat16Int8Features small;
    subgroups = (VkPhysicalDeviceSubgroupSizeControlFeaturesEXT){
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES_EXT };
    small = (VkPhysicalDeviceShaderFloat16Int8Features){
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES };
    void* chain = NULL;
    if (vk_has_device_extension(s_vk.phys, VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME)) {
        exts[(*ext_count)++] = VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME;
        chain = &subgroups;
    }
    if (vk_has_device_extension(s_vk.phys, VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME)) {
        exts[(*ext_count)++] = VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME;
        small.pNext = chain;
        chain = &small;
    }
    VkPhysicalDeviceFeatures2 all = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = chain };
    get(s_vk.phys, &all);   /* fills the chain with what there is: exactly that is switched on */
    want->shaderStorageImageWriteWithoutFormat = VK_TRUE;
    want->shaderStorageImageExtendedFormats = VK_TRUE;
    want->shaderInt16 = have->shaderInt16;
    s_vk.upscaler_ok = 1;
    return chain;
#else
    (void)api; (void)have; (void)want; (void)exts; (void)ext_count;
    return NULL;
#endif
}

static int vk_init_all(u32 width, u32 height, const char* title)
{
    vk_rp_close();   /* mnc: end a merged render pass first (vk_eng_draw) */
    pthread_mutex_init(&s_vk.queue_mu, NULL);
    pthread_mutex_init(&s_vk.present_mu, NULL);
    s_vk.width  = width  ? width  : 1280;
    s_vk.height = height ? height : 720;
    s_vk.dump_path = getenv("PS3RECOMP_VK_DUMP");
    /* Writing a full frame to disk on every present costs more than the
     * present itself and slows a title enough to change what it does; a
     * live title wants one now and then, not all of them. */
    { const char* e = getenv("PS3RECOMP_VK_DUMP_EVERY");
      s_vk.dump_every = (e && atoi(e) > 0) ? (u32)atoi(e) : 1; }
    { const char* e = getenv("PS3RECOMP_VK_FPS");
      s_vk.fps_on = e && !strcmp(e, "1");
      metal_frame_rate_reset(&s_vk.fps, vk_now_seconds()); }

    vk_window_open(title);           /* no-op unless PS3RECOMP_VK_WINDOW is set */
    if (vk_load_library()) return -1;

    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                              .pApplicationName = "mnc-la-ps3recomp", .pEngineName = "ps3recomp RSX",
                              .apiVersion = VK_API_VERSION_1_0 };
    /* mnc: the upscaler's shaders are Vulkan 1.2; a loader without this function knows only 1.0 */
    { PFN_vkEnumerateInstanceVersion version = (PFN_vkEnumerateInstanceVersion)pvkGetInstanceProcAddr(NULL, "vkEnumerateInstanceVersion");
      u32 known = 0;
      if (version && version(&known) == VK_SUCCESS && known >= VK_API_VERSION_1_2) app.apiVersion = VK_API_VERSION_1_2; }
    VkInstanceCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                                .pApplicationInfo = &app };
    if (s_vk.windowed) {
        ci.enabledExtensionCount   = s_vk.inst_ext_count;
        ci.ppEnabledExtensionNames = s_vk.inst_exts;
    }
    VkResult ir = pvkCreateInstance(&ci, NULL, &s_vk.instance);
    if (ir != VK_SUCCESS && s_vk.windowed) {
        vk_window_drop("vkCreateInstance with the surface extensions failed");
        ci.enabledExtensionCount = 0;
        ci.ppEnabledExtensionNames = NULL;
        ir = pvkCreateInstance(&ci, NULL, &s_vk.instance);
    }
    if (ir != VK_SUCCESS) { VK_LOG("vkCreateInstance failed (VkResult %d)\n", (int)ir); return -1; }
    if (vk_load_instance_functions()) return -1;
    if (s_vk.windowed) {
        if (vk_load_wsi_instance_functions()) {
            vk_window_drop("the driver has no surface functions");
        } else if (vk_create_window_surface()) {
            char why[256];
            snprintf(why, sizeof why, "window surface creation failed: %s", vk_window_error());
            vk_window_drop(why);
        }
    }
    if (vk_pick_device()) {
        if (!s_vk.windowed) return -1;
        vk_window_drop("no device can present to the window");
        if (vk_pick_device()) return -1;
    }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                    .queueFamilyIndex = s_vk.queue_family,
                                    .queueCount = 1, .pQueuePriorities = &prio };
    const char* dev_exts[4];   /* mnc: not only the swapchain */
    u32 dev_ext_count = 0;
    if (s_vk.windowed) dev_exts[dev_ext_count++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    /* DXT (BC1-3) is how PS3 titles ship most textures; Vulkan gates it
     * behind a feature, enabled only when the device reports it. */
    VkPhysicalDeviceFeatures have, want;
    memset(&want, 0, sizeof want);
    pvkGetPhysicalDeviceFeatures(s_vk.phys, &have);
    want.textureCompressionBC = have.textureCompressionBC;
    /* User clip planes (rsx_vp_apply_user_clip) write ClipDistance. */
    want.shaderClipDistance = have.shaderClipDistance;
    s_vk.bc_ok = have.textureCompressionBC ? 1 : 0;
    /* The depth bounds test: a deferred renderer bounds its light pass to
     * the geometry and its sky to the far plane with it. Optional in
     * Vulkan; without it the test stays off, as before. */
    /* mnc: PS3RECOMP_ANISOTROPY=<2 to 16>: ground and walls seen at a flat angle stay sharp. Off unless set. */
    want.samplerAnisotropy = s_vk.can_anisotropy = have.samplerAnisotropy;
    rsx_vulkan_backend_set_anisotropy(vk_env_number("PS3RECOMP_ANISOTROPY"));
    s_vk.anisotropy = s_vk.can_anisotropy ? rsx_vulkan_backend_anisotropy() : 1u;
    want.depthBounds = have.depthBounds;
    s_vk.depth_bounds_ok = have.depthBounds ? 1 : 0;
    /* SET_ZMIN_MAX_CONTROL's depth clamp (rs->depth_clamp). Optional too;
     * without it such draws are clipped, as before. */
    want.depthClamp = have.depthClamp;
    s_vk.depth_clamp_ok = have.depthClamp ? 1 : 0;
    /* Per-target colour mask and blend enable (an MRT set's targets B..D
     * have their own); without it every target takes target A's. */
    want.independentBlend = have.independentBlend;
    s_vk.indep_blend_ok = have.independentBlend ? 1 : 0;
    VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                               .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci,
                               .pEnabledFeatures = &want };
    const void* const upscaler = vk_upscaler_features(app.apiVersion, &have, &want, dev_exts, &dev_ext_count);   /* mnc */
    dci.pNext = vk_fixed_clock_features(upscaler, dev_exts, &dev_ext_count);
    dci.enabledExtensionCount = dev_ext_count;
    dci.ppEnabledExtensionNames = dev_ext_count ? dev_exts : NULL;
    VK_CHECK(pvkCreateDevice(s_vk.phys, &dci, NULL, &s_vk.device), "vkCreateDevice");
    if (vk_load_device_functions()) return -1;
    vk_fixed_clock_take();   /* mnc */
    { VkPhysicalDeviceProperties device;   /* mnc: PS3RECOMP_VK_SRGB_VIEWS=0: never */
      const char* const e = getenv("PS3RECOMP_VK_SRGB_VIEWS");
      pvkGetPhysicalDeviceProperties(s_vk.phys, &device);
      s_vk.srgb_views_ok = app.apiVersion >= VK_API_VERSION_1_2 && device.apiVersion >= VK_API_VERSION_1_2 && !(e && *e == '0'); }
    if (s_vk.windowed && vk_load_wsi_device_functions())
        vk_window_drop("the driver has no swapchain functions");
    pvkGetDeviceQueue(s_vk.device, s_vk.queue_family, 0, &s_vk.queue);

    VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                    .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                    .queueFamilyIndex = s_vk.queue_family };
    VK_CHECK(pvkCreateCommandPool(s_vk.device, &pci, NULL, &s_vk.pool), "vkCreateCommandPool");
    VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                        .commandPool = s_vk.pool,
                                        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                        .commandBufferCount = 1 };
    VK_CHECK(pvkAllocateCommandBuffers(s_vk.device, &cai, &s_vk.cmd), "vkAllocateCommandBuffers");
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VK_CHECK(pvkCreateFence(s_vk.device, &fci, NULL, &s_vk.fence), "vkCreateFence");
    /* The present's own (see vk_state). */
    VK_CHECK(pvkCreateCommandPool(s_vk.device, &pci, NULL, &s_vk.present_pool), "vkCreateCommandPool");
    cai.commandPool = s_vk.present_pool;
    cai.commandBufferCount = VK_PRESENT_SLOTS;
    VK_CHECK(pvkAllocateCommandBuffers(s_vk.device, &cai, s_vk.present_cmds), "vkAllocateCommandBuffers");
    cai.commandBufferCount = 1;
    for (u32 i = 0; i < VK_PRESENT_SLOTS; i++)
        VK_CHECK(pvkCreateFence(s_vk.device, &fci, NULL, &s_vk.present_fences[i]), "vkCreateFence");
    s_vk.present_slot = 0;
    s_vk.present_cmd = s_vk.present_cmds[0];
    s_vk.present_fence = s_vk.present_fences[0];
    VK_CHECK(pvkCreateFence(s_vk.device, &fci, NULL, &s_vk.window_fence), "vkCreateFence");

    if (vk_pick_depth_format()) return -1;
    vk_res_scale_init();
    rsx_vulkan_backend_set_antialias(vk_env_number_or("PS3RECOMP_ANTIALIAS", RSX_VULKAN_ANTIALIAS_OFF));
    rsx_vulkan_backend_set_vsync(vk_env_number("PS3RECOMP_VSYNC") != 0u);
    s_vsync = rsx_vulkan_backend_vsync();
    rsx_vulkan_backend_set_fps_limit(vk_env_number_or("PS3RECOMP_FPS_LIMIT", 0u));
    if (vk_create_offscreen()) return -1;
    if (vk_create_image(&s_vk.depth, s_vk.depth_format, s_vk.width, s_vk.height,
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, s_vk.depth_aspect)) return -1;
    if (vk_create_render_pass()) return -1;
    if (vk_create_pipeline_objects()) return -1;
    if (vk_guest_init()) {
        VK_LOG("guest programs: setup failed, fixed-function path only\n");
        vk_guest_shutdown();
    }

    /* Both targets UNDEFINED -> GENERAL once. Colour starts opaque black so a
     * present before the first clear reads defined memory; depth starts at
     * the FAR plane, not zero -- zero is the near plane, and a guest that
     * enables LESS before its first depth clear would draw nothing (the
     * null backend makes the same choice). */
    if (vk_begin()) return -1;
    vk_blank_offscreen();   /* mnc: a new render resolution needs that too */
    vk_barrier_image(s_vk.depth.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_UNDEFINED);
    VkClearDepthStencilValue far_plane = { 1.0f, 0 };
    VkImageSubresourceRange dr = { s_vk.depth_aspect, 0, 1, 0, 1 };
    pvkCmdClearDepthStencilImage(s_vk.cmd, s_vk.depth.img, VK_IMAGE_LAYOUT_GENERAL, &far_plane, 1, &dr);
    if (vk_submit_and_wait()) return -1;

    if (s_vk.windowed) {
        VkSemaphoreCreateInfo semi = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        if (pvkCreateSemaphore(s_vk.device, &semi, NULL, &s_vk.sem_acquire) != VK_SUCCESS ||
            vk_create_swapchain())
            vk_window_drop("the swapchain could not be created");
    }
    return 0;
}

int rsx_vulkan_backend_init(u32 width, u32 height, const char* title)
{
    memset(&s_vk, 0, sizeof s_vk);
    if (vk_init_all(width, height, title)) {
        rsx_vulkan_backend_shutdown();
        return -1;
    }
    /* One path at a time: the FIFO walker feeds both the rsx_state vtable
     * and the register-file engine, so registering both would record every
     * draw twice (the rule the Metal backend's init follows).
     *
     * With guest programs on, the engine is the default -- as it became
     * Metal's once every host mode passed through it. It builds every
     * pipeline from the guest's programs, so without them it has nothing to
     * draw with, and the vtable's fixed-function path stays the default.
     * Either way PS3RECOMP_RSX_ENGINE=dispatch|vtable overrides. */
    rsx_draw_engine_set_backend(&s_vk_engine_backend);
    rsx_draw_engine_set_default(s_g.on ? 1 : 0);
    if (rsx_draw_engine_enabled() && rsx_draw_engine_init(s_vk.width, s_vk.height) == 0)
        s_vk.eng_active = 1;
    else
        rsx_set_backend(&s_vulkan_backend);
    if (!s_vk.eng_active) s_res_scale = VK_SCALE_ONE;   /* mnc: the other path draws at the guest's size */
    if (s_res_scale > VK_SCALE_ONE) VK_LOG("render resolution: %u%% in each direction\n", s_res_scale);
    VK_LOG("%s path\n", s_vk.eng_active ? "register-file draw engine" : "vtable");
    /* PS3RECOMP_RSX_PRESENT_THREAD has a Vulkan half on the engine path only
     * (vk_pt_start, from vk_eng_init). */
    if (!s_vk.eng_active && rsx_present_thread_requested())
        rsx_present_thread_unsupported("vulkan", "the vtable path");
    VK_LOG("offscreen target %ux%u ready, depth format %d (%s)\n",
           s_vk.width, s_vk.height, (int)s_vk.depth_format, title ? title : "");
    return 0;
}

static double vk_hold_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

void rsx_vulkan_backend_shutdown(void)
{
    rsx_vulkan_backend_present_finish();   /* a host that began one and quit */
    if (s_vk.fps_on) {
        pthread_mutex_lock(&s_vk.present_mu);
        vk_fps_report(1);
        s_vk.fps_on = 0;
        pthread_mutex_unlock(&s_vk.present_mu);
    }
    if (rsx_get_backend() == &s_vulkan_backend) rsx_set_backend(NULL);
    if (s_vk.eng_active) { rsx_draw_engine_shutdown(); s_vk.eng_active = 0; }
    rsx_draw_engine_set_backend(NULL);
    if (s_vk.windowed && s_vk.swapchain && s_vk.presented && s_vk.hold_seconds > 0.0) {
        VK_LOG("holding the last frame on screen for %.1f s "
               "(Esc or closing the window ends it early)\n", s_vk.hold_seconds);
        const double end = vk_hold_now() + s_vk.hold_seconds;
        while (s_vk.windowed && vk_hold_now() < end) {
            if (rsx_vulkan_backend_pump_messages() != 0) break;
            vk_present_window();         /* FIFO: paced by the display */
        }
    }
    if (s_vk.windowed || s_vk.window) vk_window_drop(NULL);
    if (s_vk.device) {
        vk_device_idle();
        vk_guest_shutdown();
        for (int i = 0; i < VK_PIPELINE_SLOTS; i++)
            if (s_vk.pipelines[i]) pvkDestroyPipeline(s_vk.device, s_vk.pipelines[i], NULL);
        if (s_vk.pipe_layout) pvkDestroyPipelineLayout(s_vk.device, s_vk.pipe_layout, NULL);
        if (s_vk.desc_pool)   pvkDestroyDescriptorPool(s_vk.device, s_vk.desc_pool, NULL);
        if (s_vk.set_layout)  pvkDestroyDescriptorSetLayout(s_vk.device, s_vk.set_layout, NULL);
        if (s_vk.sampler)     pvkDestroySampler(s_vk.device, s_vk.sampler, NULL);
        for (u32 i = 0; i < s_vk.samp_count; i++)
            pvkDestroySampler(s_vk.device, s_vk.samp_cache[i].s, NULL);
        if (s_vk.vs)          pvkDestroyShaderModule(s_vk.device, s_vk.vs, NULL);
        if (s_vk.fs)          pvkDestroyShaderModule(s_vk.device, s_vk.fs, NULL);
        if (s_vk.framebuffer) pvkDestroyFramebuffer(s_vk.device, s_vk.framebuffer, NULL);
        if (s_vk.render_pass) pvkDestroyRenderPass(s_vk.device, s_vk.render_pass, NULL);
        for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) vk_destroy_image(&s_vk.tex[u]);
        vk_destroy_image(&s_vk.dummy);
        vk_destroy_image(&s_vk.depth);
        vk_destroy_image(&s_vk.color);
        vk_destroy_buffer(&s_vk.vertices);
        vk_destroy_buffer(&s_vk.readback);
        if (s_vk.fence) pvkDestroyFence(s_vk.device, s_vk.fence, NULL);
        for (u32 i = 0; i < VK_EB_SPARES; i++) {   /* mnc: the spare sets' */
            if (s_eba.spare[i].fence) pvkDestroyFence(s_vk.device, s_eba.spare[i].fence, NULL);
            s_eba.spare[i].fence = VK_NULL_HANDLE; s_eba.spare[i].cmd = VK_NULL_HANDLE; s_eba.spare[i].in_flight = 0;
            s_eba.spare[i].fill = VK_NULL_HANDLE;
        }
        if (s_fill.pool) pvkDestroyCommandPool(s_vk.device, s_fill.pool, NULL);   /* mnc */
        s_fill.pool = VK_NULL_HANDLE; s_fill.cmd = VK_NULL_HANDLE; s_fill.open = 0; s_fill.on = -1;
        if (s_vk.pool)  pvkDestroyCommandPool(s_vk.device, s_vk.pool, NULL);
        for (u32 i = 0; i < VK_PRESENT_SLOTS; i++) {
            if (s_vk.present_fences[i]) pvkDestroyFence(s_vk.device, s_vk.present_fences[i], NULL);
            if (s_vk.present_acquire[i]) pvkDestroySemaphore(s_vk.device, s_vk.present_acquire[i], NULL);
        }
        if (s_vk.window_fence)  pvkDestroyFence(s_vk.device, s_vk.window_fence, NULL);
        if (s_vk.present_pool)  pvkDestroyCommandPool(s_vk.device, s_vk.present_pool, NULL);
        vk_pool_shutdown();   /* mnc */
        pvkDestroyDevice(s_vk.device, NULL);
    }
    if (s_vk.instance && pvkDestroyInstance) pvkDestroyInstance(s_vk.instance, NULL);
#ifdef _WIN32
    if (s_vk.lib) FreeLibrary((HMODULE)s_vk.lib);
#else
    if (s_vk.lib) dlclose(s_vk.lib);
#endif
    free(s_vk.cpu_verts);
    pthread_mutex_destroy(&s_vk.queue_mu);
    pthread_mutex_destroy(&s_vk.present_mu);
    memset(&s_vk, 0, sizeof s_vk);
}

/* mnc: see the header. SDL gives text only between SDL_StartTextInput and its counterpart, which are for the window's
 * own thread. On a machine without a keyboard the first one also opens the system's on-screen keyboard. */
static rsx_vulkan_typing_fn s_typed;

void rsx_vulkan_backend_set_typing(rsx_vulkan_typing_fn typed) { __atomic_store_n(&s_typed, typed, __ATOMIC_RELEASE); }

#ifndef _WIN32
/* The pump's part. 1 when an event was for the dialog. */
static int vk_typing_event(const SDL_Event* e)
{
    static int s_typing = 0;
    const rsx_vulkan_typing_fn typed = __atomic_load_n(&s_typed, __ATOMIC_ACQUIRE);
    if (!typed != !s_typing) {
        s_typing = typed != NULL;
        if (typed) SDL_StartTextInput(); else SDL_StopTextInput();
    }
    if (!typed || !e) return 0;
    if (e->type == SDL_TEXTINPUT) { typed(RSX_VULKAN_KEY_TEXT, e->text.text); return 1; }
    if (e->type != SDL_KEYDOWN) return 0;
    const SDL_Keymod mod = (SDL_Keymod)e->key.keysym.mod;
    switch (e->key.keysym.sym) {
    case SDLK_BACKSPACE: typed(RSX_VULKAN_KEY_BACKSPACE, ""); return 1;
    case SDLK_TAB:       if (mod & KMOD_ALT) return 0;
                         typed((mod & KMOD_SHIFT) ? RSX_VULKAN_KEY_UP : RSX_VULKAN_KEY_TAB, "");
                         return 1;
    case SDLK_KP_ENTER:
    case SDLK_RETURN:    if (mod & KMOD_ALT) return 0;   /* fullscreen */
                         if (!e->key.repeat) typed(RSX_VULKAN_KEY_RETURN, "");
                         return 1;
    case SDLK_ESCAPE:    if (mod & KMOD_SHIFT) return 0;   /* quit */
                         typed(RSX_VULKAN_KEY_ESCAPE, "");
                         return 1;
    case SDLK_UP:        typed(RSX_VULKAN_KEY_UP, ""); return 1;
    case SDLK_DOWN:      typed(RSX_VULKAN_KEY_DOWN, ""); return 1;
    case SDLK_v:
        if (mod & KMOD_CTRL) {
            char* const pasted = SDL_GetClipboardText();
            if (pasted && *pasted) typed(RSX_VULKAN_KEY_TEXT, pasted);
            if (pasted) memset(pasted, 0, strlen(pasted));   /* it may be a password */
            SDL_free(pasted);
            return 1;
        }
        return 0;
    default: return 0;
    }
}
#endif

int rsx_vulkan_backend_pump_messages(void)
{
    if (__atomic_load_n(&s_ask.quit, __ATOMIC_ACQUIRE)) return -1;   /* mnc: a menu asked for it */
#ifdef _WIN32
    /* The message queue belongs to the thread that created the window: the
     * host pumps from that thread, as for the D3D12 backend. */
    if (!s_vk.windowed) return 0;
    MSG msg;
    int quit = 0;
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) { quit = 1; continue; }
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    return (quit || s_vk.window_closed) ? -1 : 0;
#else
    if (!s_vk.windowed) return 0;
    int quit = 0;
    if (s_vk.window && __atomic_exchange_n(&s_ask.fullscreen_new, 0, __ATOMIC_ACQ_REL))
        vk_window_set_fullscreen(rsx_vulkan_backend_fullscreen());   /* mnc */
    vk_typing_event(NULL);   /* mnc: a dialog was opened or closed */
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        if (vk_typing_event(&e)) continue;   /* mnc */
        if (e.type == SDL_QUIT) quit = 1;
        /* mnc: a title may want to stop while the player is at another window */
        else if (e.type == SDL_WINDOWEVENT && e.window.event == SDL_WINDOWEVENT_FOCUS_LOST)
            __atomic_store_n(&s_ask.unfocused, 1u, __ATOMIC_RELEASE);
        else if (e.type == SDL_WINDOWEVENT && e.window.event == SDL_WINDOWEVENT_FOCUS_GAINED)
            __atomic_store_n(&s_ask.unfocused, 0u, __ATOMIC_RELEASE);
        /* mnc: Escape no longer quits. Steam Input's default layouts send
         * Escape for a pad's Start/Menu button, so pressing Start closed the
         * game. Close the window or press Shift+Escape instead. */
        else if (e.type == SDL_KEYDOWN && e.key.keysym.sym == SDLK_ESCAPE && (e.key.keysym.mod & KMOD_SHIFT)) quit = 1;
        else if (e.type == SDL_KEYDOWN && !e.key.repeat && s_vk.window &&
                 (e.key.keysym.sym == SDLK_F11 ||
                  (e.key.keysym.sym == SDLK_RETURN && (e.key.keysym.mod & KMOD_ALT)))) {
            /* Borderless fullscreen on the window's display, and back. */
            vk_window_set_fullscreen((SDL_GetWindowFlags(s_vk.window) & SDL_WINDOW_FULLSCREEN_DESKTOP) == 0);
        } else if (e.type == SDL_WINDOWEVENT &&
                   (e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED || e.window.event == SDL_WINDOWEVENT_RESTORED ||
                    e.window.event == SDL_WINDOWEVENT_MAXIMIZED)) {
            s_vk_resized = 1;
        }
    }
    if (quit) __atomic_store_n(&s_ask.unfocused, 0u, __ATOMIC_RELEASE);   /* mnc: nobody waits for a closed window */
    return quit ? -1 : 0;
#endif
}

void rsx_vulkan_backend_present(void)
{
    rsx_vulkan_backend_present_begin();
    rsx_vulkan_backend_present_finish();
}

void rsx_vulkan_backend_present_begin(void)
{
    if (!s_vk.device) return;
    s_vk.present_split = 1;
    if (s_vk.eng_active) rsx_draw_engine_present();
    else                 vk_cb_present(&s_vk, 0);
    s_vk.present_split = 0;
}

void rsx_vulkan_backend_present_finish(void)
{
    if (!s_vk.device) return;
    pthread_mutex_lock(&s_vk.present_mu);
    vk_present_complete_locked();
    pthread_mutex_unlock(&s_vk.present_mu);
}

u32 rsx_vulkan_backend_presented_center(void)
{
    /* Only a read-back present keeps the centre pixel. */
    return s_vk.present_readback_count ? (0xFF000000u | s_vk.last_center) : 0u;
}

u32 rsx_vulkan_backend_debug_color(void) { return s_vk.clear_argb; }

u32 rsx_vulkan_backend_readback_center(void)
{
    if (s_vk.eng_active) return rsx_draw_engine_readback_center();
    return s_vk.presented ? (0xFF000000u | s_vk.last_center) : 0u;
}

u32 rsx_vulkan_backend_guest_draws(void)
{
    return s_vk.eng_active ? rsx_draw_engine_guest_draws() : s_g.last_draws;
}

int rsx_vulkan_backend_depth_bounds(void)
{
    return s_vk.eng_active && s_vk.depth_bounds_ok;
}

#endif /* !_WIN32 || PS3RECOMP_RSX_VULKAN */
