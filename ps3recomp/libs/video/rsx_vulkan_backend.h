/*
 * ps3recomp - Vulkan RSX Backend
 *
 * The Linux renderer the README calls "the obvious target". Same host-facing
 * entry points and test hooks as the Metal and headless null backends, so
 * runtime/host/host_posix.c drives it unchanged.
 *
 * Two draw paths, one registered at a time (the FIFO walker feeds both):
 *
 *   - the shared register-file draw engine (rsx_draw_engine.h), the path the
 *     Metal backend takes. The engine owns surfaces, render-to-texture, MRT,
 *     depth textures, vertex compaction and pipeline keys; this backend builds
 *     Vulkan pipelines from the guest's programs (HLSL -> SPIR-V through
 *     glslang, rsx_shader_spirv.h) and executes. Every ps3recomp_host scene
 *     passes on it. Default when guest programs are on.
 *   - the rsx_state vtable: the headless null backend's fixed-function
 *     contract (flat colour, depth test, texture unit 0, point sampling), so
 *     the two agree pixel for pixel. Default otherwise; with guest programs it
 *     also runs them, but has no surfaces (--rtt, --depthtex, --mrt, --mrt-a).
 *
 * Rendering is offscreen; a present reads the frame back (the host's pixel
 * checks), optionally dumps it, and optionally shows it in a window.
 *
 * Vulkan is loaded at run time (dlopen of libvulkan.so.1), not linked, so:
 *   - building needs only the Vulkan headers, not a target-arch libvulkan
 *     (which is what makes cross-compiling for aarch64 straightforward);
 *   - a machine with no Vulkan loader fails init() cleanly instead of failing
 *     to start at all.
 * Only Vulkan 1.0 core entry points are used, so it runs on 1.2-level drivers
 * such as NVIDIA's L4T driver for Tegra X1.
 *
 * Environment:
 *   PS3RECOMP_VK_DEVICE=<n>   pick physical device n (vkEnumeratePhysicalDevices
 *                             order) instead of the first non-CPU device.
 *   PS3RECOMP_VK_DUMP=<path>  write every presented frame to <path> as a
 *                             binary PPM (overwritten each present).
 *   PS3RECOMP_VK_WINDOW=1     also show each presented frame in an SDL2 (Win32 on Windows)
 *                             window. Rendering and readback are unchanged, so
 *                             every test gives the same result with or without
 *                             it; if the window cannot be opened the run
 *                             continues headless and says why.
 *   PS3RECOMP_VK_FULLSCREEN=1 with a window: borderless full screen.
 *   PS3RECOMP_VK_HOLD=<sec>   with a window: keep the last frame on screen
 *                             this long before shutdown closes it.
 *   PS3RECOMP_VK_GUEST_PROGRAMS=1
 *                             run the guest's own vertex/fragment programs
 *                             (needs the translator: glslang at build time),
 *                             which also makes the draw engine the default.
 *   PS3RECOMP_RSX_ENGINE=dispatch|vtable
 *                             pick the path explicitly (the engine's own
 *                             switch, shared with the Metal backend).
 * mnc: and for looking into speed and faults (the picture's settings are further down):
 *   PS3RECOMP_VK_GPU_TIMES=1  log what the GPU's time goes into (rsx_vk_gpu_times.h).
 *   PS3RECOMP_VK_DEPTH_VIEW=0 copy a depth target before a draw samples it, always.
 *   PS3RECOMP_UPSCALING_SHOW=1
 *                             show what the upscaler works with instead of its picture.
 */

#ifndef PS3RECOMP_RSX_VULKAN_BACKEND_H
#define PS3RECOMP_RSX_VULKAN_BACKEND_H

#include "rsx_commands.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Load Vulkan, create the device and the offscreen target, and register as
 * the RSX backend. `title` is only logged (no window at V0).
 * Returns 0 on success, -1 on any failure (reason printed to stderr). */
int  rsx_vulkan_backend_init(u32 width, u32 height, const char* title);

/* Unregister and destroy every Vulkan object, then unload the library. */
void rsx_vulkan_backend_shutdown(void);

/* Headless: always 0. Windowed: drains the window's events (SDL2, or the
 * Win32 message queue of the thread that called init); -1 once the
 * window has been closed or Esc pressed. */
int  rsx_vulkan_backend_pump_messages(void);

/* Read the frame back to host memory (and to PS3RECOMP_VK_DUMP if set), and
 * show it in the window if there is one. Same as _present_begin() followed
 * by _present_finish(). */
void rsx_vulkan_backend_present(void);

/* The same present in two halves, for a host that presents on a thread of its
 * own beside the FIFO walker.
 *
 * _present_begin() reads the flipped surface: it must not run while the
 * walker is draining (call it under the same lock as
 * cellGcm_rsx_process_fifo). On the draw engine path it only records and
 * submits the copy out of that surface, and returns at once.
 *
 * _present_finish() waits for that copy, reads the frame back, writes the
 * dump and presents to the window. It may run while the walker drains the
 * next frame: the next frame's commands are ordered after the copy, so they
 * never reach the presented image. On the fixed-function path, where the
 * walker draws into the presented image itself, _present_begin() does all of
 * it and _present_finish() has nothing left to do. */
void rsx_vulkan_backend_present_begin(void);
void rsx_vulkan_backend_present_finish(void);

/* Centre pixel of the last frame a present copied out, as 0xFFRRGGBB, or 0
 * before the first. Unlike _readback_center(), which on the draw engine path
 * reads the surface as it is now, this is what was shown. */
u32  rsx_vulkan_backend_presented_center(void);

/* The clear colour most recently set through the command stream, ARGB8888. */
u32  rsx_vulkan_backend_debug_color(void);

/* Centre pixel of the last presented frame as 0xFFRRGGBB, or 0 if nothing
 * has been presented yet. */
u32  rsx_vulkan_backend_readback_center(void);

/* Draws of the last presented frame that ran the guest's own programs. */
u32  rsx_vulkan_backend_guest_draws(void);

/* mnc: lays a small picture over the finished frames, in the upper right: it comes in from the edge, stays, and goes
 * again after `milliseconds`. For a port's own notices, such as an unlocked trophy. The picture is `width` x `height`
 * pixels of R, G, B, A (not multiplied by A), made for a frame that is 1440 pixels high, and is copied. Another one
 * takes its place at once. At most RSX_VULKAN_NOTICE_WIDTH x RSX_VULKAN_NOTICE_HEIGHT. Any thread. */
#define RSX_VULKAN_NOTICE_WIDTH  1024u
#define RSX_VULKAN_NOTICE_HEIGHT 256u
void rsx_vulkan_backend_show_notice(const u8* rgba, u32 width, u32 height, u32 milliseconds);

/* mnc: the same in the middle of a darkened frame, for a dialog of the port's own. It stays until it is hidden; a new
 * picture takes the place of the one before at once. */
#define RSX_VULKAN_PANEL_WIDTH  1280u
#define RSX_VULKAN_PANEL_HEIGHT 1024u
void rsx_vulkan_backend_show_panel(const u8* rgba, u32 width, u32 height);
void rsx_vulkan_backend_hide_panel(void);

/* mnc: the same for a small sign in the middle of the lower edge, which tells of something that goes on for a while. The
 * frame is not darkened. */
#define RSX_VULKAN_SIGN_WIDTH  512u
#define RSX_VULKAN_SIGN_HEIGHT 96u
void rsx_vulkan_backend_show_sign(const u8* rgba, u32 width, u32 height);
void rsx_vulkan_backend_hide_sign(void);

/* mnc: the keyboard for such a dialog. While a function is set it gets what is typed: `text` (UTF-8, also what Ctrl+V
 * pastes) with RSX_VULKAN_KEY_TEXT, else one of the keys and an empty text. It runs on the thread that pumps the
 * window's messages and has to return at once. NULL turns it off again. Nothing is typed without a window. */
enum {
    RSX_VULKAN_KEY_TEXT,
    RSX_VULKAN_KEY_BACKSPACE,
    RSX_VULKAN_KEY_TAB,
    RSX_VULKAN_KEY_RETURN,
    RSX_VULKAN_KEY_ESCAPE,
    RSX_VULKAN_KEY_UP,
    RSX_VULKAN_KEY_DOWN
};
typedef void (*rsx_vulkan_typing_fn)(int key, const char* text);
void rsx_vulkan_backend_set_typing(rsx_vulkan_typing_fn typed);

/* mnc: settings a menu can change while the title runs. Any thread may call these. A new value is taken
 * over by the drawing thread after the next presented frame, or by the pump below (window, quit).
 * The values at start come from PS3RECOMP_RES_SCALE, PS3RECOMP_SHADOW_SCALE, PS3RECOMP_REFLECTION_SCALE,
 * PS3RECOMP_ANTIALIAS, PS3RECOMP_UPSCALING, PS3RECOMP_ANISOTROPY, PS3RECOMP_VSYNC, PS3RECOMP_FPS_LIMIT and PS3RECOMP_FULLSCREEN. */

/* Pixels drawn for 100 of the guest's, in both directions: 100 to RSX_VULKAN_RENDER_SCALE_MAX. 150 makes 1080
 * lines of a title's 720. */
#define RSX_VULKAN_RENDER_SCALE_MAX 400u
void rsx_vulkan_backend_set_render_scale(u32 percent);
u32  rsx_vulkan_backend_render_scale(void);

/* The same for shadow maps (square depth targets of 1024 pixels and more), on top of the render scale: 1 to
 * RSX_VULKAN_SHADOW_SCALE_MAX. Sharper shadows; the memory and the time to fill them grow with the square. */
#define RSX_VULKAN_SHADOW_SCALE_MAX 4u
void rsx_vulkan_backend_set_shadow_scale(u32 scale);
u32  rsx_vulkan_backend_shadow_scale(void);

/* For what a title draws to use as a texture, such as the surroundings that a car reflects: small targets
 * whose sides are powers of two, 256 pixels and more. Instead of the render scale, which leaves them alone:
 * 1 to RSX_VULKAN_REFLECTION_SCALE_MAX, but no more than twice the render scale. */
#define RSX_VULKAN_REFLECTION_SCALE_MAX 4u
void rsx_vulkan_backend_set_reflection_scale(u32 scale);
u32  rsx_vulkan_backend_reflection_scale(void);

/* For the pictures of half the scene's width and height (rsx_vulkan_backend_set_scene) that a title blurs the
 * distance with or draws smoke into: 1 to RSX_VULKAN_EFFECT_SCALE_MAX, but no more than the render scale. At 1
 * they keep the guest's size, and look coarse in a scene that is drawn with more pixels. No variable: 1 at start. */
#define RSX_VULKAN_EFFECT_SCALE_MAX 4u
void rsx_vulkan_backend_set_effect_scale(u32 scale);
u32  rsx_vulkan_backend_effect_scale(void);

/* A filter that smooths the edges of the finished scene, before the display goes on top (rsx_vk_antialias.h). */
enum { RSX_VULKAN_ANTIALIAS_OFF, RSX_VULKAN_ANTIALIAS_FXAA, RSX_VULKAN_ANTIALIAS_SMAA };
void rsx_vulkan_backend_set_antialias(u32 method);
u32  rsx_vulkan_backend_antialias(void);

/* Draws the scene with fewer pixels than the screen has and lets FSR 3.1 put in the others, from the frames
 * before (rsx_vk_upscale.h). Smooths edges too, so the filter above is not used then. The scene gets the
 * render scale (NATIVE: for its smooth edges alone), one less (QUALITY) or two less (PERFORMANCE), but not
 * under 1, or 5/6 and 2/3 of the render scale, whichever is less. FAST has the scene of PERFORMANCE and, in
 * FSR's place, a pass of our own that takes a small part of its time, for a slow GPU; the picture is less calm.
 * Needs rsx_vulkan_backend_set_scene and a device with Vulkan 1.2; stays off without. At start:
 * PS3RECOMP_UPSCALING. */
enum { RSX_VULKAN_UPSCALING_OFF, RSX_VULKAN_UPSCALING_NATIVE, RSX_VULKAN_UPSCALING_QUALITY, RSX_VULKAN_UPSCALING_PERFORMANCE,
       RSX_VULKAN_UPSCALING_FAST };
void rsx_vulkan_backend_set_upscaling(u32 mode);
u32  rsx_vulkan_backend_upscaling(void);

/* What the upscaler has to know about a title. Set by its port before rsx_vulkan_backend_init. */
typedef struct rsx_vulkan_scene {
    u32   width, height;      /* of the scene's picture before it is stretched to the display, in pixels */
    u32   samples_x;          /* samples side by side for a pixel in the target the scene is drawn into */
    u32   world_register;     /* four vertex constants: from an object to the world, one row each */
    u32   screen_register;    /* the same from the object to the screen, with the camera and its lens */
    float metres;             /* metres in the title's unit of length */
} rsx_vulkan_scene;
void rsx_vulkan_backend_set_scene(const rsx_vulkan_scene* scene);

/* The picture's shape, as width to height; 0, 0 = the window's, also when that changes. Until this is called it is
 * the title's own. What the title draws the whole picture into gets as many pixels more or less from left to
 * right. The title knows nothing of it: its port has to widen the camera by rsx_vulkan_backend_stretch, else
 * all is only pulled apart. */
void  rsx_vulkan_backend_set_shape(u32 width, u32 height);
/* The width in use over that of the title's own shape at the same height: 1 = the title's shape. */
float rsx_vulkan_backend_stretch(void);

/* 1 (the value at start): a frame is shown at a refresh of the monitor, each at one of its own, so there are
 * no more frames than refreshes. 0: as many frames as can be drawn. The monitor shows the newest one where
 * the driver can do that (mailbox), else a new one may cut in half way down the screen (immediate). */
void rsx_vulkan_backend_set_vsync(int on);
int  rsx_vulkan_backend_vsync(void);

/* No more than this many frames a second; 0 = no limit. */
void rsx_vulkan_backend_set_fps_limit(u32 frames);
u32  rsx_vulkan_backend_fps_limit(void);

/* Samples along the stretched direction of a texture seen at a flat angle: 1 (off) to 16. */
void rsx_vulkan_backend_set_anisotropy(u32 samples);
u32  rsx_vulkan_backend_anisotropy(void);

/* Borderless full screen, as F11 switches it. */
void rsx_vulkan_backend_set_fullscreen(int on);
int  rsx_vulkan_backend_fullscreen(void);

/* The next rsx_vulkan_backend_pump_messages() returns -1, as if the window had been closed. */
void rsx_vulkan_backend_request_quit(void);

/* 1 from when the window loses the keyboard focus until it has it again. 0 without a window, before the first
 * loss, and on Windows, where the pump does not look for it yet. Any thread. */
int  rsx_vulkan_backend_unfocused(void);

/* 1 when draws honour the depth bounds test: the draw engine drives the
 * backend and the device has the depthBounds feature (lavapipe in Mesa 25
 * does not). Valid after init. */
int  rsx_vulkan_backend_depth_bounds(void);

/* 1 when draws run the guest's own programs: the HLSL -> SPIR-V translator
 * was built (glslang found) and PS3RECOMP_VK_GUEST_PROGRAMS=1 opts in. Then
 * the shared register-file draw engine (rsx_draw_engine.h) is the default
 * path, as it is Metal's; PS3RECOMP_RSX_ENGINE=vtable selects the older
 * rsx_state path instead. Opt-in while the path grows; needs no initialised
 * backend. */
int  rsx_vulkan_backend_guest_programs(void);

#ifdef __cplusplus
}
#endif
#endif /* PS3RECOMP_RSX_VULKAN_BACKEND_H */
