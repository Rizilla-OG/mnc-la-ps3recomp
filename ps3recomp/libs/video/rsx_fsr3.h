/*
 * mnc: rsx_fsr3.h: AMD's FSR 3.1 upscaler (third_party/fsr3) as a few plain C calls, for rsx_vk_upscale.h.
 *
 * The upscaler takes a scene drawn with fewer pixels than the screen has, its depth, and how far each pixel
 * moved since the frame before, and gives the scene at the screen's size, put together from many frames.
 * Each frame has to be drawn shifted by its own part of a pixel (rsx_fsr3_jitter).
 *
 * One upscaler at a time. All calls come from the thread that records the draws.
 */
#ifndef RSX_FSR3_H
#define RSX_FSR3_H

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* An image of one level and one layer, in VK_IMAGE_LAYOUT_GENERAL, which is also how it is left. */
typedef struct rsx_fsr3_image {
    VkImage           image;
    VkFormat          format;
    VkImageUsageFlags usage;       /* what it was created with */
    uint32_t          w, h;        /* in pixels */
} rsx_fsr3_image;

typedef struct rsx_fsr3_frame {
    rsx_fsr3_image colour;         /* the scene, sampled */
    rsx_fsr3_image depth;          /* one float: 0 = near plane, 1 = far plane, sampled */
    rsx_fsr3_image motion;         /* two floats: where the pixel's surface was in the frame before, less where
                                    * it is, in parts of the picture's size, without the jitter; sampled */
    rsx_fsr3_image output;         /* storage */
    float    jitter_x, jitter_y;   /* how far this frame was drawn to the right and down, in its pixels */
    float    frame_ms;             /* since the frame before */
    float    near_plane, far_plane;/* distances, in the title's unit of length */
    float    fov_y;                /* angle from the top to the bottom of the view, in radians */
    float    metres;               /* metres in one unit of length */
    float    sharpness;            /* 0 = none, to 1 */
    int      reset;                /* the frame has nothing to do with the one before */
    int      show_workings;        /* put small pictures of what the upscaler goes by over the output: motion,
                                    * depth, what has no history. To look for faults */
} rsx_fsr3_frame;

/* As many frames can be on their way to the GPU at once. */
#define RSX_FSR3_FRAMES 4u

#ifdef PS3RECOMP_FSR3

/* For measurements. Set before rsx_fsr3_create, it is called while a frame is recorded, before each of the
 * upscaler's compute steps: the step's number in the frame, from 0, and its thread groups. NULL = not asked for. */
extern void (*rsx_fsr3_before_step)(uint32_t number, uint32_t groups_x, uint32_t groups_y);

/* Makes the upscaler for scenes of up to render_w x render_h pixels and an output of out_w x out_h. The
 * device needs Vulkan 1.2, storage images written without a format, and, where it has them, 16 bit floats
 * and integers in shaders and the choice of the subgroup size switched on. 0 = ready. */
int rsx_fsr3_create(VkInstance instance, PFN_vkGetInstanceProcAddr get_instance_proc, VkPhysicalDevice gpu,
                    VkDevice device, PFN_vkGetDeviceProcAddr get_device_proc,
                    uint32_t render_w, uint32_t render_h, uint32_t out_w, uint32_t out_h);

/* The GPU has to be done with everything rsx_fsr3_record recorded. */
void rsx_fsr3_destroy(void);

/* Records one frame into an open command buffer, outside a render pass. What came before has to be
 * finished and visible by a barrier of the caller's, and what comes after needs one too. It uses again what
 * it made for the frame RSX_FSR3_FRAMES - 1 before: the GPU has to be done with that one. 0 = recorded. */
int rsx_fsr3_record(VkCommandBuffer cmd, const rsx_fsr3_frame* frame);

/* The shifts come round again after this many frames; and the one of frame `index`, in pixels of the scene,
 * from -0.5 to 0.5. */
uint32_t rsx_fsr3_jitter_phases(uint32_t render_w, uint32_t out_w);
void     rsx_fsr3_jitter(uint32_t index, uint32_t phases, float* x, float* y);

#else  /* built without it: it cannot be made */

static inline int rsx_fsr3_create(VkInstance instance, PFN_vkGetInstanceProcAddr get_instance_proc, VkPhysicalDevice gpu,
                                  VkDevice device, PFN_vkGetDeviceProcAddr get_device_proc,
                                  uint32_t render_w, uint32_t render_h, uint32_t out_w, uint32_t out_h)
{
    (void)instance; (void)get_instance_proc; (void)gpu; (void)device; (void)get_device_proc;
    (void)render_w; (void)render_h; (void)out_w; (void)out_h;
    return -1;
}
static inline void rsx_fsr3_destroy(void) {}
static inline int rsx_fsr3_record(VkCommandBuffer cmd, const rsx_fsr3_frame* frame) { (void)cmd; (void)frame; return -1; }
static inline uint32_t rsx_fsr3_jitter_phases(uint32_t render_w, uint32_t out_w) { (void)render_w; (void)out_w; return 1u; }
static inline void rsx_fsr3_jitter(uint32_t index, uint32_t phases, float* x, float* y) { (void)index; (void)phases; *x = *y = 0.0f; }

#endif

#ifdef __cplusplus
}
#endif

#endif /* RSX_FSR3_H */
