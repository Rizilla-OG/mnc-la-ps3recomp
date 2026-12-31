/*
 * ps3recomp - NV4097 method dispatcher (Track B / LAYER 2)
 *
 * A clean-room register-file model of the RSX 3D engine's method interface:
 * dispatch(method, arg) stores every write into a 16 K-word register file
 * (mirroring the hardware, so a captured initial register state can seed it
 * with no side effects) and triggers execution callbacks for the handful of
 * methods that DO something (clear, begin/end, draw batches, program and
 * constant uploads, flip).
 *
 * Consumers read decoded state through the rsx_dsp_* getters; the dispatcher
 * itself touches no GPU API and no guest memory, so the same code can drive
 * the offline capture-replay harness and, later, the live FIFO consumer.
 *
 * Method numbers and bitfield layouts come from MIT sources only: the
 * envytools rnndb NV30-40 3D register database (tools/nv40_methods.py is
 * generated from it), Mesa's nv30 driver headers, and the psdevwiki RSX
 * notes (docs/PSDEVWIKI_REFS.md). RPCS3 was consulted as a read-only
 * semantics oracle (e.g. transform-program load auto-advance); no code
 * was copied.
 */

#ifndef PS3RECOMP_RSX_DISPATCH_H
#define PS3RECOMP_RSX_DISPATCH_H

#include "ps3emu/ps3types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RSX_DSP_NUM_REGS        (0x10000 / 4)
#define RSX_DSP_VP_INSTR        544              /* transform program slots  */
#define RSX_DSP_VP_WORDS        (RSX_DSP_VP_INSTR * 4)
#define RSX_DSP_NUM_CONSTANTS   512              /* vec4 transform constants */
#define RSX_DSP_NUM_VERTEX_ATTR 16
#define RSX_DSP_NUM_TEXTURES    16               /* fragment texture units   */

/* ZSTENCIL_CLEAR_VALUE (0x1D8C) after a reset: depth 1.0, stencil 0 in the
 * Z24S8 layout. The RSX puts it back at every flip as well (cellGcmSys.c). */
#define RSX_DSP_ZSTENCIL_CLEAR_RESET 0xFFFFFF00u

/* rsx_dsp_texture.format values (gcm public format byte, incl. the LN/UN
 * modifier bits: 0x20 = linear/no-swizzle, 0x40 = unnormalized coords) */
#define RSX_TEX_FMT_B8              0x81
#define RSX_TEX_FMT_A1R5G5B5        0x82
#define RSX_TEX_FMT_A4R4G4B4        0x83
#define RSX_TEX_FMT_R5G6B5          0x84
#define RSX_TEX_FMT_A8R8G8B8        0x85
#define RSX_TEX_FMT_DXT1            0x86
#define RSX_TEX_FMT_DXT23           0x87
#define RSX_TEX_FMT_DXT45           0x88
#define RSX_TEX_FMT_G8B8            0x8B
#define RSX_TEX_FMT_DEPTH24_D8      0x90
#define RSX_TEX_FMT_DEPTH16         0x92
#define RSX_TEX_FMT_LINEAR          0x20         /* modifier: no swizzle     */
#define RSX_TEX_FMT_UNNORM          0x40         /* modifier: texel coords   */
#define RSX_TEX_FMT_BASE_MASK       0x9F         /* format sans modifiers    */

/* rsx_dsp_vertex_attr.type values (NV4097 vertex array format field) */
#define RSX_VTX_TYPE_SNORM16    1
#define RSX_VTX_TYPE_FLOAT      2
#define RSX_VTX_TYPE_HALF       3
#define RSX_VTX_TYPE_UNORM8     4
#define RSX_VTX_TYPE_SINT16     5
#define RSX_VTX_TYPE_CMP32      6
#define RSX_VTX_TYPE_UINT8      7

/* CLEAR_BUFFERS argument bits (nouveau NV30_3D_CLEAR_BUFFERS layout) */
#define RSX_CLEAR_DEPTH         0x01
#define RSX_CLEAR_STENCIL       0x02
#define RSX_CLEAR_COLOR_R       0x10
#define RSX_CLEAR_COLOR_G       0x20
#define RSX_CLEAR_COLOR_B       0x40
#define RSX_CLEAR_COLOR_A       0x80

/* Memory locations (bit 31 of offsets / DMA context selectors) */
#define RSX_LOCATION_LOCAL      0
#define RSX_LOCATION_MAIN       1

/* Coverage classification for the report */
#define RSX_DSP_CLASS_TODO      0   /* stored in the register file only     */
#define RSX_DSP_CLASS_STATE     1   /* decoded by a getter the pipeline uses */
#define RSX_DSP_CLASS_EXEC      2   /* triggers an execution callback        */

/* Cap on one INLINE_ARRAY stream. A stream is bounded by a single
 * BEGIN_END pair, and titles use inline arrays for small immediate-mode
 * batches (UI quads, debug geometry); 64 KB is several hundred vertices of
 * a fat format. Overruns are counted, not silently truncated -- half a
 * vertex stream is worse than no draw. */
#define RSX_DSP_INLINE_MAX_BYTES 65536

typedef struct rsx_dispatch rsx_dispatch;

/* Execution sink: what the dispatcher calls when a method DOES something.
 * All state (clear color, primitive, attrib layout, ...) is read back from
 * the dispatcher via the getters below. Any callback may be NULL. */
typedef struct rsx_dispatch_sink {
    void* user;
    void (*clear)(void* user, const rsx_dispatch* rsx, u32 mask);
    void (*begin)(void* user, const rsx_dispatch* rsx, u32 primitive);
    void (*end)(void* user, const rsx_dispatch* rsx);
    /* DRAW_ARRAYS batch: consecutive vertices [first, first+count) */
    void (*draw_arrays)(void* user, const rsx_dispatch* rsx, u32 first, u32 count);
    /* DRAW_INDEX_ARRAY batch: consecutive indices [first, first+count) */
    void (*draw_index_array)(void* user, const rsx_dispatch* rsx, u32 first, u32 count);
    /* INLINE_ARRAY batch: the vertices were pushed through the FIFO itself
     * rather than fetched from memory, so they arrive here instead of as a
     * (first, count) range. `data` is the raw stream in guest byte order and
     * `bytes` its length; the layout is the ordinary VTXFMT declaration --
     * see the note on M_INLINE_ARRAY in rsx_dispatch.c. Delivered at END. */
    void (*inline_array)(void* user, const rsx_dispatch* rsx,
                         const u8* data, u32 bytes);
    void (*flip)(void* user, const rsx_dispatch* rsx, u32 arg);
    /* A completed ATTR0 DATA3F/DATA4F inside BEGIN emits one vertex.
     * Snapshot the current attributes now; later register writes replace them.
     * Array formats, offsets and frequencies do not describe this stream. */
    void (*immediate_vertex)(void* user, const rsx_dispatch* rsx);
    /* mnc: RSX_DSP_MESH_DRAW was written: draw a whole mesh, outside BEGIN/END. */
    void (*mesh)(void* user, const rsx_dispatch* rsx);
} rsx_dispatch_sink;

/* mnc: commands of our own, in method numbers the RSX does not use. A title's port that knows a
 * mesh never changes can have it drawn as a triangle list from GPU memory (rsx_draw_engine.c,
 * eng_mesh_*): the vertex attributes as for any draw, then these four, the last one draws.
 *   LIST      where the packed index list is, an offset into main memory as the RSX has it
 *   BYTES     its size, rounded up
 *   VERTICES  vertices of the mesh
 *   DRAW      indices it unpacks to */
#define RSX_DSP_MESH_LIST      0x0240u
#define RSX_DSP_MESH_BYTES     0x0244u
#define RSX_DSP_MESH_VERTICES  0x0248u
#define RSX_DSP_MESH_DRAW      0x024Cu
/* Before these, for a mesh whose attributes are in the packed form of Edge's geometry jobs
 * (rsx_mesh_packed.h). It holds for one mesh.
 *   PACKED    bit n: attribute n is packed. Attribute 0 is a position, given as three 16-bit
 *             integers; any other is a unit vector, given as three bytes. Bit 16 + n
 *             (PACKED_SIGN << n): the vector's fourth part is the sign packed with it, not 1
 *   + 4, 8, 12  what is added to x, y and z of the position, signed */
#define RSX_DSP_MESH_PACKED    0x0250u
#define RSX_DSP_MESH_PACKED_SIGN 0x10000u
/* Also before these, for a mesh that is drawn mirrored in the ground. It holds for one mesh.
 *   MIRROR    1
 *   + 4       the level to mirror at, a float
 *   + 8       where every vertex has its four bytes of limits for it, an offset into main memory */
#define RSX_DSP_MESH_MIRROR    0x0260u
/* Also before these, for a part of a car that has dents (rsx_mesh_dent, rsx_mesh_packed.h). It holds for
 * one mesh.
 *   DENTS     where the table of the car's dents is, an offset into main memory
 *   + 4       rsx_mesh_dents_state of the table and of what follows: another one, another shape
 *   + 8, 12, 16  from the part to the car, three floats
 *   + 20, 24  four half floats: the point in the car that dents go towards, and their strength
 *   + 28      0, or for packed normals (attribute 2) that turn with the dents: where the packed tangents
 *             are, an offset into main memory. They are as far apart as the normals */
#define RSX_DSP_MESH_DENTS     0x0290u
/* Also before these, for a mesh that is moved by bones (rsx_mesh_skin, rsx_mesh_packed.h). It holds for
 * one mesh.
 *   SKIN      how many bones there are
 *   + 4       which ones: the number rsx_draw_engine_put_bones gave for them
 *   + 8       where every vertex has its eight bytes of weights, an offset into main memory */
#define RSX_DSP_MESH_SKIN      0x0270u
/* In place of the 32 registers of the vertex attributes (0x1740.. and 0x1680..), for any of these meshes: only those
 * that the mesh has, all words to this one method. First a mask, bit n for attribute n, then the format and the
 * offset of each of them, the lowest number first. The others are switched off (format 2, offset 0). */
#define RSX_DSP_MESH_ARRAYS    0x027Cu

struct rsx_dispatch {
    u32 regs[RSX_DSP_NUM_REGS];       /* register file: regs[method >> 2]   */
    u32 vp[RSX_DSP_VP_WORDS];         /* transform (vertex) program words   */
    u32 constants[RSX_DSP_NUM_CONSTANTS][4]; /* vec4 f32 bit patterns       */

    rsx_dispatch_sink sink;

    int in_begin_end;                 /* between BEGIN_END(prim) and (0)    */
    u32 current_primitive;

    u32 inline_len;                   /* bytes accumulated this primitive   */
    u32 inline_dropped;               /* streams lost to the cap            */

    u32 vp_changes;                   /* mnc: goes up whenever a word of vp changes (wraps) */
    /* mnc: goes up whenever a register of the surface, the viewport, the blending, the depth and
     * stencil tests or the culling gets another value (wraps): what was decoded from them is good
     * for as long as this stays. rsx_dispatch.c, is_state_method, has the list. */
    u32 state_changes;
    u32 arrays_left;                  /* mnc: RSX_DSP_MESH_ARRAYS: attributes still to come, by bits */
    u32 arrays_have_format;           /* mnc: the next word is the offset of the lowest of them, not its format */

    /* coverage accounting */
    u32 seen[RSX_DSP_NUM_REGS];       /* per-register write count           */
    u8  klass[RSX_DSP_NUM_REGS];      /* RSX_DSP_CLASS_*                    */

    /* INLINE_ARRAY accumulation, reset at every BEGIN_END(prim). A fixed
     * buffer rather than a grown allocation because rsx_dispatch_init
     * memsets the whole struct, which would drop a pointer on the floor.
     *
     * LAST on purpose. Sitting it next to current_primitive pushed seen[]
     * and klass[] 64 KB away from the register file, and those three are
     * touched together on EVERY method write: The Simpsons Game, which
     * emits no inline arrays at all, still lost an order of magnitude of
     * poll rate in the regression gate purely from the added stride. */
    u8  inline_data[RSX_DSP_INLINE_MAX_BYTES];
};

/* ---- lifecycle -------------------------------------------------------- */

void rsx_dispatch_init(rsx_dispatch* rsx, const rsx_dispatch_sink* sink);

/* Seed the register file / transform program from a captured initial state.
 * No side effects, no callbacks — mirrors loading hardware context. */
void rsx_dispatch_seed_registers(rsx_dispatch* rsx, const u32* regs, u32 count);
void rsx_dispatch_seed_transform_program(rsx_dispatch* rsx, const u32* words, u32 count);
void rsx_dispatch_seed_transform_constants(rsx_dispatch* rsx, const u32* words, u32 count);

/* Dispatch one register write. */
void rsx_dispatch_method(rsx_dispatch* rsx, u32 method, u32 arg);

/* mnc: dispatch a run of `count` register writes to consecutive methods from `method` on, the
 * values read big-endian from `words` (the command buffer, as the guest wrote it), when the
 * whole run is a transform-constant upload: the load slot (VP_UPLOAD_CONST_ID, 0x1EFC) followed
 * by words of the 32-register constant window (0x1F00..0x1F7C), or words of the window alone.
 * A game loads every matrix that way, one command each, and those words are most of a frame's:
 * over 2.5 million of them a second in Midnight Club LA's free roam, about three commands a
 * draw (GCM_METHOD_HIST).
 * The constants end up exactly as rsx_dispatch_method leaves them; the window's own registers and
 * write counts, which nothing reads, stay as they were. Returns 1 when the run was taken; 0 when it is not such a run, or RSX_CONST_LOG is on, and
 * nothing was done: the caller then dispatches the words one at a time. */
int rsx_dispatch_constant_run(rsx_dispatch* rsx, u32 method, const u8* words, u32 count);

/* mnc: the same for the transform program: `count` words, whole instructions, for the upload
 * window (0x0B80..0x0BFC) from `method` on. Midnight Club LA loads its vertex programs over 500
 * times a frame, 85,000 words, most of them for a program that is there already. Program and load
 * pointer end up exactly as rsx_dispatch_method leaves them, the window's registers stay as they were.
 * Returns 1 when the run was taken; 0 when it is not such a run, and nothing was done. */
int rsx_dispatch_program_run(rsx_dispatch* rsx, u32 method, const u8* words, u32 count);

/* mnc: `count` method words, big-endian as they lie in the command buffer, when every one of
 * them only sets a register: a method for which rsx_dispatch_method counts the write, stores
 * the value and does nothing else (no callback, no vertex constant, no upload window). Most
 * command headers of a frame are such writes: vertex array formats and offsets, render state.
 * `incrementing` says the words go to consecutive methods from `method`; otherwise all go to
 * `method`. The registers and write counts end up exactly as rsx_dispatch_method leaves them.
 * Returns 1 when the run was taken; 0 when some word's method does more than set a register,
 * and nothing was done. RSX_PLAIN_CHECK=1 tests the table of such methods against
 * rsx_dispatch_method itself when it is built, and reports. */
int rsx_dispatch_plain_run(rsx_dispatch* rsx, u32 method, const u8* words, u32 count, int incrementing);
/* mnc: what rsx_dispatch_plain_run does for `count` consecutive methods from register `idx` on, for a
 * caller that knows them to be such (rsx_dispatch_is_plain_run). */
void rsx_dispatch_plain_store(rsx_dispatch* rsx, u32 idx, const u8* words, u32 count);
/* mnc: `count` words of vertex data in the command buffer (INLINE_ARRAY, 0x1818), given as for
 * rsx_dispatch_plain_run. Midnight Club LA sends some 13,000 a frame. The register, its write count
 * and the collected stream end up exactly as rsx_dispatch_method leaves them. Returns 1 when the
 * run was taken; 0 when it is another method or does not fit into the stream, and nothing was
 * done. */
int rsx_dispatch_inline_run(rsx_dispatch* rsx, u32 method, const u8* words, u32 count, int incrementing);
/* mnc: a whole RSX_DSP_MESH_ARRAYS command, given as for rsx_dispatch_plain_run. Returns 1 when it was taken; 0 when it
 * is not a complete one, and nothing was done. */
int rsx_dispatch_mesh_arrays(rsx_dispatch* rsx, const u8* words, u32 count);
/* mnc: the test alone: 1 when rsx_dispatch_plain_run would take this run. */
int rsx_dispatch_is_plain_run(u32 method, u32 count, int incrementing);

/* ---- decoded state getters -------------------------------------------- */

static inline u32 rsx_dsp_reg(const rsx_dispatch* rsx, u32 method)
{
    return rsx->regs[(method & 0xFFFFC) >> 2];
}

/* CLEAR_COLOR_VALUE: A8R8G8B8 */
u32  rsx_dsp_clear_color(const rsx_dispatch* rsx);
/* CLEAR_DEPTH_VALUE: depth [8:31], stencil [0:7] */
u32  rsx_dsp_clear_zstencil(const rsx_dispatch* rsx);

/* Surface (render target) state */
typedef struct rsx_dsp_surface {
    u32 color_format;    /* SURFACE_FORMAT color field (5 = A8R8G8B8)      */
/* SET_SURFACE_FORMAT colour field: FP16 RGBA, the HDR target format. */
#define RSX_SURFACE_FMT_F_W16Z16Y16X16 0xB
    u32 depth_format;
    u32 raster_type;     /* 1 = pitch (linear), 2 = swizzle                */
    u32 clip_x, clip_y, clip_w, clip_h;
    u32 color_offset[4];
    u32 color_pitch[4];
    u32 color_location[4];  /* RSX_LOCATION_* from the DMA context handle  */
    u32 color_target;       /* RT_ENABLE selector                          */
    u32 zeta_offset;
    u32 zeta_pitch;
    u32 zeta_location;
    /* SURFACE_FORMAT antialias field (bits 12-15) and the sample grid it
     * implies. An antialiased surface is held at its sample resolution, as
     * in guest memory: DIAGONAL_CENTERED_2 (3) is 2x1 samples per pixel,
     * SQUARE_CENTERED_4 (4) and SQUARE_ROTATED_4 (5) are 2x2. clip_x/y/w/h
     * above are already multiplied by it; the viewport and scissor registers
     * stay in pixels, so consumers scale them by aa_sx/aa_sy. */
    u32 antialias, aa_sx, aa_sy;
} rsx_dsp_surface;
void rsx_dsp_get_surface(const rsx_dispatch* rsx, rsx_dsp_surface* out);

/* Viewport: offset/size in window coords + scale/translate transform */
typedef struct rsx_dsp_viewport {
    u32 x, y, w, h;
    float scale[4];      /* VIEWPORT_SCALE x,y,z,w                          */
    float translate[4];  /* VIEWPORT_TRANSLATE x,y,z,w                      */
} rsx_dsp_viewport;
void rsx_dsp_get_viewport(const rsx_dispatch* rsx, rsx_dsp_viewport* out);

/* Vertex attribute stream layout (VTXFMT / VTXBUF_OFFSET registers) */
typedef struct rsx_dsp_vertex_attr {
    u32 type;            /* RSX_VTX_TYPE_*; 0 = disabled                    */
    u32 size;            /* component count 0..4                            */
    u32 stride;          /* bytes                                           */
    u32 frequency;
    u32 offset;          /* into location's address space                   */
    u32 location;        /* RSX_LOCATION_*                                  */
} rsx_dsp_vertex_attr;
void rsx_dsp_get_vertex_attr(const rsx_dispatch* rsx, u32 index, rsx_dsp_vertex_attr* out);

/* VERTEX_DATA_BASE_OFFSET / BASE_INDEX applied on top of attr offsets */
u32 rsx_dsp_vertex_data_base_offset(const rsx_dispatch* rsx);
u32 rsx_dsp_vertex_data_base_index(const rsx_dispatch* rsx);

/* RSX adds the element-base index to indexed draws in a 20-bit domain before
 * vertex fetch. Non-indexed array draws use their range.first directly.
 * The index-array element width controls only how the raw index is read; it
 * does not truncate the resolved address back to 16 bits. */
static inline u32 rsx_dsp_resolve_vertex_index(u32 index, u32 base_index)
{
    return (index + base_index) & 0x000FFFFFu;
}

/* VERTEX_DATA_BASE_OFFSET is added to an array's offset and the sum is taken
 * modulo 2^28 (the size of a location's address space) before it is
 * translated through the array's location, for local and main memory alike.
 * Resistance: Fall of Man relies on the wrap: its world lighting stream sits
 * at base + offset = 0x1Fxxxxxx, which is local 0x0Fxxxxxx. The element
 * offset (index * stride) is added after the mask. */
static inline u32 rsx_dsp_resolve_vertex_offset(u32 base_offset, u32 array_offset)
{
    return (base_offset + array_offset) & 0x0FFFFFFFu;
}

/* Index array state (IDXBUF_OFFSET / IDXBUF_FORMAT) */
typedef struct rsx_dsp_index_array {
    u32 offset;
    u32 location;
    u32 is_u32;          /* 1 = 32-bit indices, 0 = 16-bit                  */
} rsx_dsp_index_array;
void rsx_dsp_get_index_array(const rsx_dispatch* rsx, rsx_dsp_index_array* out);

/* Fragment texture unit state (TEX_OFFSET/FORMAT/WRAP/ENABLE/SWIZZLE/FILTER/
 * NPOT_SIZE at 0x1A00 + unit*0x20, pitch from TEX_SIZE1 at 0x1840 + unit*4) */
typedef struct rsx_dsp_texture {
    u32 enabled;         /* TEX_ENABLE (control0) bit 31                    */
    u32 offset;          /* byte offset into location's address space       */
    u32 location;        /* RSX_LOCATION_* (from the format DMA selector)   */
    u32 format;          /* RSX_TEX_FMT_* byte incl. LN/UN modifier bits    */
    u32 dimension;       /* 1/2/3 = 1D/2D/3D                                */
    u32 cubemap;
    u32 mipmaps;         /* level count                                     */
    u32 width, height;   /* from TEX_NPOT_SIZE (image rect)                 */
    u32 pitch;           /* bytes per row (TEX_SIZE1 [0:19]); 0 for po2     */
    u32 depth;           /* TEX_SIZE1 [20:31]                               */
    u32 wrap;            /* raw TEX_ADDRESS word (wrap s/t/r, anisobias)    */
    u32 remap;           /* raw component-remap (swizzle) word              */
    u32 filter;          /* raw min/mag filter word (TEX_FILTER)            */
    u32 control0;        /* raw TEX_CONTROL0 word (enable[31], LOD fields)  */
    u32 border_color;
} rsx_dsp_texture;
void rsx_dsp_get_texture(const rsx_dispatch* rsx, u32 unit, rsx_dsp_texture* out);

/* Vertex-texture units (NV4097_SET_VERTEX_TEXTURE_* at
 * 0x900 + unit*0x20). Transform-program TXL instructions use these for
 * per-instance placement and displacement data. */
#define RSX_DSP_NUM_VERTEX_TEXTURES 4
#define RSX_TEX_FMT_W16Z16Y16X16_FLOAT 0x9A
#define RSX_TEX_FMT_W32Z32Y32X32_FLOAT 0x9B
#define RSX_TEX_FMT_X32_FLOAT          0x9C
#define RSX_TEX_FMT_Y16X16_FLOAT       0x9F

typedef struct rsx_dsp_vertex_texture {
    u32 enabled;
    u32 offset;
    u32 location;
    u32 format;
    u32 dimension;
    u32 cubemap;
    u32 mipmaps;
    u32 width, height;
    u32 pitch;
    u32 depth;
    u32 wrap;
    u32 filter;
    u32 control0;
    u32 border_color;
} rsx_dsp_vertex_texture;
void rsx_dsp_get_vertex_texture(const rsx_dispatch* rsx, u32 unit,
                                rsx_dsp_vertex_texture* out);

/* Transform constants as floats (vec4 slot) */
static inline const u32* rsx_dsp_constant(const rsx_dispatch* rsx, u32 slot)
{
    return rsx->constants[slot < RSX_DSP_NUM_CONSTANTS ? slot : 0];
}

/* Fragment program: SHADER_PROGRAM register (offset | dma-context in [1:0],
 * 1 = local, 2 = main). Returns the byte offset, *location gets RSX_LOCATION_*. */
u32 rsx_dsp_fragment_program(const rsx_dispatch* rsx, u32* location);

/* SHADER_CONTROL raw word (register count, fp16-output flag, ...) */
u32 rsx_dsp_shader_control(const rsx_dispatch* rsx);

/* Transform program execution start slot (VP_START_FROM_ID) */
u32 rsx_dsp_vp_start(const rsx_dispatch* rsx);

/* Primitive restart (NV4097_SET_RESTART_INDEX_ENABLE/_INDEX): a sentinel
 * index value that ends the current TRIANGLE_STRIP/FAN run with NO
 * connecting triangle to whatever comes next. index_is_u32 selects which
 * width rule applies (RPCS3 oracle: rsx_methods.h restart_index_enabled()
 * disables restart for 16-bit index buffers if the configured value
 * doesn't fit in 16 bits). */
int rsx_dsp_restart_index_enabled(const rsx_dispatch* rsx, int index_is_u32);
u32 rsx_dsp_restart_index(const rsx_dispatch* rsx);

/* Per-attribute immediate/default value (VTX_ATTR_4F register block):
 * what a disabled vertex attribute reads as. Falls back to (0,0,0,1) when
 * the register block was never written. */
void rsx_dsp_vertex_default(const rsx_dispatch* rsx, u32 index, float out[4]);

#ifdef __cplusplus
}
#endif
#endif /* PS3RECOMP_RSX_DISPATCH_H */
