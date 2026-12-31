/*
 * mnc: rsx_fsr3.cpp: see rsx_fsr3.h. Drives the FSR 3.1 upscaler of AMD's FidelityFX SDK (third_party/fsr3)
 * directly, without the SDK's wrapper for frame generation, so the three images that the wrapper would
 * share between the two are made here.
 */
#include "ffx_linux_compat.h"
#include "ffx_vulkan_calls.h"

#include <FidelityFX/host/ffx_fsr3upscaler.h>
#include <FidelityFX/host/backends/vk/ffx_vk.h>

#include <cstdlib>
#include <cstring>

#include "rsx_fsr3.h"

/* The Vulkan functions AMD's backend calls by name (ffx_vulkan_calls.h). */
PFN_vkEnumerateDeviceExtensionProperties fsr3_vkEnumerateDeviceExtensionProperties;
PFN_vkGetPhysicalDeviceMemoryProperties  fsr3_vkGetPhysicalDeviceMemoryProperties;
PFN_vkGetPhysicalDeviceProperties        fsr3_vkGetPhysicalDeviceProperties;
PFN_vkGetPhysicalDeviceProperties2       fsr3_vkGetPhysicalDeviceProperties2;
PFN_vkGetPhysicalDeviceFeatures          fsr3_vkGetPhysicalDeviceFeatures;
PFN_vkGetPhysicalDeviceFeatures2         fsr3_vkGetPhysicalDeviceFeatures2;
PFN_vkCreateBuffer                       fsr3_vkCreateBuffer;
PFN_vkGetDeviceProcAddr                  fsr3_vkGetDeviceProcAddr;

/* The SDK's interface names this one, which belongs to its frame generation swapchain. Never called. */
FfxErrorCode ffxSetFrameGenerationConfigToSwapchainVK(FfxFrameGenerationConfig const*)
{
    return FFX_ERROR_INVALID_ARGUMENT;
}

namespace {

static_assert(RSX_FSR3_FRAMES == FFX_MAX_QUEUED_FRAMES, "the header says how many frames the SDK keeps apart");

/* The upscaler, and the images it hands on. */
constexpr size_t kContexts = 2;
/* The SDK keeps structures in its scratch memory that have to lie on such a step. */
constexpr size_t kScratchStep = 64;

struct Upscaler {
    bool                    made;          /* context is there */
    bool                    has_shared;    /* shared_context is there */
    void*                   scratch;       /* the SDK's working memory */
    VkDeviceContext         device;
    FfxInterface            backend;
    FfxFsr3UpscalerContext  context;
    FfxUInt32               shared_context;
    FfxResourceInternal     dilated_depth, dilated_motion, previous_depth;
    uint32_t                shared_count;  /* how many of the three are made */
    uint32_t                out_w, out_h;
};

Upscaler s_up = {};

/* For rsx_fsr3_before_step: the device's own functions, and the steps recorded for this frame. */
PFN_vkGetDeviceProcAddr s_device_proc;
PFN_vkCmdDispatch       s_dispatch;
uint32_t                s_steps;

VKAPI_ATTR void VKAPI_CALL dispatch_announced(VkCommandBuffer cmd, uint32_t x, uint32_t y, uint32_t z)
{
    if (rsx_fsr3_before_step) rsx_fsr3_before_step(s_steps++, x, y);
    s_dispatch(cmd, x, y, z);
}

/* The SDK asks for its Vulkan functions here. */
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL device_function(VkDevice device, const char* name)
{
    const PFN_vkVoidFunction found = s_device_proc(device, name);
    if (!rsx_fsr3_before_step || std::strcmp(name, "vkCmdDispatch") != 0) return found;
    s_dispatch = reinterpret_cast<PFN_vkCmdDispatch>(found);
    return reinterpret_cast<PFN_vkVoidFunction>(dispatch_announced);
}

FfxResource as_resource(const rsx_fsr3_image& image)
{
    VkImageCreateInfo info = {};
    info.sType         = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    info.imageType     = VK_IMAGE_TYPE_2D;
    info.format        = image.format;
    info.extent.width  = image.w;
    info.extent.height = image.h;
    info.extent.depth  = 1;
    info.mipLevels     = 1;
    info.arrayLayers   = 1;
    info.samples       = VK_SAMPLE_COUNT_1_BIT;
    info.usage         = image.usage;
    /* "unordered access" is the SDK's word for the general layout; it changes that and changes it back */
    return ffxGetResourceVK(reinterpret_cast<void*>(image.image), ffxGetImageResourceDescriptionVK(image.image, info),
                            L"", FFX_RESOURCE_STATE_UNORDERED_ACCESS);
}

bool load_functions(VkInstance instance, PFN_vkGetInstanceProcAddr get)
{
    fsr3_vkEnumerateDeviceExtensionProperties = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
        get(instance, "vkEnumerateDeviceExtensionProperties"));
    fsr3_vkGetPhysicalDeviceMemoryProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
        get(instance, "vkGetPhysicalDeviceMemoryProperties"));
    fsr3_vkGetPhysicalDeviceProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
        get(instance, "vkGetPhysicalDeviceProperties"));
    fsr3_vkGetPhysicalDeviceProperties2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
        get(instance, "vkGetPhysicalDeviceProperties2"));
    fsr3_vkGetPhysicalDeviceFeatures = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures>(
        get(instance, "vkGetPhysicalDeviceFeatures"));
    fsr3_vkGetPhysicalDeviceFeatures2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(
        get(instance, "vkGetPhysicalDeviceFeatures2"));
    fsr3_vkCreateBuffer = reinterpret_cast<PFN_vkCreateBuffer>(get(instance, "vkCreateBuffer"));
    return fsr3_vkEnumerateDeviceExtensionProperties && fsr3_vkGetPhysicalDeviceMemoryProperties &&
           fsr3_vkGetPhysicalDeviceProperties && fsr3_vkGetPhysicalDeviceProperties2 &&
           fsr3_vkGetPhysicalDeviceFeatures && fsr3_vkGetPhysicalDeviceFeatures2 && fsr3_vkCreateBuffer;
}

bool make_shared(const FfxCreateResourceDescription& description, FfxResourceInternal* resource)
{
    if (s_up.backend.fpCreateResource(&s_up.backend, &description, s_up.shared_context, resource) != FFX_OK)
        return false;
    s_up.shared_count++;
    return true;
}

} // namespace

void (*rsx_fsr3_before_step)(uint32_t number, uint32_t groups_x, uint32_t groups_y);

int rsx_fsr3_create(VkInstance instance, PFN_vkGetInstanceProcAddr get_instance_proc, VkPhysicalDevice gpu,
                    VkDevice device, PFN_vkGetDeviceProcAddr get_device_proc,
                    uint32_t render_w, uint32_t render_h, uint32_t out_w, uint32_t out_h)
{
    rsx_fsr3_destroy();
    fsr3_vkGetDeviceProcAddr = get_device_proc;
    if (!load_functions(instance, get_instance_proc)) return -1;

    const size_t bytes = (ffxGetScratchMemorySizeVK(gpu, kContexts) + kScratchStep - 1) & ~(kScratchStep - 1);
    s_up.scratch = std::aligned_alloc(kScratchStep, bytes);
    if (!s_up.scratch) return -1;
    std::memset(s_up.scratch, 0, bytes);
    s_up.device.vkDevice         = device;
    s_up.device.vkPhysicalDevice = gpu;
    s_device_proc                = get_device_proc;
    s_up.device.vkDeviceProcAddr = device_function;
    if (ffxGetInterfaceVK(&s_up.backend, ffxGetDeviceVK(&s_up.device), s_up.scratch, bytes, kContexts) != FFX_OK) {
        rsx_fsr3_destroy();
        return -1;
    }

    /* Colour is 0 to 1 as it is shown, depth 0 to 1, motion at the size of the scene. The scene's size may
     * be less than what this is made for. */
    FfxFsr3UpscalerContextDescription description = {};
    description.flags                 = FFX_FSR3UPSCALER_ENABLE_DYNAMIC_RESOLUTION;
    description.maxRenderSize.width   = render_w;
    description.maxRenderSize.height  = render_h;
    description.maxUpscaleSize.width  = out_w;
    description.maxUpscaleSize.height = out_h;
    description.backendInterface      = s_up.backend;
    if (ffxFsr3UpscalerContextCreate(&s_up.context, &description) != FFX_OK) {
        rsx_fsr3_destroy();
        return -1;
    }
    s_up.made = true;

    FfxFsr3UpscalerSharedResourceDescriptions shared = {};
    if (s_up.backend.fpCreateBackendContext(&s_up.backend, FFX_EFFECT_SHAREDRESOURCES, nullptr, &s_up.shared_context) != FFX_OK) {
        rsx_fsr3_destroy();
        return -1;
    }
    s_up.has_shared = true;
    if (ffxFsr3UpscalerGetSharedResourceDescriptions(&s_up.context, &shared) != FFX_OK ||
        !make_shared(shared.dilatedDepth, &s_up.dilated_depth) ||
        !make_shared(shared.dilatedMotionVectors, &s_up.dilated_motion) ||
        !make_shared(shared.reconstructedPrevNearestDepth, &s_up.previous_depth)) {
        rsx_fsr3_destroy();
        return -1;
    }
    s_up.out_w = out_w;
    s_up.out_h = out_h;
    return 0;
}

void rsx_fsr3_destroy(void)
{
    const FfxResourceInternal shared[3] = { s_up.dilated_depth, s_up.dilated_motion, s_up.previous_depth };
    for (uint32_t i = 0; i < s_up.shared_count; i++)
        s_up.backend.fpDestroyResource(&s_up.backend, shared[i], s_up.shared_context);
    if (s_up.has_shared) s_up.backend.fpDestroyBackendContext(&s_up.backend, s_up.shared_context);
    if (s_up.made) ffxFsr3UpscalerContextDestroy(&s_up.context);
    std::free(s_up.scratch);
    s_up = {};
}

int rsx_fsr3_record(VkCommandBuffer cmd, const rsx_fsr3_frame* frame)
{
    if (!s_up.made || !s_up.out_w) return -1;
    s_steps = 0;
    FfxFsr3UpscalerDispatchDescription dispatch = {};
    dispatch.commandList                   = ffxGetCommandListVK(cmd);
    dispatch.color                         = as_resource(frame->colour);
    dispatch.depth                         = as_resource(frame->depth);
    dispatch.motionVectors                 = as_resource(frame->motion);
    dispatch.output                        = as_resource(frame->output);
    dispatch.dilatedDepth                  = s_up.backend.fpGetResource(&s_up.backend, s_up.dilated_depth);
    dispatch.dilatedMotionVectors          = s_up.backend.fpGetResource(&s_up.backend, s_up.dilated_motion);
    dispatch.reconstructedPrevNearestDepth = s_up.backend.fpGetResource(&s_up.backend, s_up.previous_depth);
    dispatch.jitterOffset.x                = frame->jitter_x;
    dispatch.jitterOffset.y                = frame->jitter_y;
    dispatch.motionVectorScale.x           = static_cast<float>(frame->colour.w);
    dispatch.motionVectorScale.y           = static_cast<float>(frame->colour.h);
    dispatch.renderSize.width              = frame->colour.w;
    dispatch.renderSize.height             = frame->colour.h;
    dispatch.upscaleSize.width             = s_up.out_w;
    dispatch.upscaleSize.height            = s_up.out_h;
    dispatch.enableSharpening              = frame->sharpness > 0.0f;
    dispatch.sharpness                     = frame->sharpness;
    dispatch.frameTimeDelta                = frame->frame_ms;
    dispatch.preExposure                   = 1.0f;
    dispatch.reset                         = frame->reset != 0;
    dispatch.cameraNear                    = frame->near_plane;
    dispatch.cameraFar                     = frame->far_plane;
    dispatch.cameraFovAngleVertical        = frame->fov_y;
    dispatch.viewSpaceToMetersFactor       = frame->metres;
    dispatch.flags                         = frame->show_workings ? FFX_FSR3UPSCALER_DISPATCH_DRAW_DEBUG_VIEW : 0;
    return ffxFsr3UpscalerContextDispatch(&s_up.context, &dispatch) == FFX_OK ? 0 : -1;
}

uint32_t rsx_fsr3_jitter_phases(uint32_t render_w, uint32_t out_w)
{
    const int32_t phases = ffxFsr3UpscalerGetJitterPhaseCount(static_cast<int32_t>(render_w), static_cast<int32_t>(out_w));
    return phases > 0 ? static_cast<uint32_t>(phases) : 1u;
}

void rsx_fsr3_jitter(uint32_t index, uint32_t phases, float* x, float* y)
{
    if (ffxFsr3UpscalerGetJitterOffset(x, y, static_cast<int32_t>(index % phases), static_cast<int32_t>(phases)) != FFX_OK)
        *x = *y = 0.0f;
}
