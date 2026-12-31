/*
 * ps3recomp - platform-neutral RSX draw engine over the register file
 *
 * The vtable backends in rsx_commands.c are driven by rsx_state, a curated
 * dirty-flag struct that models no primitive restart, no vertex textures and
 * no two-sided stencil, and whose setters fire only at SET_BEGIN_END. The
 * register-file dispatcher in rsx_dispatch.c has all of it already, in
 * portable C, behind the rsx_dispatch_sink interface. This engine implements
 * that sink and drives a backend through the record-oriented interface below,
 * so a title's frame reaches the host API the way the hardware issued it.
 *
 * The engine logic is carried across from libs/video/rsx_live_draw.c, the
 * NV4097 -> D3D12 engine a title has actually shipped on. That file is
 * vendored and is NOT touched: what moves here is the orchestration, and the
 * comments name the reference line numbers so the two can be compared. The
 * mathematics is already shared and already portable -- rsx_vertex_compact.c,
 * rsx_restart_cuts.h, rsx_texture_layout.c, the two decompilers.
 *
 * The split between engine and backend is semantic, at the granularity the
 * engine thinks in, not a 1:1 wrapper over one host API's calls: resources by
 * what they are for, pipelines from the two HLSL strings plus render state
 * plus the vertex layout, and per-draw binding of what a draw names. Resource
 * state tracking, descriptor lifetime and command encoding belong entirely to
 * the backend, which is why nothing here mentions a barrier.
 *
 * Handles are small integers owned by the backend; 0 always means "none".
 */
#ifndef PS3RECOMP_RSX_DRAW_ENGINE_H
#define PS3RECOMP_RSX_DRAW_ENGINE_H

#include "rsx_dispatch.h"
#include "rsx_primitives.h"
#include "rsx_texture_layout.h"
#include "rsx_vertex_compact.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- what the engine hands a backend ------------------------------------ */

/* Surface and texture formats the engine asks for. The texture side is
 * rsx_texfmt's classification, which rsx_texture_decode already produces host
 * rows for, so a backend maps one enum rather than two. */
typedef enum {
    RSX_BE_FMT_NONE = 0,
    RSX_BE_FMT_R8,
    RSX_BE_FMT_R8G8,
    RSX_BE_FMT_R8G8B8A8,      /* decoded colour: always R,G,B,A byte order */
    RSX_BE_FMT_BC1,
    RSX_BE_FMT_BC2,
    RSX_BE_FMT_BC3,
    RSX_BE_FMT_R16,
    RSX_BE_FMT_R16G16,
    RSX_BE_FMT_R16G16F,
    RSX_BE_FMT_R16G16B16A16F, /* SET_SURFACE_FORMAT 0xB, the HDR target    */
    RSX_BE_FMT_R32F,
    RSX_BE_FMT_R32G32B32A32F
} rsx_be_format;

/* One texture unit's sampler, decoded out of SET_TEXTURE_FILTER,
 * SET_TEXTURE_ADDRESS and SET_TEXTURE_CONTROL0 the way rsx_live_draw.c's
 * decode_sampler (1464-1487) reads them. The wrap fields stay as the guest's
 * own 1..8 codes because that is what both backends already translate. */
typedef struct rsx_be_sampler_desc {
    u8  min_linear, mag_linear, mip_linear, mip_present;
    u8  wrap_s, wrap_t, wrap_r;
    /* What the BORDER wrap returns outside 0..1, reduced to the colours
     * every backend can express: SET_TEXTURE_BORDER_COLOR read the way the
     * unit's format reads it (a depth format takes its depth from the low 24
     * bits). 0 transparent black (also the old behaviour), 1 opaque black,
     * 2 opaque white, 3 any other colour, which the backend clamps to the
     * edge texel instead -- nearer than black for the colours seen (a video
     * title's chroma planes border at 0x80, neutral). */
    u8  border;
    float min_lod, max_lod;
} rsx_be_sampler_desc;

/* The NV4097 render state a pipeline is built from: rsx_live_draw.c's
 * render_state_t (1312-1327) with the D3D12 enums left undecoded, since the
 * guest values are the portable form and each backend has its own table.
 * The stencil REFERENCE is deliberately absent -- it is set on the encoder,
 * not baked into the pipeline, and so is not part of the pipeline key. */
typedef struct rsx_be_render_state {
    u32 alpha_test_enable, alpha_func, alpha_ref_raw, alpha_ref_format;
    u32 blend_enable, sf_rgb, df_rgb, sf_a, df_a, eq_rgb, eq_a;
    u32 depth_test, depth_write, depth_func;
    u32 cull_enable, cull_face, front_face;
    u32 color_mask;
    /* Targets 1..3 of an MRT set: COLOR_MASK_MRT (0x0370), one nibble per
     * target at [4i..4i+3] = A,R,G,B, and BLEND_ENABLE_MRT (0x036C), bit i.
     * Target 0 keeps color_mask/blend_enable. Both reset to 0 (RPCS3). */
    u32 color_mask_mrt, blend_mrt;
    u32 rt_fp16;                    /* the target is an FP16 HDR surface */
    u32 stencil_enable, stencil_two_sided;
    u32 depth_bounds_test;          /* SET_DEPTH_BOUNDS_TEST_ENABLE */
    /* 1: clamp the depth to [0, 1] instead of clipping at the near and far
     * planes (SET_ZMIN_MAX_CONTROL 0x1D78: clamp set, or near/far clipping
     * off). A backend without depth clamping draws it clipped. */
    u32 depth_clamp;
    u32 s_func, s_func_mask, s_write_mask, s_fail, s_zfail, s_zpass;
    u32 bs_func, bs_fail, bs_zfail, bs_zpass;
} rsx_be_render_state;

/* submit_and_wait reasons, for a backend that wants to log or count them. */
#define RSX_BE_FLUSH_VERTEX_RING     0
#define RSX_BE_FLUSH_GUEST_REFERENCE 1
#define RSX_BE_FLUSH_SHUTDOWN        2

/* clear_depth_stencil flags */
#define RSX_BE_CLEAR_DEPTH   0x1u
#define RSX_BE_CLEAR_STENCIL 0x2u

#define RSX_BE_MAX_TEXTURES        RSX_DSP_NUM_TEXTURES
#define RSX_BE_MAX_VERTEX_TEXTURES RSX_DSP_NUM_VERTEX_TEXTURES
/* Colour targets a draw can name: A alone, or an MRT set of A, B, C and D. */
#define RSX_BE_MAX_COLOR_TARGETS   4

/* mnc: `count` consecutive rows of the 512 transform constants from row `first`, and how
 * many such runs bind_vs_constants_runs is handed at most */
typedef struct rsx_be_constant_run {
    u16 first, count;
} rsx_be_constant_run;
#define RSX_BE_MAX_CONSTANT_RUNS   8

/* mnc: what rsx_draw_backend.vertex_space hands out: host-visible, write-only memory */
typedef struct rsx_be_vertex_space {
    void* vertices;
    u32*  indices;
    u64   vertex_bytes, index_bytes;
} rsx_be_vertex_space;

/* mnc: a mesh in the memory rsx_draw_backend.mesh_space hands out: byte offsets there */
typedef struct rsx_be_mesh {
    u32 vertex_offset, index_offset;
    u32 vertex_count, index_count, stride;
} rsx_be_mesh;

/* How many distinct guest textures the engine keeps before it evicts the
 * least recently used one. Public so the eviction test can be exact about
 * where the boundary is rather than assuming a number. A title whose frame
 * binds more defines a larger cache at build time
 * (-DRSX_DRAW_ENGINE_TEXTURE_CACHE=N): past the cap every frame evicts and
 * re-decodes the textures it is about to bind again. */
#ifndef RSX_DRAW_ENGINE_TEXTURE_CACHE
#define RSX_DRAW_ENGINE_TEXTURE_CACHE 1024
#endif

/* ---- the backend interface ---------------------------------------------- */

#define RSX_BE_HAS_COLOR_SNAPSHOT 1
/* mnc: receives what readback_later read, see there. */
typedef void (*rsx_be_readback_done)(const void* context, const void* pixels);

typedef struct rsx_draw_backend {
    void* user;

    /* Lifecycle and submission. submit_and_wait is fully synchronous: the
     * engine recycles its staging the moment it returns, which is the same
     * contract as rsx_live_draw.c's ld_flush (1659-1736). */
    int  (*init)(void* user, u32 width, u32 height);
    void (*shutdown)(void* user);
    void (*submit_and_wait)(void* user, u32 reason);

    /* Textures. `remap` is the raw TEXTURE_CONTROL1 crossbar and `rsx_fmt`
     * the SET_TEXTURE_FORMAT byte it is decoded against, because the crossbar
     * is a property of the view rather than of the pixels. Levels arrive one
     * upload each, already decoded to host rows by rsx_texture_decode. */
    u32  (*texture_create)(void* user, rsx_be_format fmt, u32 w, u32 h,
                           u32 mips, u32 faces, u32 remap, u32 rsx_fmt);
    void (*texture_upload)(void* user, u32 texture, u32 face, u32 mip,
                           u32 w, u32 h, const void* src, u32 row_bytes,
                           u32 rows);
    void (*texture_release)(void* user, u32 texture);

    /* Colour targets. `seed` is the guest's own bytes for the surface,
     * decoded to R,G,B,A rows, or NULL when they could not be resolved: a
     * title CPU-initialises its render targets and then samples them before
     * anything draws into them, which is why the D3D12 backend's off_rt_get
     * seeds a new target the same way. */
    u32  (*color_target_create)(void* user, rsx_be_format fmt, u32 w, u32 h,
                                const void* seed, u32 seed_row_bytes);
    void (*color_target_release)(void* user, u32 surface);
    /* Optional. Write R,G,B,A rows into a rectangle of a colour target: pixels
     * the guest put there outside any draw, with a 2D transfer. NULL when the
     * backend cannot, and the engine then leaves the target as it is. */
    void (*color_target_write)(void* user, u32 surface, u32 x, u32 y, u32 w,
                               u32 h, const void* rows, u32 row_bytes);
    /* A texture handle for a colour target a texture unit names, wearing that
     * unit's TEXTURE_CONTROL1 crossbar. An uploaded texture bakes the crossbar
     * in when it is decoded, so only a surface bind needs this; 0 means the
     * backend has no view and the engine binds the target itself. */
    u32  (*surface_view)(void* user, u32 surface, u32 remap, u32 rsx_format);
    /* mnc: optional: surface_view when that view was made before and is easily found, else 0 and
     * the engine asks surface_view. It changes nothing, and is the one function that may be
     * called while another thread is inside bind_*, set_* or draw_later. */
    u32  (*surface_view_known)(void* user, u32 surface, u32 remap, u32 rsx_format);

    /* One depth target per guest zeta address. */
    u32  (*depth_target_create)(void* user, u32 w, u32 h);
    void (*depth_target_release)(void* user, u32 depth);
    /* Resolve a depth target into a sampleable texture and return it; 0 when
     * the backend cannot. The engine only asks after a depth-writing draw. The
     * engine owns the result and releases it with texture_release once it has
     * a newer snapshot of the same target. A backend may keep one texture per
     * depth target and return that same handle again, refilled: the engine
     * then keeps it and releases nothing. */
    u32  (*depth_snapshot)(void* user, u32 depth, u32 w, u32 h);
    /* mnc: optional. Like depth_snapshot, but the texture is the depth target itself, without a copy: it
     * shows whatever the target holds when a draw samples it. The engine asks for it only for a target that
     * is not the one the draws go into, and again after each pass into it. 0 when the backend cannot, for
     * this size too; then the engine takes a snapshot. The handle is the engine's like that of a snapshot,
     * and the backend may return the same one every time. */
    u32  (*depth_view)(void* user, u32 depth, u32 w, u32 h);

    /* Pipelines, from the decompilers' HLSL plus the state that selects a
     * variant. This is the one call that hides D3DCompile against glslang
     * plus spirv-cross plus -newLibraryWithSource:, and the input layout with
     * it. 0 means the pair could not be built; the engine caches that.
     *
     * `rt_count` is how many colour attachments the pass will have, and every
     * one of them takes target A's blend and colour mask: a zero-initialised
     * secondary attachment writes nothing at all, which would leave a
     * deferred pass with only its first G-buffer plane. It is part of the
     * engine's pipeline key, because a host API matches a pipeline's
     * attachments against the pass it is encoded in. */
    u32  (*pipeline_create)(void* user, const char* vs_hlsl, const char* ps_hlsl,
                            const rsx_be_render_state* rs,
                            const rsx_vertex_layout_plan* layout,
                            u32 vertex_stride, rsx_be_format rt_fmt,
                            u32 rt_count);
    void (*pipeline_release)(void* user, u32 pipeline);

    /* Per-draw binding. The backend owns every ring the D3D12 engine used to
     * own itself, so the engine hands over CPU-side arrays and never mentions
     * a descriptor. */
    /* The colour targets this draw writes, and the depth attachment under
     * them. `count` is 1 for an ordinary draw and up to
     * RSX_BE_MAX_COLOR_TARGETS for an MRT set, whose members are all target
     * A's size and format -- the rule both render paths bind by, and the one
     * a host API enforces on a pass's attachments. */
    void (*bind_targets)(void* user, const u32* surfaces, u32 count, u32 depth);
    void (*bind_pipeline)(void* user, u32 pipeline);
    void (*bind_vs_constants)(void* user, const void* data, u32 bytes);
    /* mnc: optional, called in place of bind_vs_constants for a draw whose vertex program
     * cannot read all 512 transform constants. The block at `data` is laid out as for
     * bind_vs_constants, but only the rows in `runs` (ascending, apart from each other,
     * inside the 512) and what follows the 512 rows (the viewport rows) hold this draw's
     * values; the other rows are not to be read, so a backend need not copy them.
     * `run_count` is 0 to RSX_BE_MAX_CONSTANT_RUNS. Left NULL, every draw gets the whole
     * block through bind_vs_constants. */
    void (*bind_vs_constants_runs)(void* user, const void* data, u32 bytes,
                                   const rsx_be_constant_run* runs, u32 run_count);
    void (*bind_ps_constants)(void* user, const void* data, u32 bytes);
    void (*bind_textures)(void* user, const u32* textures,
                          const rsx_be_sampler_desc* samplers, u32 mask);
    void (*bind_vertex_textures)(void* user, const u32* textures,
                                 const rsx_be_sampler_desc* samplers, u32 mask);
    void (*set_viewport)(void* user, float x, float y, float w, float h);
    void (*set_scissor)(void* user, u32 x, u32 y, u32 w, u32 h);
    void (*set_stencil_ref)(void* user, u32 ref);
    /* Optional: the depth bounds for the next draw, called before every
     * draw like the stencil reference. The test itself is pipeline state
     * (rsx_be_render_state.depth_bounds_test); a backend that leaves this
     * NULL draws as if the test were off. */
    void (*set_depth_bounds)(void* user, float min, float max);
    /* Optional: the blend constant (SET_BLEND_COLOR, and _COLOR2 on a
     * half-float target) as r, g, b, a in 0..1, called before every draw.
     * It is what the CONSTANT_COLOR / CONSTANT_ALPHA blend factors
     * (0x8001..0x8004) multiply by; a backend that leaves this NULL must not
     * map those factors. */
    void (*set_blend_color)(void* user, const float rgba[4]);
    /* Optional. The NV4097 polygon offset for the next draw, called before
     * every draw like the stencil reference (SET_POLY_OFFSET_{POINT,LINE,
     * FILL}_ENABLE 0x0A60/0x0A64/0x0A68, SCALE_FACTOR 0x0A78, BIAS 0x0A7C).
     * glPolygonOffset's terms: `slope` multiplies the primitive's maximum
     * depth slope and `units` the smallest resolvable difference of a depth
     * buffer of `depth_bits` bits (16 for Z16, 24 for Z24S8), so a backend
     * whose depth format is another converts the units. Both are 0 when the
     * offset is off. Left NULL, every draw is drawn without it. */
    void (*set_depth_bias)(void* user, float slope, float units, u32 depth_bits);
    /* One draw. `indices` is NULL for a non-indexed one. Everything the
     * hardware has and the host does not -- quads, quad strips, fans,
     * polygons -- has already been expanded into a triangle list by the time
     * it gets here, so the topology is only ever one a host API has. */
    void (*draw)(void* user, rsx_topology topology, const void* vertices,
                 u32 vertex_count, u32 stride, const u32* indices,
                 u32 index_count);
    /* mnc: optional: where the next draw's vertices and indices will go in the memory the GPU
     * reads, and how many bytes fit there. The engine may write them there itself, from
     * another thread, before it calls draw; draw given these addresses then copies nothing.
     * Only the next draw may use them, and nothing is reserved: when the backend has moved on
     * by then it copies from there like from anywhere else. 0: no such place now. */
    int  (*vertex_space)(void* user, rsx_be_vertex_space* out);
    /* mnc: optional, both or neither: draw, for vertices and indices that are not there yet. The
     * draw is recorded with room for `max_vertices` vertices and `index_count` indices, and
     * *out says where they go. The engine writes them from another thread, and calls back
     * through `hook` (set_submit_hook) before anything is submitted to the GPU: when the hook
     * returns they are all there. out->vertices is NULL when the draw was dropped as draw would
     * have dropped it. 0: not possible now and nothing was recorded, use draw. */
    int  (*draw_later)(void* user, rsx_topology topology, u32 max_vertices, u32 stride,
                       u32 index_count, rsx_be_vertex_space* out);
    void (*set_submit_hook)(void* user, void (*hook)(void));

    /* mnc: optional, all three or none: meshes that stay in GPU memory. mesh_space gives room
     * for one that nothing uses yet, to be written by the caller, or 0 when it is full. It may
     * be called while another thread records draws. draw_mesh is draw, for a triangle list
     * there. With `moved` only the indices come from there: the vertices are the caller's to write
     * after the call, as for draw_later, whose result and out->vertices it has too. mesh_reset waits
     * for the GPU and gives all the room back. */
    int  (*mesh_space)(void* user, u32 vertex_bytes, u32 index_bytes, rsx_be_mesh* mesh,
                       rsx_be_vertex_space* out);
    int  (*draw_mesh)(void* user, const rsx_be_mesh* mesh, rsx_be_vertex_space* moved);
    void (*mesh_reset)(void* user);

    /* Clears, which are ordered against draws rather than folded into a pass:
     * a title draws the world, clears depth, and draws the weapon over it. */
    void (*clear_color)(void* user, u32 surface, const float rgba[4]);
    void (*clear_depth_stencil)(void* user, u32 depth, u32 flags,
                                float depth_value, u8 stencil);

    /* Present the named surface, and read a rectangle of one back. The rows
     * come back in the format the target was created with, so R,G,B,A for an
     * ordinary colour surface. */
    void (*present)(void* user, u32 surface);
    void (*readback)(void* user, u32 surface, u32 x, u32 y, u32 w, u32 h,
                     void* out, u32 out_pitch);

    /* mnc: optional. The top-left w x h of a colour target, without waiting: `done` gets a copy of
     * `context` and the pixels, rows without gaps between them, once the GPU has drawn what came before
     * this call. It runs inside a later call to the backend, on that call's thread, and must not call the
     * backend itself. Returns 0 when it cannot (too large, too many under way): then use readback. */
    int  (*readback_later)(void* user, u32 surface, u32 w, u32 h, rsx_be_readback_done done,
                           const void* context, u32 context_bytes);

    /* Optional: read a rectangle of a depth target back as floats in [0, 1],
     * `out_pitch` bytes per row. Returns 0 on success. The engine uses it to
     * store a depth buffer into guest memory when a texture reads those bytes
     * in a format of its own (a D24S8 buffer as A8R8G8B8, a Z16 shadow map as
     * DEPTH16); left NULL, such a texture reads guest memory as it is. */
    int  (*depth_readback)(void* user, u32 depth, u32 x, u32 y, u32 w, u32 h,
                           float* out, u32 out_pitch);
    /* Optional same-target colour feedback. Return a fresh, immutable texture
     * of the target's full physical extent and storage format. Its GPU copy
     * must execute after all preceding writes and before the next draw. The
     * engine owns the returned handle and releases it with texture_release.
     * 0 rejects the consuming draw; NULL retains the legacy guest-upload route. */
    u32 (*color_snapshot)(void* user, u32 surface);

    /* Optional. 3D textures (SET_TEXTURE_FORMAT dimension 3, CONTROL3 depth):
     * a volume of `depth` slices per level, each slice one upload of decoded
     * rows. A backend that leaves these NULL gets the first slice as a 2D
     * texture through texture_create/texture_upload, as before. */
    u32  (*texture_create_3d)(void* user, rsx_be_format fmt, u32 w, u32 h,
                              u32 depth, u32 mips, u32 remap, u32 rsx_fmt);
    void (*texture_upload_3d)(void* user, u32 texture, u32 z, u32 mip,
                              u32 w, u32 h, const void* src, u32 row_bytes);
    /* Nonzero when texture_upload is ordered after every draw already handed
     * to the backend, so rewriting a texture those draws sample is safe. The
     * engine then refreshes a changed 2D texture in place instead of creating
     * a new one and releasing the old (an allocation, a free and a wait for
     * the GPU each time). Zero keeps the create-and-swap. */
    int texture_upload_ordered;
    /* mnc: optional. texture_create and texture_upload for a new texture, for calls that may come while
     * another thread is in the backend recording draws (PS3RECOMP_ENG_DRAW_HELPER=2). 0: it cannot be
     * done beside them now, and the caller waits for the draws and takes the ordinary function. */
    u32 (*texture_create_beside)(void* user, rsx_be_format fmt, u32 w, u32 h, u32 mips, u32 faces, u32 remap, u32 rsx_fmt);
    int (*texture_upload_beside)(void* user, u32 texture, u32 face, u32 mip, u32 w, u32 h, const void* src,
                                 u32 row_bytes, u32 rows);
    /* mnc: optional, the same for texture_release; the caller vouches that no draw it has yet to hand
     * over or that is yet to be recorded names the texture. */
    int (*texture_release_beside)(void* user, u32 texture);
    /* mnc: optional. Get a pipeline ready for draws of this topology now, ahead of the first one. */
    void (*pipeline_prepare)(void* user, u32 pipeline, rsx_topology topology);
    /* Optional. A depth target's top-left w x h read as a texture of base
     * format `rsx_fmt` reads the bytes the zeta holds: a fresh texture (a
     * colour target for surface_view) whose texel is what depth_readback,
     * stored as eng_zdepth_to_guest stores it and decoded, gives.
     *  - A8R8G8B8 (0x85) of a Z24S8 zeta: R8G8B8A8, R = depth bits 15..8,
     *    G = bits 7..0, B = 0 (the stencil byte), A = bits 23..16, with
     *    round(depth * 0xFFFFFF) taken exactly;
     *  - DEPTH16 (0x92) of a Z16 zeta: R16 unorm of round(depth * 0xFFFF).
     * Any other format: 0. Made in command order, like
     * depth_snapshot, so no wait, and from the depth the draws so far left,
     * which may be the target the current pass still attaches; the engine
     * owns the handle. mnc: the backend may also return the handle it
     * returned last time for this depth and size, with the texels made again. 0 when the backend cannot; NULL keeps the store
     * through guest memory. */
    u32  (*depth_as_color)(void* user, u32 depth, u32 w, u32 h, u32 rsx_fmt);

    /* Optional, both or neither: clear_color and clear_depth_stencil limited
     * to the rectangle (x, y, w, h) of the target, in the engine's pixels
     * (the sample grid of an antialiased surface), w and h never 0. RSX
     * clears only what the scissor and the surface clip let through: a
     * split-screen title renders the left view, then clears and renders the
     * right one in the same target with the scissor on that half. The engine
     * calls these only for a clear whose scissor leaves part of the clip
     * alone; left NULL, such a clear covers the whole target, as before. */
    void (*clear_color_rect)(void* user, u32 surface, const float rgba[4],
                             u32 x, u32 y, u32 w, u32 h);
    void (*clear_depth_stencil_rect)(void* user, u32 depth, u32 flags,
                                     float depth_value, u8 stencil,
                                     u32 x, u32 y, u32 w, u32 h);

    /* Optional. depth_snapshot into `dst`, a texture an earlier depth_snapshot
     * of the same size returned, instead of a new one: the engine re-takes a
     * depth-bounds copy with it rather than allocating one per snapshot.
     * Ordered after every draw already handed over that samples `dst`.
     * Returns dst, or 0 when the backend cannot (the engine then takes a new
     * snapshot). */
    u32  (*depth_snapshot_into)(void* user, u32 depth, u32 dst);

    /* mnc: optional. The top-left w x h of a colour target as a texture of its
     * own, in the target's format (a colour target for surface_view, like
     * color_snapshot's). Made in command order: after the draws handed over so
     * far, before the next one. `dst` is a copy of the same size returned
     * earlier for this target, filled again and returned, or 0 for a new one;
     * the engine owns it and releases it with texture_release. 0 when the
     * backend cannot. The engine asks when a texture names only a corner of
     * the target it reads; left NULL, such a texture shows the whole target. */
    u32  (*color_corner)(void* user, u32 surface, u32 w, u32 h, u32 dst);
    /* mnc: optional. How many pixels the backend draws a colour target with for one of the guest's, across and
     * down: 1, or more when it renders at a higher resolution. Every other size and position here stays in
     * guest pixels; the engine only has to know for programs that read their own position (WPOS). Asked once
     * for each new target. */
    void (*target_scale)(void* user, u32 surface, float pixels[2]);
    /* mnc: optional. A title can ask for several samples a pixel, which lie side by side in a target that
     * much wider. How many of those `samples_x` the backend draws for a target of w x h samples: all, or 1
     * when it draws a pixel as a whole. For programs that read their own position, like target_scale. */
    u32  (*target_samples)(void* user, u32 w, u32 h, u32 samples_x);
    /* mnc: optional pair for settings that change while the title runs. take_settings is called after
     * each present, on the thread that draws; nonzero says that targets were made for another resolution
     * than new ones will be. target_outdated then says it for one colour or depth target. The engine
     * makes a new one in its place the next time the title draws into it. */
    int  (*take_settings)(void* user);
    int  (*target_outdated)(void* user, u32 target);
} rsx_draw_backend;

/* ---- the engine --------------------------------------------------------- */

/* Register the backend the engine drives. Passing NULL unregisters it. */
void rsx_draw_engine_set_backend(const rsx_draw_backend* backend);

/* Is the engine the path this run takes? True when PS3RECOMP_RSX_ENGINE names
 * "dispatch" (or the backend asked for it by default) and a backend has been
 * registered. Read once and cached, so it is cheap in the FIFO walker. */
int  rsx_draw_engine_enabled(void);

/* Called by a backend that wants the engine to be the default path with no
 * environment set. PS3RECOMP_RSX_ENGINE=vtable still turns it off. */
void rsx_draw_engine_set_default(int on);

/* A runner with its own RSX IO map supplies its address resolver before init.
 * NULL restores the toolkit's cellGcm mapping. */
void rsx_draw_engine_set_guest_memory(rsx_vertex_guest_ptr_fn reader, void* user);

int  rsx_draw_engine_init(u32 width, u32 height);
void rsx_draw_engine_shutdown(void);

/* One FIFO method, with its subchannel bits still on: the engine masks them
 * out itself, as rsx_live_draw_method (6902-6976) does, because a title whose
 * SPU-built command lists bind NV4097 to another subchannel would otherwise
 * write its state into the wrong register bank. */
void rsx_draw_engine_method(u32 method, u32 arg);
/* mnc: a run of consecutive method words that is a transform-constant upload, read big-endian
 * from the command buffer. 1: taken. 0: not such a run, hand the words over one by one. */
int  rsx_draw_engine_constant_run(u32 method, const u8* words, u32 count);
/* mnc: the same for a transform-program upload; `method` is a subchannel 0 method. */
int  rsx_draw_engine_program_run(u32 method, const u8* words, u32 count);
/* mnc: a command's method words, read big-endian from the command buffer, when each only sets
 * a register of the engine's state (rsx_dispatch_plain_run). `method` is a subchannel 0 method
 * (below 0x2000); `incrementing`: the words go to consecutive methods, otherwise all to
 * `method`. 1: taken. 0: not such a run, nothing done, hand the words over one by one. */
int  rsx_draw_engine_plain_run(u32 method, const u8* words, u32 count, int incrementing);
/* mnc: 1 when a word for `method` does nothing but set its register: a plain method (rsx_dispatch.h) that
 * the engine does not watch either. */
int  rsx_draw_engine_method_is_quiet(u32 method);
/* mnc: the engine's registers, for a caller that sets such ones itself (rsx_dispatch_plain_store); NULL
 * while the engine is not there. */
struct rsx_dispatch* rsx_draw_engine_registers(void);
/* mnc: the same for vertex data in the command buffer (rsx_dispatch_inline_run). */
int  rsx_draw_engine_inline_run(u32 method, const u8* words, u32 count, int incrementing);

/* mnc: a port's say in the slope factor of a draw's polygon offset, for a title whose own is too small for
 * what it does with the depth afterwards. Called on the thread that executes the RSX commands, for every
 * draw with an offset: the title's factor and the clip rectangle of its target, in guest pixels. Returns the
 * factor to use. Set it before the engine draws; NULL = the title's. */
typedef float (*rsx_polygon_slope_fn)(float slope, u32 x, u32 y, u32 w, u32 h);
void rsx_draw_engine_set_polygon_slope(rsx_polygon_slope_fn fn);

/* cellGcmSetDisplayBuffer, so the flip can resolve a buffer id to a surface
 * the engine has actually rendered rather than to whatever is bound. */
void rsx_draw_engine_set_display_buffer(u32 buffer_id, u32 location, u32 offset,
                                        u32 pitch, u32 width, u32 height);

/* The guest's SET_REFERENCE sync point: submit and wait, so a title spinning
 * on its fence sees the GPU catch up. */
void rsx_draw_engine_flush(void);

/* Present whatever the frame has recorded, for a host that drives the flip
 * itself rather than through the FIFO's 0xE944. */
void rsx_draw_engine_present(void);
/* A runner retiring a queued flip names the buffer explicitly. */
void rsx_draw_engine_present_buffer(u32 buffer_id);
/* A flip the engine never sees as 0xE944 (a 0xFEAD driver word or the SetFlip
 * HLE, both handled by cellGcmSys): remember the buffer for the host's next
 * rsx_draw_engine_present() without presenting now. */
void rsx_draw_engine_note_flip(u32 buffer_id);

/* mnc: with PS3RECOMP_ENG_DRAW_HELPER=1 the vertices of a draw may still be unread when the draw
 * returns (rsx_draw_queue.h). Whatever tells the guest that the RSX is past a draw must not
 * happen before they are read:
 *   a write to guest memory goes through rsx_draw_engine_write_in_turn, which has `write`
 *   called with it once they are, on another thread; 0 when nothing is outstanding, and
 *   the caller then writes at once;
 *   rsx_draw_engine_write_latest_in_turn is the same for GET, of which only the newest value
 *   matters: a value may be left out when a newer one follows. The end of a drain pass must
 *   write GET the plain way, or the last value could stay behind;
 *   anything else calls rsx_draw_engine_finish_vertices first, which waits until they are.
 * All are for the thread that executes RSX commands, and cost nothing when no draw waits. */
int  rsx_draw_engine_write_in_turn(void (*write)(u32 ea, u32 value), u32 ea, u32 value);
int  rsx_draw_engine_write_latest_in_turn(void (*write)(u32 ea, u32 value), u32 ea, u32 value);
void rsx_draw_engine_finish_vertices(void);

/* mnc: keeps the bones of a mesh that is drawn with RSX_DSP_MESH_SKIN until that draw is through. A bone is
 * three rows of four big-endian floats, from the mesh to where the bone has it. They come in two arrays,
 * and are numbered through both. *which: the number the draw names them by. For one thread at a time.
 * Returns 0 when it cannot: more than 256 bones, or no memory. */
int  rsx_draw_engine_put_bones(const u8* first, u32 first_count, const u8* second, u32 second_count, u32* which);

/* Guest memory and the surfaces the engine renders on the host GPU, kept
 * coherent around a 2D transfer (NV3089) that the FIFO walker performs on
 * guest memory. A title copies its rendered scene out to main memory for
 * post-processing, back into VRAM, and into its display buffer with such
 * transfers; on the engine those pixels exist only on the GPU.
 *
 * Before the transfer reads guest bytes, guest_read writes the pixels of any
 * engine surface in that rectangle back to guest memory. After it writes,
 * guest_wrote pushes the guest bytes into any engine surface the rectangle
 * falls in. `offset` is the rectangle's first byte, `pitch` the guest row
 * pitch, `w` and `h` in 32-bit pixels. Only 8-bit-per-channel surfaces laid
 * out with the same pitch take part; anything else is left alone. */
void rsx_draw_engine_guest_read(u32 location, u32 offset, u32 pitch, u32 w, u32 h);
void rsx_draw_engine_guest_wrote(u32 location, u32 offset, u32 pitch, u32 w, u32 h);

/* mnc: some titles use one piece of depth memory for two things in turn. Midnight Club LA draws its
 * shadow maps, an atlas of four tiles, where it later draws the depth of its HUD, and clears it
 * before each. The engine holds one image for an address, so the HUD wiped the atlas, and a host that
 * wants to keep a tile for another frame could not. After this call the passes at that address that have
 * no colour target get a depth image of their own, a texture at that address reads that one, and a
 * clear under a clip smaller than it clears no more than the clip. One address, a new one takes
 * its place; from any thread. The image that is kept apart starts out cleared to the far plane. */
void rsx_draw_engine_depth_apart(u32 location, u32 offset);

/* --- test hooks ---------------------------------------------------------- */

/* Draws that ran the guest's OWN programs in the last presented frame. A draw
 * through the built-in pair is not one of them. */
u32  rsx_draw_engine_guest_draws(void);

/* The centre pixel of the surface the last flip presented, as A8R8G8B8 --
 * the convention the RSX clear colour arrives in, so a host can compare the
 * two. Zero when nothing has been presented or the surface is not an
 * 8-bit-per-channel one. */
u32  rsx_draw_engine_readback_center(void);

/* ---- pieces the engine exposes for its own tests ------------------------ */
/*
 * These are the neutral parts the unit tests in libs/video/tests exercise
 * without a GPU: the surface set's keying, the texture cache's revalidation
 * and eviction, the pipeline key's stability, and restart-cut expansion.
 */

/* Decode the NV4097 render state out of the register file. */
void rsx_draw_engine_decode_render_state(const rsx_dispatch* rsx,
                                         rsx_be_render_state* out);

/* Fold the structural render state into a pipeline key. The alpha REFERENCE
 * and everything else that lives in a constant buffer are deliberately left
 * out, so a title changing constants per draw does not multiply pipelines --
 * rsx_live_draw.c's ld_hash_structural_render_state (3148-3187). */
u64  rsx_draw_engine_hash_render_state(const rsx_be_render_state* rs, u64 hash);

/* How many indices the topology expansion produces for `source_refs`
 * references cut at `cuts`, and the indices themselves. `indices` must have
 * room for the count. Triangle strips alternate winding per segment; a quad
 * strip pairs its vertices from each segment's own start, and a polygon is a
 * fan around each segment's own first vertex. */
u32  rsx_draw_engine_topology_index_count(u32 primitive, u32 source_refs,
                                          const u32* cuts, u32 cut_count);
void rsx_draw_engine_write_topology_indices(u32 primitive, u32 source_refs,
                                            const u32* cuts, u32 cut_count,
                                            const u32* occurrence_to_unique,
                                            u32* indices);

#ifdef __cplusplus
}
#endif
#endif /* PS3RECOMP_RSX_DRAW_ENGINE_H */
