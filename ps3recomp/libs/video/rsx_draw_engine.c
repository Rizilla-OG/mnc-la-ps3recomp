/*
 * ps3recomp - platform-neutral RSX draw engine (see rsx_draw_engine.h)
 *
 * The orchestration carried across from libs/video/rsx_live_draw.c, the
 * NV4097 -> D3D12 engine a title has shipped on. Line numbers in the comments
 * below are that file's, so the two can be read side by side; the file itself
 * is vendored and stays exactly as it is.
 *
 * What is deliberately left out, because it is not renderer behaviour a title
 * needs: the shader disk cache, movie mode and its compositor, the a010
 * probe, and every YZ_PERF_PROFILE block.
 */
#include "rsx_draw_engine.h"

#include "rsx_fp_decompiler.h"
#include "rsx_primitives.h"
#include "rsx_restart_cuts.h"
#include "rsx_tiling.h"
#include "rsx_vertex_formats.h"
#include "rsx_vp_decompiler.h"

#include <fenv.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(__SSE4_1__)
#include <smmintrin.h>   /* mnc: dc_push_index_run's wide loop */
#endif
#if defined(__AVX2__)
#include <immintrin.h>   /* mnc: eng_index_range, eng_index_write */
#endif
#include "ps3emu/log_first.h"
#include "ps3emu/ps3_hold.h"
#include "rsx_draw_queue.h"   /* mnc: draws' vertices are decoded behind the RSX thread */
#include "rsx_mesh_packed.h"   /* mnc: meshes in the packed form of Edge's geometry jobs */
#include "rsx_pipeline_store.h"   /* mnc */
#include "rsx_pixel_program.h"   /* mnc: fragment programs given as a program and its constants */
#include "rsx_texture_check.h"   /* mnc: textures are compared ahead of it */

/* Guest memory and the RSX offset resolvers, declared the way every backend
 * that reads guest data declares them (rsx_vertex_fetch.h). */
extern u8* vm_base;
u32 cellGcmResolveLocated(int local, u32 offset);
/* cellGcmSys.c: the display buffers registered before the engine came up. */
void cellGcm_replay_display_buffers_to_engine(void);
/* Non-zero only when the offset's page is in the IO table, so a caller can
 * tell IO-mapped main memory from "assume VRAM". */
u32 cellGcmResolveIO(u32 offset);
/* The guest VM's OOB guard: the size a host backed, or 0 for "the whole 32-bit
 * space is backed and no check is needed" (runtime/memory/vm.h). */
extern u32 ppu_vm_size;

/* ------------------------------------------------------------------------- */

/* mnc: 64 -> 256. Midnight Club LA uses more than 64 colour and depth targets within two frames in
 * gameplay (shadow maps, reflections, post chains), so "table full, none evicted" dropped targets
 * and the world rendered to nowhere. The tables are scanned linearly; 256 is still cheap. */
#define ENG_MAX_SURFACES   256
#define ENG_MAX_ZDEPTHS    256
#define ENG_MAX_TEXTURES   RSX_DRAW_ENGINE_TEXTURE_CACHE
#define ENG_TEXTURE_CHAINS 4096u   /* mnc: a power of two */
#define ENG_MAX_VTEXTURES  64
#define ENG_MAX_PIPELINES  8192
#define ENG_PIPELINE_INDEX 16384u        /* open-addressed key index, 2x the table */
#define ENG_VP_MEMO        256  /* mnc: a power of two; was 8, but a frame of Midnight Club LA cycles through many more */
#define ENG_MAX_BATCHES    256
#define ENG_VERT_STRIDE    (RSX_DSP_NUM_VERTEX_ATTR * 16u)
#define ENG_INVALID        0xFFFFFFFFu
/* Guest textures larger than this are a misdecoded register, not an image;
 * rsx_live_draw.c rejects the same 4096 bound (2033). */
#define ENG_MAX_TEX_DIM    4096u
/* A surface declaration beyond this is a guest pointer read as clip
 * dimensions. rsx_live_draw.c's surface-guard (2625) preserves the existing
 * target rather than destroying a live one. */
#define ENG_MAX_SURFACE_DIM 8192u

/* VPConst: the transform constants, vp_posscale, vp_posoffset, and the Metal
 * translator's vp_pointsize row (rsx_vp_decompiler.h). */
#define ENG_VP_CB_BYTES    ((RSX_DSP_NUM_CONSTANTS + 3) * 16u)
#define ENG_FP_MAX_BYTES   0x10000u

#define M_ALPHA_TEST_ENABLE   0x0304
#define M_ALPHA_FUNC          0x0308
#define M_ALPHA_REF           0x030C
#define M_BLEND_ENABLE        0x0310
#define M_BLEND_SFACTOR       0x0314
#define M_BLEND_DFACTOR       0x0318
#define M_BLEND_COLOR         0x031C
#define M_BLEND_EQUATION      0x0320
#define M_BLEND_COLOR2        0x037C
#define M_COLOR_MASK          0x0324
#define M_STENCIL_TEST_ENABLE 0x0328
#define M_STENCIL_MASK        0x032C
#define M_STENCIL_FUNC        0x0330
#define M_STENCIL_FUNC_REF    0x0334
#define M_STENCIL_FUNC_MASK   0x0338
#define M_STENCIL_OP_FAIL     0x033C
#define M_STENCIL_OP_ZFAIL    0x0340
#define M_STENCIL_OP_ZPASS    0x0344
#define M_TWO_SIDED_STENCIL   0x0348
#define M_BACK_STENCIL_FUNC   0x0350
#define M_BACK_STENCIL_OP_FAIL  0x035C
#define M_BACK_STENCIL_OP_ZFAIL 0x0360
#define M_BACK_STENCIL_OP_ZPASS 0x0364
#define M_DEPTH_BOUNDS_ENABLE 0x0380
#define M_DEPTH_BOUNDS_MIN    0x0384
#define M_DEPTH_BOUNDS_MAX    0x0388
#define M_SCISSOR_HORIZONTAL  0x08C0
#define M_SCISSOR_VERTICAL    0x08C4
#define M_DEPTH_FUNC          0x0A6C
#define M_DEPTH_WRITE         0x0A70
#define M_DEPTH_TEST_ENABLE   0x0A74
#define M_ZSTENCIL_CLEAR      0x1D8C
#define M_POLY_OFFSET_POINT   0x0A60
#define M_POLY_OFFSET_LINE    0x0A64
#define M_POLY_OFFSET_FILL    0x0A68
#define M_POLY_OFFSET_FACTOR  0x0A78
#define M_POLY_OFFSET_BIAS    0x0A7C
#define M_ZMIN_MAX_CONTROL    0x1D78
/* Point state. NV4097_SET_POINT_SIZE 0x1EE0 is an f32 in pixels;
 * NV4097_SET_VERTEX_ATTRIB_OUTPUT_MASK 0x1FF4 (the NV40 VP_RESULT_EN) has a
 * bit per vertex-program output, and RSX_VP_OUTPUT_MASK_POINT_SIZE is the
 * point-size output's. Sources are listed at the vp_pointsize row,
 * rsx_vp_decompiler.h. */
#define M_POINT_SIZE            0x1EE0
#define M_VERTEX_OUTPUT_MASK    0x1FF4

/* ---- module state -------------------------------------------------------- */

typedef struct {
    u32 location, offset;
    u32 w, h;
    u32 pitch;              /* guest bytes per row, from SET_SURFACE_PITCH */
    u32 aa_grid;            /* samples per pixel, aa_sx | aa_sy << 8          */
    rsx_be_format fmt;
    u32 handle;
    u32 feedback;          /* last immutable own-target copy, engine-owned */
    u64 feedback_pass;     /* g.pass_serial that copy may still be shared in, or 0 */
    u64 color_serial;       /* g.write_serial of the last colour write, or 0 */
    int guest_dirty;        /* rendered since guest memory last got a copy   */
    u32 last_use;           /* g.frames when last bound, sampled or presented */
    u32 corner;             /* mnc: copy of its top-left corner_w x corner_h, or 0 (eng_surface_corner) */
    u32 corner_w, corner_h;
    u64 corner_serial;      /* mnc: color_serial that copy was made at */
    int corner_valid;       /* mnc: 0 = the target changed in a way color_serial does not count */
    u32 main_drawn_frame;   /* mnc: g.frames a main-memory pass into it last ended */
    int bgr;                /* mnc: last bound as A8B8G8R8 / X8B8G8R8 (see eng_view_remap) */
    float wpos_factor[2];   /* mnc: guest pixels per host pixel, less 1: across, down (rsx_draw_backend.target_scale) */
    int outdated;           /* mnc: made for another resolution: the next draw into it gets a new one */
} eng_surface;

typedef struct {
    u32 location, offset;
    u32 w, h;
    u32 handle;
    u32 snapshot;          /* sampleable copy, or 0                        */
    u32 snap_w, snap_h;    /* the region that copy holds                    */
    int cleared;
    int had_write;
    int snapshot_valid;
    u64 depth_serial;      /* g.write_serial of the last depth write or clear */
    int guest_dirty;       /* written since guest memory last got a copy     */
    u32 zfmt, pitch;       /* SURFACE_FORMAT depth field and zeta pitch then */
    u32 used_w, used_h;    /* the clip that write went through              */
    int used_origin;       /* mnc: written under a clip origin: used_* only grow */
    u32 conv;              /* depth_as_color of the depth at conv_serial, or 0 */
    u32 conv_w, conv_h, conv_fmt;
    int outdated;           /* mnc: made for another resolution: the next draw into it gets a new one */
    u64 conv_serial;
    u32 last_use;          /* g.frames when last bound or sampled             */
    u32 ext_w, ext_h;      /* the largest clip it was bound with: past it,
                            * nothing was drawn or cleared (eng_clear_rect) */
    u32 dbz_copy;          /* float copy for the emulated depth-bounds test */
    u32 dbz_w, dbz_h;
    u64 dbz_serial;        /* depth_serial that copy holds                 */
    u32 dbz_pass;          /* s_dbz_pass_id when that copy was taken       */
    int apart;             /* mnc: only for the passes without a colour target (rsx_draw_engine_depth_apart) */

} eng_zdepth;

typedef struct {
    u32 location, offset, format, width, height, pitch, remap, cubemap;
    u32 handle;
    u64 content_hash;
    u64 sparse_hash;            /* eng_texture_sparse_hash, the per-frame check */
    u32 last_full_frame;        /* g.frames of the last full content hash */
    u32 last_hash_frame;
    u64 last_use_serial;
    u32 depth;                  /* slices of a 3D texture, else 1 */
    u32 levels;                 /* SET_TEXTURE_FORMAT mipmap count it was built with */
    int rewritten;              /* guest bytes rewritten by the engine itself */
    u32 span;                   /* mnc: its bytes in guest memory (eng_texture_span) */
    u32 changed_frame;          /* mnc: g.frames when new bytes were last seen, 0 = never */
    u16 same_looks;             /* mnc: full hashes in a row that found nothing new */
    u16 sly;                    /* mnc: it has changed in a way the samples did not show */

} eng_texture;

typedef struct {
    u64 key;
    u32 handle;
    u8 fixed;
    u16 tex_used;           /* units the pixel program samples */
    /* mnc: the constant rows its vertex program can read (eng_vp_constant_runs); one run
     * of all 512 for the built-in program and for a program that can reach any row */
    u8 n_vp_runs;
    rsx_be_constant_run vp_runs[RSX_BE_MAX_CONSTANT_RUNS];
    u64 fp_hash;            /* eng_fp_debug_hash of the guest fragment program */
} eng_pipeline;

typedef struct { u32 first, count; } eng_batch;

/* A vertex program's identity hash, remembered with the exact bytes it was
 * computed from: the transform program changes only on upload, but every
 * draw re-derives the pipeline key from it. */
typedef struct {
    const u8* uc;
    u32 bytes;
    u64 seed, hash;
    /* mnc: two more facts of the same bytes that every draw worked out again: the inputs
     * the program reads (rsx_vp_analyze_inputs; 0 when the analysis cannot be used, which
     * means all sixteen) and whether it tests the branch bits (rsx_vp_uses_branch_bits) */
    u32 input_mask;
    u8 branch_bits_used;
    u8 texture_units;                    /* the vertex texture units it reads (rsx_vp_texture_units) */
    u8 copy[RSX_DSP_VP_INSTR * 16u];
} eng_vp_memo;

typedef struct {
    u32 location, offset, pitch, width, height;
    int valid;
} eng_display_buffer;

static struct {
    const rsx_draw_backend* be;
    int ready;
    int default_on;
    u32 width, height;

    rsx_dispatch rsx;
    rsx_dsp_texture decoded_textures[RSX_DSP_NUM_TEXTURES];
    u32 decoded_textures_valid;

    eng_surface surfaces[ENG_MAX_SURFACES];
    u32 n_surfaces;
    eng_zdepth zdepths[ENG_MAX_ZDEPTHS];
    u32 n_zdepths;
    eng_texture textures[ENG_MAX_TEXTURES];
    u32 n_textures;
    /* mnc: textures[] by key (eng_texture_chain): each chain's first place and each place's next
     * one, + 1, 0 = end */
    u16 texture_chains[ENG_TEXTURE_CHAINS];
    u16 texture_next[ENG_MAX_TEXTURES];
    eng_pipeline pipelines[ENG_MAX_PIPELINES];
    u32 n_pipelines;
    u16 pipeline_index[ENG_PIPELINE_INDEX];   /* pipelines[] slot + 1, 0 = empty */
    eng_vp_memo vp_memo[ENG_VP_MEMO];   /* mnc: each program in the place eng_vp_memo_place gives it */
    /* mnc: the vertex program the last draw used: where it starts, what rsx.vp_changes was, and
     * what was found out about it. While both are the same the program is. instrs 0: none yet */
    struct { u32 start, changes, instrs; const eng_vp_memo* facts; } vp_last;
    /* mnc: units whose decoded texture is a cube map, a 3D texture, addressed in texels */
    u32 cube_units, volume_units, unnorm_units;
    eng_display_buffer display_buffers[8];

    u32 frames;
    u64 texture_use_serial;
    u32 guest_draws;
    u32 last_guest_draws;
    u32 last_present_surface;
    u32 last_flip_buffer;
    u64 write_serial;       /* orders colour and depth writes to one address */
    /* The pass the engine is in: a run of draws and clears into one unchanged
     * colour target set and zeta (eng_pass_note). pass_serial is bumped when
     * that set changes; an own-target feedback copy is shared inside one. */
    u64 pass_serial;
    u32 pass_n, pass_targets[RSX_BE_MAX_COLOR_TARGETS];
    u32 pass_zloc, pass_zoff;

    /* staging: decoded texture levels, the constant blocks, the index list */
    u8* tex_staging;
    u32 tex_staging_cap;
    u8* vp_cb;
    u8* fp_cb;
    u32 fp_cb_cap;
    u32* indices;
    u32 index_cap;

    rsx_fp_constant_block fp_constants;
} g;

/* The decompilers' HLSL. The VP decompiler builds bodies up to 192 KB. */
static char s_vs_hlsl[256 * 1024];
static char s_ps_hlsl[256 * 1024];

/* The draw accumulator: one BEGIN_END group's batches, references and cuts. */
static struct {
    eng_batch arr[ENG_MAX_BATCHES];
    u32 n_arr;
    eng_batch idx[ENG_MAX_BATCHES];
    u32 n_idx;
    u32 n_packets;

    rsx_vertex_ref* refs;
    u32 n_refs, cap_refs, n_source_refs;
    int refs_remapped;
    rsx_vertex_remap ref_remap;

    u32* cuts;
    u32 n_cuts, cap_cuts;

    u8* verts;
    u64 verts_cap;
    u32 n_verts;

    /* Canonical ATTR0..15 float4 snapshots for register-based vertices.
     * Bounded separately from compact GPU staging; never fetch stale arrays. */
    float (*immediate)[RSX_DSP_NUM_VERTEX_ATTR][4];
    u32 n_immediate, cap_immediate;

    rsx_vertex_layout_plan layout;
    rsx_vertex_fetch_plan fetch_plan;
    int fetch_ok;

    /* INLINE_ARRAY stream for this group, when the vertices came down the
     * FIFO rather than from a vertex array. */
    const u8* inl;
    u32 inl_bytes;
    u32 inline_dropped_at_begin;

    int mesh;   /* mnc: a whole mesh (sink_mesh); none of the above is used */
} dc;

/* mnc: which colour and which depth target lie at an address, as indices into g.surfaces and
 * g.zdepths, ENG_INVALID for none. There is at most one of each. Every texture of every draw asks
 * this, nearly always for an address without any, and used to look through all of both lists: a
 * tenth of sink_end in a race of Midnight Club LA. The answers are kept until a target is made
 * or moved (s_targets_serial). */
typedef struct eng_targets {
    u32 serial, location, offset;
    u32 surface, zdepth;
    u32 zdepth_apart;   /* the second depth target of an address that has two (rsx_draw_engine_depth_apart) */
} eng_targets;
static u32 s_targets_serial = 1;

/* mnc: the one depth address whose passes without a colour target get an image of their own; see
 * rsx_draw_engine.h. Written by the host, read by the thread that walks the FIFO. */
static volatile u32 s_apart_location, s_apart_offset = ENG_INVALID;

void rsx_draw_engine_depth_apart(u32 location, u32 offset)
{
    s_apart_offset = ENG_INVALID;   /* never the new location with the old offset */
    s_apart_location = location;
    s_apart_offset = offset;
}

/* Whether the surface the registers describe is a pass of that kind. */
static int eng_depth_is_apart(const rsx_dsp_surface* sf)
{
    return sf->zeta_offset == s_apart_offset && sf->zeta_location == s_apart_location &&
           sf->color_target == CELL_GCM_SURFACE_TARGET_NONE;
}

static const eng_targets* eng_targets_at(u32 location, u32 offset)
{
    static eng_targets known[2048];
    eng_targets* at = &known[(offset >> 7 ^ offset >> 18 ^ location << 10) & 2047u];
    if (at->serial == s_targets_serial && at->offset == offset && at->location == location) return at;
    at->serial = s_targets_serial;
    at->location = location;
    at->offset = offset;
    at->surface = at->zdepth = at->zdepth_apart = ENG_INVALID;
    for (u32 i = 0; i < g.n_surfaces; i++)
        if (g.surfaces[i].location == location && g.surfaces[i].offset == offset) { at->surface = i; break; }
    for (u32 i = 0; i < g.n_zdepths; i++)
        if (g.zdepths[i].location == location && g.zdepths[i].offset == offset) {
            if (g.zdepths[i].apart) at->zdepth_apart = i;
            else at->zdepth = i;
        }
    return at;
}

/* mnc: the depth target a texture at this address reads: of two, the one that is kept apart, which is
 * the one a title samples (its shadow maps) */
static u32 eng_zdepth_to_read(const eng_targets* at)
{
    return at->zdepth_apart != ENG_INVALID ? at->zdepth_apart : at->zdepth;
}

/* ---- guest memory -------------------------------------------------------- */

/* rsx_dsp_* locations are RSX_LOCATION_LOCAL = 0 / _MAIN = 1;
 * cellGcmResolveLocated's argument is the opposite sense (1 = local), and
 * getting that backwards resolves every VRAM object through the IO table. */
static rsx_vertex_guest_ptr_fn s_guest_reader;
static void* s_guest_user;

void rsx_draw_engine_set_guest_memory(rsx_vertex_guest_ptr_fn reader, void* user)
{
    s_guest_reader = reader;
    s_guest_user = user;
}

static const u8* eng_guest_ptr(void* user, u32 location, u32 offset,
                               u32 min_bytes)
{
    (void)user;
    if (!min_bytes || min_bytes > (256u << 20)) return NULL;
    if (s_guest_reader) return s_guest_reader(s_guest_user, location, offset, min_bytes);
    if (!vm_base) return NULL;
    const u32 ea = cellGcmResolveLocated(location == RSX_LOCATION_LOCAL, offset);
    if (!ea) return NULL;
    if (ppu_vm_size && (u64)ea + min_bytes > ppu_vm_size) return NULL;
    return vm_base + ea;
}

/* Guest memory as the engine reaches it, for the tiled range copies (rsx_tiling.h). */
static u8* eng_tiled_ptr(void* user, u32 location, u32 offset, u32 len)
{
    return (u8*)eng_guest_ptr(user, location, offset, len);
}

static const rsx_tiled_mem s_eng_mem = { eng_tiled_ptr, NULL, NULL };

/* Whether [offset, offset + len) touches a tile bound over main memory. */
static int eng_tiled(u32 location, u32 offset, u32 len)
{
    rsx_tile t;
    return rsx_tiling_find(location, offset, len, &t);
}

static u8* s_detiled;
static u32 s_detiled_cap;

/* Guest bytes as the RSX reads them: through the tiling where a tile bound
 * over main memory covers them, as they lie elsewhere. The result lasts
 * until the next call. */
static const u8* eng_guest_linear(u32 location, u32 offset, u32 len)
{
    const u8* raw = eng_guest_ptr(NULL, location, offset, len);
    if (!raw || !eng_tiled(location, offset, len)) return raw;
    if (s_detiled_cap < len) {
        u8* n = (u8*)realloc(s_detiled, len);
        if (!n) return NULL;
        s_detiled = n;
        s_detiled_cap = len;
    }
    rsx_tiled_read(&s_eng_mem, location, offset, s_detiled, len);
    return s_detiled;
}

/* Detiled copies the vertex, index and program fetches of one draw read
 * (eng_fetch_ptr). The fetch plan keeps pointers into them for the whole
 * draw, so a chunk never moves; all are reused from the next draw on. */
#define ENG_ARENA_CHUNK (1u << 20)
typedef struct eng_arena_chunk {
    struct eng_arena_chunk* next;
    u32 cap, used;
    u8 data[];
} eng_arena_chunk;
static eng_arena_chunk* s_arena;

static u8* eng_arena_alloc(u32 bytes)
{
    bytes = (bytes + 15u) & ~15u;
    for (eng_arena_chunk* c = s_arena; c; c = c->next)
        if (c->cap - c->used >= bytes) {
            u8* p = c->data + c->used;
            c->used += bytes;
            return p;
        }
    const u32 cap = bytes > ENG_ARENA_CHUNK ? bytes : ENG_ARENA_CHUNK;
    eng_arena_chunk* c = (eng_arena_chunk*)malloc(sizeof(*c) + cap);
    if (!c) return NULL;
    c->next = s_arena;
    c->cap = cap;
    c->used = bytes;
    s_arena = c;
    return c->data;
}

static void eng_arena_reset(void)
{
    for (eng_arena_chunk* c = s_arena; c; c = c->next) c->used = 0;
}

/* [offset, offset + len) read through the tiling into the arena; what
 * guest memory does not back reads as zero. */
static const u8* eng_fetch_detiled(u32 location, u32 offset, u32 len)
{
    if ((u64)offset + len > 0x100000000ull) len = (u32)(0x100000000ull - offset);
    u8* p = len ? eng_arena_alloc(len) : NULL;
    if (p) rsx_tiled_read(&s_eng_mem, location, offset, p, len);
    return p;
}

/* eng_guest_ptr for the vertex, index and program fetches: a range that
 * touches a tiled main-memory region comes back detiled, valid until the
 * next draw. */
static const u8* eng_fetch_ptr(void* user, u32 location, u32 offset, u32 min_bytes)
{
    const u8* raw = eng_guest_ptr(user, location, offset, min_bytes);
    if (!raw || !eng_tiled(location, offset, min_bytes)) return raw;
    /* mnc: the arena belongs to the RSX thread; the other one is never given a tiled range
     * (eng_later_start) */
    if (t_rsx_queue) return NULL;
    return eng_fetch_detiled(location, offset, min_bytes);
}

/* mnc: a word at a time, was a byte at a time. These hashes only have to differ where the bytes
 * do, within one run: they are pipeline keys and are neither stored nor compared with anything
 * outside. A key covers some 250 bytes, and the byte loop's chain of multiplies, one per byte,
 * was 3% of the RSX thread in Midnight Club LA. */
static u64 eng_fnv1a(const void* data, u32 n, u64 hash)
{
    const u8* p = (const u8*)data;
    for (; n >= 8u; n -= 8u, p += 8) {
        u64 word;
        memcpy(&word, p, 8);
        hash = (hash ^ word) * 0x9E3779B97F4A7C15ull;
        hash ^= hash >> 32;
    }
    if (n >= 4u) {
        u32 word;
        memcpy(&word, p, 4);
        hash = (hash ^ word) * 0x9E3779B97F4A7C15ull;
        hash ^= hash >> 32;
        n -= 4u; p += 4;
    }
    for (; n; n--, p++) { hash ^= *p; hash *= 1099511628211ull; }
    return hash;
}

/* mnc: the seed of a pipeline key, and so of a guest vertex program's hash */
#define ENG_FNV_BASIS 1469598103934665603ull

/* mnc: nonzero = a draw looks its programs up and analyses its vertex program as often as
 * before, and 16-bit index runs are widened one index at a time (the in-run comparison
 * SPURS_AB=dmemo switches it, see libs/spurs/cellSpurs.c) */
volatile int g_rsx_draw_memo_off;

/* mnc: nonzero = a draw works its pipeline's key out in full, and looks each of its textures up
 * (the in-run comparison SPURS_AB=pmemo switches it, see libs/spurs/cellSpurs.c) */
volatile int g_rsx_unit_memo_off;

/* mnc: SPURS_AB=mrest: every mesh is compared with its guest memory every frame, see ENG_MESH_REST */
volatile int g_rsx_mesh_rest_off;

/* mnc: the place in g.vp_memo for a program, from its length and a few of its instructions. (They used to be
 * looked for one after the other in 32 places filled in turn: a frame that goes through more programs than
 * that found none of them again.) */
static u32 eng_vp_memo_place(const u8* uc, u32 bytes)
{
    u64 mixed = bytes ^ (u64)(uintptr_t)uc << 20;
    for (u32 i = 0; i < 5u; i++) {
        u64 word[2];
        memcpy(word, uc + (bytes / 16u - 1u) * i / 4u * 16u, sizeof word);
        mixed = (mixed ^ word[0]) * 0x9E3779B97F4A7C15ull;
        mixed = (mixed ^ mixed >> 32 ^ word[1]) * 0xC2B2AE3D27D4EB4Full;
    }
    return (u32)(mixed >> 40) & (ENG_VP_MEMO - 1u);
}

/* mnc: the memo entry for the vertex program bytes at `uc`, filled when they are new: the
 * identity hash, and the input analysis and branch-bit use that the layout and the
 * pipeline key need for every draw. NULL for a program too long to keep. */
static eng_vp_memo* eng_vp_memo_get(const u8* uc, u32 bytes, u64 seed)
{
    if (bytes < 16u || bytes > sizeof g.vp_memo[0].copy) return NULL;
    eng_vp_memo* m = &g.vp_memo[eng_vp_memo_place(uc, bytes)];
    if (m->uc == uc && m->bytes == bytes && m->seed == seed && !memcmp(m->copy, uc, bytes)) return m;
    m->uc = uc;
    m->bytes = bytes;
    m->seed = seed;
    memcpy(m->copy, uc, bytes);
    m->hash = eng_fnv1a(uc, bytes, seed);
    rsx_vp_input_analysis analysis = { 0xFFFFu, 0 };
    m->input_mask = (rsx_vp_analyze_inputs(uc, bytes, &analysis) == (int)(bytes / 16u) &&
                     analysis.exact) ? analysis.input_mask : 0;
    m->branch_bits_used = (u8)(rsx_vp_uses_branch_bits(uc, bytes) != 0);
    m->texture_units = (u8)rsx_vp_texture_units(uc, bytes);
    return m;
}

/* eng_fnv1a(uc, bytes, seed) for a vertex program, reused while the bytes
 * are unchanged. A byte compare is far cheaper than the byte-serial hash. */
static u64 eng_vp_hash(const u8* uc, u32 bytes, u64 seed)
{
    const eng_vp_memo* m = eng_vp_memo_get(uc, bytes, seed);
    return m ? m->hash : eng_fnv1a(uc, bytes, seed);
}

static u32 eng_pipeline_slot(u64 key)
{
    return (u32)((key ^ (key >> 29)) * 0x9E3779B97F4A7C15ull >> 40) & (ENG_PIPELINE_INDEX - 1u);
}

/* ---- render state -------------------------------------------------------- */

/* PS3RECOMP_ENG_DEPTH_CLAMP=0: always clip at the near and far planes, as
 * before SET_ZMIN_MAX_CONTROL was honoured. */
static int eng_depth_clamp_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("PS3RECOMP_ENG_DEPTH_CLAMP");
        on = !(e && *e && atoi(e) == 0);
    }
    return on;
}

void rsx_draw_engine_decode_render_state(const rsx_dispatch* rsx,
                                         rsx_be_render_state* rs)
{
    memset(rs, 0, sizeof(*rs));
    rs->alpha_test_enable = rsx_dsp_reg(rsx, M_ALPHA_TEST_ENABLE) & 1;
    rs->alpha_func   = rsx_dsp_reg(rsx, M_ALPHA_FUNC);
    rs->alpha_ref_raw = rsx_dsp_reg(rsx, M_ALPHA_REF);
    rsx_dsp_surface sf;
    rsx_dsp_get_surface(rsx, &sf);
    rs->alpha_ref_format = sf.color_format;
    rs->rt_fp16 = sf.color_format == RSX_SURFACE_FMT_F_W16Z16Y16X16;
    rs->blend_enable = rsx_dsp_reg(rsx, M_BLEND_ENABLE) & 1;
    const u32 sfac = rsx_dsp_reg(rsx, M_BLEND_SFACTOR);
    const u32 dfac = rsx_dsp_reg(rsx, M_BLEND_DFACTOR);
    const u32 eq   = rsx_dsp_reg(rsx, M_BLEND_EQUATION);
    rs->sf_rgb = sfac & 0xFFFF; rs->sf_a = sfac >> 16;
    rs->df_rgb = dfac & 0xFFFF; rs->df_a = dfac >> 16;
    rs->eq_rgb = eq & 0xFFFF;   rs->eq_a = eq >> 16;
    rs->depth_test  = rsx_dsp_reg(rsx, M_DEPTH_TEST_ENABLE) & 1;
    rs->depth_write = rsx_dsp_reg(rsx, M_DEPTH_WRITE) & 1;
    rs->depth_func  = rsx_dsp_reg(rsx, M_DEPTH_FUNC);
    rs->cull_enable = rsx_dsp_reg(rsx, 0x183C) & 1;
    rs->cull_face   = rsx_dsp_reg(rsx, 0x1830);
    rs->front_face  = rsx_dsp_reg(rsx, 0x1834);
    /* The RAW register: a game-written 0 is a real "write no colour channel"
     * (a depth-prime pass), and rsx_dispatch_init seeds the nv40 reset value
     * so never-written reads as all-on. */
    rs->color_mask  = rsx_dsp_reg(rsx, M_COLOR_MASK);
    rs->color_mask_mrt = rsx_dsp_reg(rsx, 0x0370) & 0xFFF0u;
    rs->blend_mrt      = rsx_dsp_reg(rsx, 0x036C) & 0xEu;
    rs->stencil_enable    = rsx_dsp_reg(rsx, M_STENCIL_TEST_ENABLE) & 1;
    rs->stencil_two_sided = rsx_dsp_reg(rsx, M_TWO_SIDED_STENCIL) & 1;
    rs->s_func       = rsx_dsp_reg(rsx, M_STENCIL_FUNC);
    rs->s_func_mask  = rsx_dsp_reg(rsx, M_STENCIL_FUNC_MASK) & 0xFF;
    rs->s_write_mask = rsx_dsp_reg(rsx, M_STENCIL_MASK) & 0xFF;
    rs->s_fail       = rsx_dsp_reg(rsx, M_STENCIL_OP_FAIL);
    rs->s_zfail      = rsx_dsp_reg(rsx, M_STENCIL_OP_ZFAIL);
    rs->s_zpass      = rsx_dsp_reg(rsx, M_STENCIL_OP_ZPASS);
    rs->bs_func      = rsx_dsp_reg(rsx, M_BACK_STENCIL_FUNC);
    rs->bs_fail      = rsx_dsp_reg(rsx, M_BACK_STENCIL_OP_FAIL);
    rs->bs_zfail     = rsx_dsp_reg(rsx, M_BACK_STENCIL_OP_ZFAIL);
    rs->bs_zpass     = rsx_dsp_reg(rsx, M_BACK_STENCIL_OP_ZPASS);
    rs->depth_bounds_test = rsx_dsp_reg(rsx, M_DEPTH_BOUNDS_ENABLE) & 1;
    /* SET_ZMIN_MAX_CONTROL (cellGcmSetZMinMaxControl): bits 0-3 clip at the
     * near and far planes, 4-7 clamp the depth, 8-11 clip ignoring W; reset
     * value 1 (rsx_dispatch_init). As RPCS3's Vulkan renderer: clamp when the
     * clamp is on or near/far clipping is off. Shadow-map passes draw their
     * casters this way ("pancaking"): a caster between the light and the
     * cascade's near plane lands on depth 0 instead of being cut away, so
     * clipped, the shadows of tall objects vanish from the near cascade. */
    {
        const u32 z = rsx_dsp_reg(rsx, M_ZMIN_MAX_CONTROL);
        rs->depth_clamp = eng_depth_clamp_on() && ((z & 0xF0u) != 0 || (z & 0x0Fu) == 0);
    }
}

/* ---- mnc: state decoded once for several draws -------------------------------
 *
 * Every draw decodes its surface, its viewport and its render state out of some fifty registers, the
 * surface five times over, and looks its targets up. Nearly every draw has them from the draw before
 * it. The dispatcher counts the changes of those registers (rsx_dispatch.h, state_changes), so what was
 * decoded is kept until that count moves. */
volatile int g_rsx_state_memo_off;   /* in-run comparison SPURS_AB=smemo: nonzero = decoded each time */

static struct {
    int valid;                       /* 0: decode, whatever the count says */
    u32 changes;                     /* g.rsx.state_changes when it was decoded */
    rsx_dsp_surface surface;
    rsx_dsp_viewport viewport;
    rsx_be_render_state render;
    u64 quick;                       /* eng_render_state_quick of render; 0: not asked yet */
    /* eng_current_target_set's answer, good while the targets are the same ones too */
    u32 n_targets;                   /* 0: not asked yet */
    u32 targets_serial, targets_frame;   /* s_targets_serial and g.frames then */
    u32 targets[RSX_BE_MAX_COLOR_TARGETS];
    /* and the same for the depth target, eng_current_zdepth */
    int zdepth_known;
    u32 zdepth_serial, zdepth_frame, zdepth;
} s_state;

/* Bring s_state up to date with the registers. */
static void eng_state_now(void)
{
    if (s_state.valid && s_state.changes == g.rsx.state_changes && !g_rsx_state_memo_off) return;
    rsx_dsp_get_surface(&g.rsx, &s_state.surface);
    rsx_dsp_get_viewport(&g.rsx, &s_state.viewport);
    rsx_draw_engine_decode_render_state(&g.rsx, &s_state.render);
    s_state.quick = 0;
    s_state.n_targets = 0;
    s_state.zdepth_known = 0;
    s_state.changes = g.rsx.state_changes;
    s_state.valid = 1;
}

/* The surface as the registers have it. It stays as it is until one of them is written. */
static const rsx_dsp_surface* eng_surface_now(void)
{
    eng_state_now();
    return &s_state.surface;
}

u64 rsx_draw_engine_hash_render_state(const rsx_be_render_state* rs, u64 hash)
{
    /* The alpha REFERENCE is deliberately absent: it lives in the fragment
     * constant block, so a title animating a fade must not compile a new
     * pipeline per frame. Enable and compare mode still select a variant.
     * Every field is listed by name so struct padding can never be identity
     * (rsx_live_draw.c:3151-3185). */
    /* mnc: gathered first and hashed as one run of words, not field by field */
    const u32 fields[] = {
        rs->alpha_test_enable, rs->alpha_func, rs->blend_enable, rs->sf_rgb,
        rs->df_rgb, rs->sf_a, rs->df_a, rs->eq_rgb,
        rs->eq_a, rs->depth_test, rs->depth_write, rs->depth_func,
        rs->cull_enable, rs->cull_face, rs->front_face, rs->color_mask,
        rs->color_mask_mrt, rs->blend_mrt, rs->rt_fp16, rs->stencil_enable,
        rs->stencil_two_sided, rs->s_func, rs->s_func_mask, rs->s_write_mask,
        rs->s_fail, rs->s_zfail, rs->s_zpass, rs->bs_func,
        rs->bs_fail, rs->bs_zfail, rs->bs_zpass, rs->depth_bounds_test,
        rs->depth_clamp,
    };
    return eng_fnv1a(fields, sizeof fields, hash);
}

/* ---- topology expansion -------------------------------------------------- */

/* Every expansion is bounded by the restart cuts, so a strip that the guest
 * broke with the sentinel index gets no connecting triangle across the break.
 * Missing that decode is what upstream's aa7fb63 records as "the exploded
 * spiky mesh that occluded the scene". */
u32 rsx_draw_engine_topology_index_count(u32 primitive, u32 source_refs,
                                         const u32* cuts, u32 cut_count)
{
    const u32 segments = cut_count + 1;
    switch (primitive) {
    case RSX_PRIMITIVE_TRIANGLES:
        return source_refs - source_refs % 3u;
    case RSX_PRIMITIVE_TRIANGLE_STRIP:
    case RSX_PRIMITIVE_TRIANGLE_FAN:
    case RSX_PRIMITIVE_POLYGON: {
        u32 total = 0;
        for (u32 s = 0; s < segments; s++) {
            u32 begin, count;
            rsx_restart_segment_bounds(cuts, cut_count, source_refs, s,
                                       &begin, &count);
            (void)begin;
            if (count >= 3) total += (count - 2) * 3;
        }
        return total;
    }
    case RSX_PRIMITIVE_QUAD_STRIP: {
        /* Two vertices per quad after the first pair, so a segment of n
         * carries (n - 2) / 2 quads and an odd trailing vertex is dropped. */
        u32 total = 0;
        for (u32 s = 0; s < segments; s++) {
            u32 begin, count;
            rsx_restart_segment_bounds(cuts, cut_count, source_refs, s,
                                       &begin, &count);
            (void)begin;
            if (count >= 4) total += ((count - 2u) / 2u) * 6u;
        }
        return total;
    }
    case RSX_PRIMITIVE_QUADS:
        return (source_refs / 4u) * 6u;
    default:
        return 0;
    }
}

static u32 eng_topology_vertex(const u32* occurrence_to_unique, u32 occurrence)
{
    return occurrence_to_unique ? occurrence_to_unique[occurrence] : occurrence;
}

void rsx_draw_engine_write_topology_indices(u32 primitive, u32 source_refs,
                                            const u32* cuts, u32 cut_count,
                                            const u32* occurrence_to_unique,
                                            u32* indices)
{
    u32 write = 0;
    const u32 segments = cut_count + 1;
    switch (primitive) {
    case RSX_PRIMITIVE_TRIANGLES: {
        const u32 count = source_refs - source_refs % 3u;
        for (u32 o = 0; o < count; o++)
            indices[write++] = eng_topology_vertex(occurrence_to_unique, o);
        break;
    }
    case RSX_PRIMITIVE_TRIANGLE_STRIP:
        for (u32 s = 0; s < segments; s++) {
            u32 begin, count;
            rsx_restart_segment_bounds(cuts, cut_count, source_refs, s,
                                       &begin, &count);
            if (count < 3) continue;
            /* Odd triangles swap their first two vertices, so the whole strip
             * keeps one winding. */
            for (u32 i = 0; i + 2 < count; i++) {
                indices[write++] = eng_topology_vertex(
                    occurrence_to_unique, begin + i + (i & 1u));
                indices[write++] = eng_topology_vertex(
                    occurrence_to_unique, begin + i + 1u - (i & 1u));
                indices[write++] = eng_topology_vertex(
                    occurrence_to_unique, begin + i + 2u);
            }
        }
        break;
    /* A polygon is a convex fan around its own first vertex, which is what
     * both of this tree's other renderers make of one. */
    case RSX_PRIMITIVE_TRIANGLE_FAN:
    case RSX_PRIMITIVE_POLYGON:
        for (u32 s = 0; s < segments; s++) {
            u32 begin, count;
            rsx_restart_segment_bounds(cuts, cut_count, source_refs, s,
                                       &begin, &count);
            if (count < 3) continue;
            for (u32 i = 1; i + 1 < count; i++) {
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + i);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + i + 1u);
            }
        }
        break;
    case RSX_PRIMITIVE_QUAD_STRIP:
        for (u32 s = 0; s < segments; s++) {
            u32 begin, count;
            rsx_restart_segment_bounds(cuts, cut_count, source_refs, s,
                                       &begin, &count);
            if (count < 4) continue;
            /* Every quad is split along the diagonal between the two pairs,
             * so each one keeps the strip's winding without alternating the
             * way a triangle strip has to; a cut simply starts the pairing
             * again from the segment's own first vertex. This is the
             * expansion the vtable path's emit_vertices performs. */
            for (u32 q = 0; q + 3 < count; q += 2) {
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + q);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + q + 1u);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + q + 2u);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + q + 1u);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + q + 3u);
                indices[write++] = eng_topology_vertex(occurrence_to_unique, begin + q + 2u);
            }
        }
        break;
    case RSX_PRIMITIVE_QUADS:
        for (u32 q = 0; q < source_refs / 4u; q++) {
            const u32 base = q * 4u;
            indices[write++] = eng_topology_vertex(occurrence_to_unique, base);
            indices[write++] = eng_topology_vertex(occurrence_to_unique, base + 1u);
            indices[write++] = eng_topology_vertex(occurrence_to_unique, base + 2u);
            indices[write++] = eng_topology_vertex(occurrence_to_unique, base + 2u);
            indices[write++] = eng_topology_vertex(occurrence_to_unique, base + 3u);
            indices[write++] = eng_topology_vertex(occurrence_to_unique, base);
        }
        break;
    default:
        break;
    }
}

/* Does this primitive become an indexed triangle list, and is the index buffer
 * needed at all? rsx_vertex_topology_plan answers that for the reference
 * engine, whose own expansion stops at quads. Quad strips and polygons are
 * this engine's, so their two cases are decided here rather than in the
 * shared helper, which the vendored rsx_live_draw.c also calls. */
static int eng_topology_rebuild(u32 primitive, int refs_remapped, int* indexed)
{
    if (primitive == RSX_PRIMITIVE_QUAD_STRIP ||
        primitive == RSX_PRIMITIVE_POLYGON) {
        (void)refs_remapped;
        *indexed = 1;
        return 1;
    }
    return rsx_vertex_topology_plan(primitive, refs_remapped, indexed);
}

/* ---- surfaces ------------------------------------------------------------ */

/* mnc: SURFACE_FORMAT X8B8G8R8_Z8B8G8R8 (0x0E), X8B8G8R8_O8B8G8R8 (0x0F) and
 * A8B8G8R8 (0x10) store red where A8R8G8B8 stores blue. The host target holds
 * the shader's R,G,B,A either way, so the difference only shows when the
 * target is sampled: see eng_view_remap. */
static int eng_surface_format_is_bgr(u32 color_format)
{
    const u32 f = color_format & 0x1Fu;
    return f == 0x0Eu || f == 0x0Fu || f == 0x10u;
}

/* mnc: the crossbar for a host view of colour target s sampled with texture
 * remap word remap and texture format format. On the RSX an A8B8G8R8 target
 * read back through an A8R8G8B8 texture gives the shader its blue as red and
 * its red as blue, so a title sets a crossbar that swaps them back (Midnight
 * Club LA renders its scene and every post-process target as A8B8G8R8 and
 * samples each with remap 0xAA6C). The host target is not swapped in the first
 * place, so in each 2-bit input selector of the remap's low byte (0 A, 1 R,
 * 2 G, 3 B) R and B change places: the view then gives what the hardware's
 * read plus crossbar gives. Without it every copy pass flipped the channels
 * and a depth-of-field pass mixing two generations showed blue patches. */
static u32 eng_view_remap(const eng_surface* s, u32 remap, u32 format)
{
    const u32 base = format & RSX_TEX_FMT_BASE_MASK & ~(u32)RSX_TEX_FMT_UNNORM;
    if (!s->bgr || base != RSX_TEX_FMT_A8R8G8B8) return remap;
    u32 out = remap & ~0xFFu;
    for (u32 c = 0; c < 4u; c++) {
        u32 sel = (remap >> (2u * c)) & 3u;
        if (sel == 1u) sel = 3u; else if (sel == 3u) sel = 1u;
        out |= sel << (2u * c);
    }
    return out;
}

static rsx_be_format eng_surface_format(u32 color_format)
{
    switch (color_format & 0x1Fu) {
    case RSX_SURFACE_FMT_F_W16Z16Y16X16: return RSX_BE_FMT_R16G16B16A16F;
    case 0x0C: return RSX_BE_FMT_R32G32B32A32F;
    case 0x0D: return RSX_BE_FMT_R32F;
    default:   return RSX_BE_FMT_R8G8B8A8;
    }
}

/* Decode the guest's own bytes behind a colour surface into host R,G,B,A rows
 * so a freshly created target starts with what the title CPU-initialised it
 * to. Returns the staging pointer, or NULL when the bytes are unreadable or
 * the format is not one the decoder handles. */
static const void* eng_surface_seed(u32 location, u32 offset, u32 w, u32 h,
                                    rsx_be_format fmt, u32* out_row_bytes)
{
    *out_row_bytes = 0;
    if (fmt != RSX_BE_FMT_R8G8B8A8) return NULL;
    /* Only a surface in IO-mapped MAIN memory is seeded. RSX local memory is
     * reserved and not backed by this tree's guest VM -- runtime/memory/vm.h
     * maps the whole space PROT_NONE and commits main memory and the stacks,
     * leaving a runner to commit what its own title needs -- so reading a VRAM
     * surface's backing would fault long before it could help. Both halves are
     * checked: the DMA context says which space the offset is in, and the IO
     * table says the page is really mapped. */
    if (location != RSX_LOCATION_MAIN ||
        (!s_guest_reader && !cellGcmResolveIO(offset))) return NULL;
    rsx_tex_layout tl;
    /* A8R8G8B8 with the LN bit: a surface is linear, never swizzled. */
    rsx_texture_layout(0x85u | 0x20u, w, h, &tl);
    if (!tl.face_bytes || !tl.dst_row_bytes) return NULL;
    const u8* src = eng_guest_linear(location, offset, tl.face_bytes);
    if (!src) return NULL;
    const u32 bytes = tl.dst_row_bytes * tl.rows;
    if (g.tex_staging_cap < bytes) {
        u8* n = (u8*)realloc(g.tex_staging, bytes);
        if (!n) return NULL;
        g.tex_staging = n;
        g.tex_staging_cap = bytes;
    }
    rsx_texture_decode(g.tex_staging, tl.dst_row_bytes, src, w, h, &tl,
                       rsx_texture_argb_is_rgba());
    *out_row_bytes = tl.dst_row_bytes;
    return g.tex_staging;
}

/* The surface and zeta tables keep every target a title has rendered to, and
 * nothing used to take an entry out. A title that runs through enough scenes
 * fills both 64-entry tables, and a target created after that got no slot: a
 * shadow map was rendered nowhere and read back as zeros from guest memory, so
 * every shadow it casts was lost. A full table now gives up the entry used
 * longest ago, if that was before the previous frame; anything this frame or
 * the last one used stays, and with nothing older the table is too small for
 * the frame and the caller gets no slot, as before. What an evicted target
 * held and guest memory never got is gone, as it is for any address the
 * engine never saw. Returns the slot, or ENG_INVALID. */
#define ENG_EVICT_MIN_AGE 2u
static u32 eng_oldest_slot(const char* what, const u32* last_use, size_t stride, u32 n, u32 keep)
{
    u32 best = ENG_INVALID, best_use = 0;
    for (u32 i = 0; i < n; i++) {
        const u32 use = *(const u32*)((const u8*)last_use + i * stride);
        if (i == keep || g.frames - use < ENG_EVICT_MIN_AGE) continue;
        if (best == ENG_INVALID || use < best_use) { best = i; best_use = use; }
    }
    static u32 evict_logs = 0, full_logs = 0;
    if (best != ENG_INVALID ? PS3_LOG_FIRST(evict_logs, 4) : PS3_LOG_FIRST(full_logs, 8))
        fprintf(stderr, "[rsx engine] %s table full: %s\n", what,
                best == ENG_INVALID ? "every entry was used this frame or the last, none evicted"
                                    : "evicting the least recently used");
    return best;
}

/* PS3RECOMP_RSX_TARGET_CHURN=1 (diagnostic, off by default; read at engine
 * init): count colour and depth target creations per guest address,
 * aggregated by transition (kind, location, offset, old format and size ->
 * new format and size; a first creation at an address shows "new"), and
 * print the busiest twelve with per-second rates every two seconds and once
 * more at shutdown. A title that re-creates the same target every frame
 * shows up here as a steady rate. Numbers only. */
#define ENG_CHURN_ROWS 256u
#define ENG_CHURN_NONE 0xFFFFFFFFu
typedef struct {
    u32 kind, location, offset, ofmt, ow, oh, nfmt, nw, nh;
    unsigned long long n;
} eng_churn_row;
static int s_churn_on;
static eng_churn_row s_churn[ENG_CHURN_ROWS];
static unsigned long long s_churn_creates, s_churn_releases, s_churn_flips, s_churn_t0;

static unsigned long long eng_churn_now_ns(void)
{
    struct timespec ts;
#if defined(_WIN32)
    timespec_get(&ts, TIME_UTC);
#else
    clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
    return (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec;
}

static void eng_churn_reset(unsigned long long now)
{
    memset(s_churn, 0, sizeof s_churn);
    s_churn_creates = s_churn_releases = s_churn_flips = 0;
    s_churn_t0 = now;
}

/* Prints and resets when two seconds have passed, or always when `final`. */
static void eng_churn_report(int final)
{
    if (!s_churn_on) return;
    const unsigned long long now = eng_churn_now_ns();
    if (!final && now - s_churn_t0 < 2000000000ull) return;
    if (final && !s_churn_creates && !s_churn_flips) return;
    double secs = (double)(now - s_churn_t0) / 1e9;
    if (secs < 1e-3) secs = 1e-3;
    fprintf(stderr, "[target churn] %.1f s: engine flips=%llu creates=%llu (%.1f/s) releases=%llu (%.1f/s)\n",
            secs, s_churn_flips, s_churn_creates, (double)s_churn_creates / secs,
            s_churn_releases, (double)s_churn_releases / secs);
    for (int k = 0; k < 12; k++) {
        int best = -1;
        for (u32 i = 0; i < ENG_CHURN_ROWS; i++)
            if (s_churn[i].n && (best < 0 || s_churn[i].n > s_churn[best].n)) best = (int)i;
        if (best < 0) break;
        const eng_churn_row* r = &s_churn[best];
        if (r->ofmt == ENG_CHURN_NONE)
            fprintf(stderr, "[target churn]   %s %u:0x%08X new -> fmt %u %ux%u: %llu (%.1f/s)\n",
                    r->kind ? "depth" : "color", r->location, r->offset,
                    r->nfmt, r->nw, r->nh, r->n, (double)r->n / secs);
        else
            fprintf(stderr, "[target churn]   %s %u:0x%08X fmt %u %ux%u -> fmt %u %ux%u: %llu (%.1f/s)\n",
                    r->kind ? "depth" : "color", r->location, r->offset,
                    r->ofmt, r->ow, r->oh, r->nfmt, r->nw, r->nh, r->n, (double)r->n / secs);
        s_churn[best].n = 0;
    }
    eng_churn_reset(now);
}

/* A target was created at (location, offset). `ofmt` is ENG_CHURN_NONE when
 * no target of this address was replaced; `released` when an old target
 * (of this or an evicted address) was released for it. */
static void eng_churn_note(u32 kind, u32 location, u32 offset, u32 ofmt, u32 ow, u32 oh,
                           u32 nfmt, u32 nw, u32 nh, int released)
{
    if (!s_churn_on) return;
    eng_churn_report(0);   /* on time, whether or not flips reach the engine */
    s_churn_creates++;
    if (released) s_churn_releases++;
    for (u32 i = 0; i < ENG_CHURN_ROWS; i++) {
        eng_churn_row* r = &s_churn[i];
        if (!r->n) {
            *r = (eng_churn_row){kind, location, offset, ofmt, ow, oh, nfmt, nw, nh, 1};
            return;
        }
        if (r->kind == kind && r->location == location && r->offset == offset &&
            r->ofmt == ofmt && r->ow == ow && r->oh == oh &&
            r->nfmt == nfmt && r->nw == nw && r->nh == nh) { r->n++; return; }
    }
    /* Table full: the totals above still count it. */
}

/* The colour target for this (location, offset), created or reallocated when
 * the size or format moved. Returns a slot index, or ENG_INVALID.
 * rsx_live_draw.c's surface_get (2605-2690).
 *
 * A smaller clip on the same rows is the same memory, not a new surface: with
 * the same format and pitch, RSX draws into the top-left of what is already
 * there. God of War: Ascension renders its scene into a 1280x720 target, then
 * runs a 640x360 pass at the same address and pitch and copies the full
 * 1280x720 out for its SPU anti-aliasing; recreating the target at 640x360
 * lost the scene and left that quarter of the frame black.
 *
 * Only on the same sample grid, though: an antialiased target is stored at
 * sample resolution, so the same memory declared without antialiasing is a
 * different layout, and drawing it into the larger target would squeeze the
 * frame into its left part. */
static u32 eng_surface_get(u32 location, u32 offset, u32 want_w, u32 want_h,
                          rsx_be_format want_fmt, u32 pitch, u32 aa_grid)
{
    if (!want_w) want_w = g.width;
    if (!want_h) want_h = g.height;

    u32 slot = ENG_MAX_SURFACES;
    for (u32 i = eng_targets_at(location, offset)->surface; i < g.n_surfaces; i = ENG_INVALID)   /* mnc */
        if (g.surfaces[i].location == location && g.surfaces[i].offset == offset) {
            const eng_surface* s = &g.surfaces[i];
            if (s->fmt == want_fmt && !s->outdated &&
                ((s->w == want_w && s->h == want_h) ||
                 (pitch && s->pitch == pitch && s->aa_grid == aa_grid &&
                  s->w >= want_w && s->h >= want_h))) {
                g.surfaces[i].last_use = g.frames;
                return i;
            }
            slot = i;
            break;
        }

    /* Never destroy a usable render target because one malformed command
     * decoded a guest pointer as clip dimensions. */
    if (want_w > ENG_MAX_SURFACE_DIM || want_h > ENG_MAX_SURFACE_DIM) {
        static u32 logs = 0;
        if (PS3_LOG_FIRST(logs, 8))
            fprintf(stderr, "[rsx engine] rejected implausible surface 0x%X %ux%u;"
                            " keeping the %s target\n", offset, want_w, want_h,
                    slot < ENG_MAX_SURFACES ? "existing" : "absent");
        return slot < ENG_MAX_SURFACES ? slot : ENG_INVALID;
    }
    int evicted = 0;
    if (slot == ENG_MAX_SURFACES) {
        if (g.n_surfaces < ENG_MAX_SURFACES) {
            slot = g.n_surfaces;
        } else {
            slot = eng_oldest_slot("surface", &g.surfaces[0].last_use, sizeof(eng_surface),
                                   g.n_surfaces, g.last_present_surface);
            if (slot == ENG_INVALID) return ENG_INVALID;
            evicted = 1;
        }
    }

    u32 seed_row = 0;
    const void* seed = eng_surface_seed(location, offset, want_w, want_h,
                                        want_fmt, &seed_row);
    const u32 handle = g.be->color_target_create(g.be->user, want_fmt,
                                                 want_w, want_h, seed, seed_row);
    if (!handle)
        return (!evicted && slot < g.n_surfaces && g.surfaces[slot].handle) ? slot : ENG_INVALID;

    eng_surface* s = &g.surfaces[slot];
    if (s_churn_on) {
        const int same = slot < g.n_surfaces && s->handle &&
                         s->location == location && s->offset == offset;
        eng_churn_note(0, location, offset, same ? (u32)s->fmt : ENG_CHURN_NONE,
                       same ? s->w : 0, same ? s->h : 0, (u32)want_fmt, want_w, want_h,
                       slot < g.n_surfaces && s->handle != 0);
    }
    if (s->feedback) { g.be->texture_release(g.be->user, s->feedback); s->feedback = 0; }
    s->feedback_pass = 0;
    if (s->corner) { g.be->texture_release(g.be->user, s->corner); s->corner = 0; }   /* mnc */
    s->corner_valid = 0;
    if (s->handle) g.be->color_target_release(g.be->user, s->handle);
    s_targets_serial++;   /* mnc: see eng_targets_at */
    s->location = location; s->offset = offset;
    s->w = want_w; s->h = want_h; s->fmt = want_fmt; s->aa_grid = aa_grid;
    s->handle = handle;
    float pixels[2] = { 1.0f, 1.0f };   /* mnc */
    if (g.be->target_scale) g.be->target_scale(g.be->user, handle, pixels);
    for (u32 i = 0; i < 2u; i++) s->wpos_factor[i] = pixels[i] > 0.0f ? 1.0f / pixels[i] - 1.0f : 0.0f;
    s->outdated = 0;
    s->color_serial = 0;
    s->guest_dirty = 0;
    s->last_use = g.frames;
    if (slot == g.n_surfaces) g.n_surfaces++;
    { static u32 logs = 0; if (PS3_LOG_FIRST(logs, 16))
        fprintf(stderr, "[rsx engine] surface %u:0x%08X %ux%u fmt %d%s\n",
                location, offset, want_w, want_h, (int)want_fmt,
                seed ? " (seeded from guest memory)" : ""); }
    return slot;
}

/* The colour targets SET_SURFACE_COLOR_TARGET names, as slots into
 * g.surfaces, with A first. One for an ordinary draw; an MRT set adds B, C
 * and D, each created at target A's size and format, which is the rule the
 * vtable path's target_for binds by. Resolution stops at the first member
 * that cannot be created, as that path stops at the first gap. Returns how
 * many were resolved, or 0. */
/* mnc: a pass with SET_SURFACE_COLOR_TARGET NONE writes depth only, and the
 * colour address registers keep whatever the last pass left in them. Midnight
 * Club LA's 1280x1280 shadow pass leaves colour offset 0 -- display buffer 0 --
 * so the engine resized that surface to 1280x1280 for the shadow draws, and the
 * frame drawn into buffer 0 was lost each time it came back to 1280x720:
 * every other flip showed black. The engine has no depth-only pass, so such a
 * pass draws into a scratch colour target of its own, outside both guest
 * address spaces: never seeded from guest memory, never written back. */
#define ENG_SCRATCH_LOCATION 0xFEu

/* mnc: SET_SURFACE_CLIP's origin (clip_x, clip_y) moves the whole draw inside the
 * target: the viewport and the scissor are relative to it. Midnight Club LA renders
 * its four sun-shadow cascades into the quadrants of one 1280x1280 depth target this
 * way -- the same 640x640 viewport and scissor each time, the clip origin at 0/640.
 * With the origin ignored all four landed in the top-left quadrant, the cascade the
 * ground shader looks up next to the car read another cascade's depth, and the car
 * sat in a hard-edged dark box. Returns the target extent a draw with this clip
 * needs: the origin plus the clip size. */
static void eng_clip_extent(const rsx_dsp_surface* sf, u32* w, u32* h)
{
    *w = (sf->clip_w ? sf->clip_w : g.width) + sf->clip_x;
    *h = (sf->clip_h ? sf->clip_h : g.height) + sf->clip_y;
}


/* The colour targets of the surface sf, made when they are not there yet. Returns how many. */
static u32 eng_target_set(const rsx_dsp_surface* sf, u32 slots[RSX_BE_MAX_COLOR_TARGETS])
{
    if (sf->color_target == CELL_GCM_SURFACE_TARGET_NONE) {
        u32 w, h;
        eng_clip_extent(sf, &w, &h);   /* mnc: room for the clip origin too */
        /* mnc: the cascades of one shadow atlas ask for 640x640, 1280x640, 640x1280 and
         * 1280x1280 in turn; a scratch target per size broke the atlas into four host
         * passes. Keep the largest extent seen with this zeta, so they share one. */
        /* An atlas that is kept apart has an extent of its own, which no other zeta makes it forget: when
         * only some of its tiles are drawn in a frame, no clear of the whole comes first to tell it again,
         * and a tile drawn with a smaller target got the scale of that one, half the atlas' own. */
        static struct { u32 zeta, w, h; } largest[2] = { { 0xFFFFFFFFu, 0, 0 }, { 0xFFFFFFFFu, 0, 0 } };
        const int apart = eng_depth_is_apart(sf);
        if (sf->zeta_offset != largest[apart].zeta) {
            largest[apart].zeta = sf->zeta_offset;
            largest[apart].w = largest[apart].h = 0;
        }
        if (w > largest[apart].w) largest[apart].w = w;
        if (h > largest[apart].h) largest[apart].h = h;
        if (sf->clip_x || sf->clip_y || largest[apart].w > w || largest[apart].h > h) {
            w = largest[apart].w;
            h = largest[apart].h;
        }
        const u32 scratch = eng_surface_get(ENG_SCRATCH_LOCATION, (w << 16) | (h & 0xFFFFu), w, h,
                                            RSX_BE_FMT_R8G8B8A8, 0u, sf->aa_sx | (sf->aa_sy << 8));
        if (scratch == ENG_INVALID) return 0;
        slots[0] = scratch;
        return 1;
    }
    /* SET_SURFACE_COLOR_TARGET 2 selects B alone; every other value starts at
     * A, and the MRT selectors add B, C and D on top of it. */
    const u32 sel = (sf->color_target == CELL_GCM_SURFACE_TARGET_1) ? 1u : 0u;
    const rsx_be_format fmt = eng_surface_format(sf->color_format);
    const u32 aa_grid = sf->aa_sx | (sf->aa_sy << 8);
    u32 ext_w = sf->clip_w, ext_h = sf->clip_h;
    if (sf->clip_x || sf->clip_y) eng_clip_extent(sf, &ext_w, &ext_h);   /* mnc: clip origin */
    const u32 first = eng_surface_get(sf->color_location[sel], sf->color_offset[sel],
                                      ext_w, ext_h, fmt, sf->color_pitch[sel], aa_grid);
    if (first == ENG_INVALID) return 0;
    g.surfaces[first].pitch = sf->color_pitch[sel];
    g.surfaces[first].bgr = eng_surface_format_is_bgr(sf->color_format);   /* mnc */
    slots[0] = first;
    u32 n = 1;

    static const u32 mrt_from[3] = {
        CELL_GCM_SURFACE_TARGET_MRT1, CELL_GCM_SURFACE_TARGET_MRT2,
        CELL_GCM_SURFACE_TARGET_MRT3
    };
    for (u32 i = 0; i < 3; i++) {
        if (sf->color_target < mrt_from[i]) break;
        /* At A's size, which may be larger than the clip (see above): the
         * framebuffer takes A's extent, and every attachment must cover it. */
        const u32 slot = eng_surface_get(sf->color_location[i + 1],
                                         sf->color_offset[i + 1],
                                         g.surfaces[first].w, g.surfaces[first].h, fmt,
                                         sf->color_pitch[i + 1], aa_grid);
        if (slot == ENG_INVALID) break;
        g.surfaces[slot].pitch = sf->color_pitch[i + 1];
        g.surfaces[slot].bgr = eng_surface_format_is_bgr(sf->color_format);   /* mnc */
        /* A set naming one buffer twice would attach the same target twice,
         * which no host API allows. */
        int seen = 0;
        for (u32 k = 0; k < n; k++) if (slots[k] == slot) seen = 1;
        if (seen) break;
        slots[n++] = slot;
    }
    return n;
}

/* mnc: the same for the surface the registers have now, looked up once while neither that nor any target
 * changes. Once a frame it is asked again: that marks the targets as used in it. */
static u32 eng_current_target_set(u32 slots[RSX_BE_MAX_COLOR_TARGETS])
{
    const rsx_dsp_surface* const sf = eng_surface_now();
    if (!s_state.n_targets || s_state.targets_serial != s_targets_serial || s_state.targets_frame != g.frames ||
        g_rsx_state_memo_off) {
        s_state.n_targets = eng_target_set(sf, s_state.targets);
        s_state.targets_serial = s_targets_serial;
        s_state.targets_frame = g.frames;
    }
    memcpy(slots, s_state.targets, s_state.n_targets * sizeof *slots);
    return s_state.n_targets;
}

/* ---- coherence with guest memory around 2D transfers ------------------- */

/* Bytes per pixel of a surface a 2D transfer can touch: A8R8G8B8, and the
 * FP16 RGBA target an HDR pass renders into (Twisted Metal copies its bloom
 * out of one for the SPU post-FX). 0 for any other format. */
static u32 eng_transfer_bpp(rsx_be_format fmt)
{
    switch (fmt) {
    case RSX_BE_FMT_R8G8B8A8:      return 4u;
    case RSX_BE_FMT_R16G16B16A16F: return 8u;
    default:                       return 0u;
    }
}

/* The surface holding guest bytes [offset, offset + pitch * h), with the byte
 * position of `offset` inside its row (*xb) and its row (*y). Only a surface
 * laid out with the transfer's own pitch qualifies: another pitch puts the
 * rows elsewhere. The CLOSEST base at or below the address wins: surfaces'
 * guest ranges overlap, and an FP16 target right after an RGBA8 one must not
 * resolve into the RGBA8 one's rows (rsx_live_draw.c's resolve takes the same
 * rule, and its comment records copying out of a stale surface at 0x0 before
 * it did). */
static u32 eng_surface_at(u32 location, u32 offset, u32 pitch, u32* xb, u32* y)
{
    u32 best = ENG_INVALID;
    for (u32 i = 0; i < g.n_surfaces; i++) {
        const eng_surface* s = &g.surfaces[i];
        if (!s->handle || s->location != location || offset < s->offset) continue;
        const u32 bpp = eng_transfer_bpp(s->fmt);
        if (!bpp || s->pitch != pitch) continue;
        const u32 d = offset - s->offset;
        if (d / pitch >= s->h || d % pitch >= s->w * bpp) continue;
        if (best != ENG_INVALID && g.surfaces[best].offset > s->offset) continue;
        best = i;
        *xb = d % pitch;
        *y = d / pitch;
    }
    return best;
}

static u8* s_coherence_rows;
static u32 s_coherence_cap;

/* RSX_ENGINE_COHERENCE_LOG=<n>: log the first n transfers the engine syncs,
 * with how many non-zero pixels moved -- the question when a composite comes
 * out black is whether the GPU surface had anything in it. */
static int eng_coherence_log(void)
{
    static int left = -1;
    if (left < 0) { const char* e = getenv("RSX_ENGINE_COHERENCE_LOG"); left = e ? atoi(e) : 0; }
    return left > 0 ? left-- : 0;
}

/* Pixels of `bpp` bytes whose colour (the first three quarters: R,G,B) is
 * not all zero. */
static u32 eng_nonzero_pixels(const u8* rows, u32 n, u32 bpp)
{
    u32 k = 0;
    for (u32 i = 0; i < n; i++, rows += bpp) {
        u8 any = 0;
        for (u32 b = 0; b < bpp * 3u / 4u; b++) any |= rows[b];
        k += any != 0;
    }
    return k;
}

static u8* eng_coherence_buffer(u32 bytes)
{
    if (s_coherence_cap < bytes) {
        u8* n = (u8*)realloc(s_coherence_rows, bytes);
        if (!n) return NULL;
        s_coherence_rows = n;
        s_coherence_cap = bytes;
    }
    return s_coherence_rows;
}

/* One row of 32-bit pixels between the backend's R,G,B,A and the guest's
 * A8R8G8B8 bytes (or straight through with TEX_RGBA). Copied a byte at a
 * time, with the TEX_RGBA test inside the loop, these two conversions were
 * about a quarter of the FIFO thread's time while Twisted Metal booted; at
 * the -O2 the runtime builds with, GCC vectorises neither form. Each pixel is
 * one 32-bit rotate instead: bytes s0..s3 load as s0 | s1<<8 | s2<<16 | s3<<24
 * on a little-endian host (ps3emu/endian.h), so rotating left by 8 gives
 * s3,s0,s1,s2 (to the guest) and right by 8 gives s1,s2,s3,s0 (from it). */
static void eng_row_convert(u8* dst, const u8* src, u32 w, int rgba, int bgr, int to_guest)
{
    if (rgba) { memcpy(dst, src, (size_t)w * 4u); return; }
    if (bgr) {   /* mnc: an A8B8G8R8 target has A,B,G,R in guest memory: the same swap both ways */
        for (u32 c = 0; c < w; c++) {
            u32 v;
            memcpy(&v, src + (size_t)c * 4u, 4);
            v = v << 24 | (v & 0xFF00u) << 8 | (v >> 8 & 0xFF00u) | v >> 24;
            memcpy(dst + (size_t)c * 4u, &v, 4);
        }
        return;
    }
    for (u32 c = 0; c < w; c++) {
        u32 v;
        memcpy(&v, src + (size_t)c * 4u, 4);
        v = to_guest ? (v << 8) | (v >> 24) : (v >> 8) | (v << 24);
        memcpy(dst + (size_t)c * 4u, &v, 4);
    }
}

void rsx_draw_engine_guest_read(u32 location, u32 offset, u32 pitch, u32 w, u32 h)
{
    if (!g.ready || !g.be->readback || !pitch || !w || !h) return;
    u32 xb = 0, y = 0;
    const u32 slot = eng_surface_at(location, offset, pitch, &xb, &y);
    if (slot == ENG_INVALID) {
        if (eng_coherence_log())
            fprintf(stderr, "[rsx engine] guest_read %u:0x%08X %ux%u: no surface\n",
                    location, offset, w, h);
        return;
    }
    const eng_surface* s = &g.surfaces[slot];
    const u32 bpp = eng_transfer_bpp(s->fmt);
    /* The transfer counts 32-bit pixels, so w * 4 bytes per row; an FP16
     * surface pixel is two of them. Read back every surface pixel those bytes
     * touch, then store exactly the bytes. */
    u32 bytes = w * 4u;
    if (xb + bytes > s->w * bpp) bytes = s->w * bpp - xb;
    if (y + h > s->h) h = s->h - y;
    const u32 x = xb / bpp, skip = xb % bpp;
    const u32 n = (skip + bytes + bpp - 1u) / bpp;
    u8* rows = eng_coherence_buffer(n * bpp * h);
    if (!rows) return;
    g.be->submit_and_wait(g.be->user, RSX_BE_FLUSH_GUEST_REFERENCE);
    g.be->readback(g.be->user, s->handle, x, y, n, h, rows, n * bpp);
    if (eng_coherence_log())
        fprintf(stderr, "[rsx engine] guest_read %u:0x%08X %ux%u <- surface 0x%08X (%u bpp) at %u,%u:"
                        " %u non-zero pixels\n", location, offset, w, h, s->offset, bpp, x, y,
                eng_nonzero_pixels(rows, n * h, bpp));
    const int rgba = rsx_texture_argb_is_rgba();
    for (u32 r = 0; r < h; r++) {
        u8* dst = (u8*)eng_guest_ptr(NULL, location, offset + r * pitch, bytes);
        if (!dst) return;
        u8* src = rows + (size_t)r * n * bpp;
        if (bpp == 8u) {
            /* R,G,B,A halves, each stored big-endian: the layout
             * rsx_texture_decode reads W16_Z16_Y16_X16_FLOAT from. */
            for (u32 c = 0; c < n * 4u; c++) {
                const u8 t = src[2 * c]; src[2 * c] = src[2 * c + 1]; src[2 * c + 1] = t;
            }
        } else if (!rgba) {
            eng_row_convert(src, src, n, 0, s->bgr, 1);   /* in place: one pixel per load/store */
        }
        if (rsx_tiling_active()) rsx_tiled_write(&s_eng_mem, location, offset + r * pitch, src + skip, bytes);
        else                     memcpy(dst, src + skip, bytes);
    }
}

void rsx_draw_engine_guest_wrote(u32 location, u32 offset, u32 pitch, u32 w, u32 h)
{
    if (!g.ready || !g.be->color_target_write || !pitch || !w || !h) return;
    u32 x = 0, y = 0;
    const u32 slot = eng_surface_at(location, offset, pitch, &x, &y);
    /* color_target_write takes R,G,B,A bytes: an A8R8G8B8 surface only. */
    if (slot == ENG_INVALID || g.surfaces[slot].fmt != RSX_BE_FMT_R8G8B8A8) {
        if (eng_coherence_log())
            fprintf(stderr, "[rsx engine] guest_wrote %u:0x%08X %ux%u: no A8R8G8B8 surface\n",
                    location, offset, w, h);
        return;
    }
    x /= 4u;
    const eng_surface* s = &g.surfaces[slot];
    if (x + w > s->w) w = s->w - x;
    if (y + h > s->h) h = s->h - y;
    u8* rows = eng_coherence_buffer(w * 4u * h);
    if (!rows) return;
    const int rgba = rsx_texture_argb_is_rgba();
    for (u32 r = 0; r < h; r++) {
        const u8* src = eng_guest_linear(location, offset + r * pitch, w * 4u);
        if (!src) return;
        eng_row_convert(rows + (size_t)r * w * 4u, src, w, rgba, s->bgr, 0);
    }
    if (eng_coherence_log())
        fprintf(stderr, "[rsx engine] guest_wrote %u:0x%08X %ux%u -> surface 0x%08X at %u,%u:"
                        " %u non-zero pixels\n", location, offset, w, h, s->offset, x, y,
                eng_nonzero_pixels(rows, w * h, 4u));
    g.be->color_target_write(g.be->user, s->handle, x, y, w, h, rows, w * 4u);
    g.surfaces[slot].feedback_pass = 0;   /* a shared own-target copy no longer shows the target */
    g.surfaces[slot].corner_valid = 0;    /* mnc: nor does a copy of its corner */
}

static u32 eng_current_surface(void)
{
    u32 slots[RSX_BE_MAX_COLOR_TARGETS];
    return eng_current_target_set(slots) ? slots[0] : ENG_INVALID;
}

/* ---- per-zeta depth ------------------------------------------------------ */

/* One depth target per guest zeta address. Sharing a single resource across a
 * title's shadow, scene and post passes cross-contaminates later depth tests;
 * upstream's ef3271b records that as "the black player-character mass". */
static void eng_zdepth_extend(eng_zdepth* z, u32 rt_w, u32 rt_h)
{
    if (!rt_w) rt_w = g.width;
    if (!rt_h) rt_h = g.height;
    if (rt_w > z->ext_w) z->ext_w = rt_w < z->w ? rt_w : z->w;
    if (rt_h > z->ext_h) z->ext_h = rt_h < z->h ? rt_h : z->h;
}

static u32 eng_zdepth_get(const rsx_dsp_surface* sf)
{
    const u32 location = sf->zeta_location, offset = sf->zeta_offset, rt_w = sf->clip_w, rt_h = sf->clip_h;
    const int apart = eng_depth_is_apart(sf);   /* mnc */
    const eng_targets* const there = eng_targets_at(location, offset);
    /* The attachment must cover the whole canvas: an early pass declaring a
     * smaller clip than the live viewport otherwise gets a target the host
     * API rejects when a later, larger pass binds it. */
    u32 want_w = rt_w > g.width ? rt_w : g.width;
    u32 want_h = rt_h > g.height ? rt_h : g.height;
    if (want_w > ENG_MAX_SURFACE_DIM || want_h > ENG_MAX_SURFACE_DIM)
        return ENG_INVALID;

    u32 slot = ENG_MAX_ZDEPTHS;
    for (u32 i = apart ? there->zdepth_apart : there->zdepth; i < g.n_zdepths; i = ENG_INVALID) {   /* mnc */
        eng_zdepth* z = &g.zdepths[i];
        if (z->location == location && z->offset == offset && z->apart == apart) {
            if (z->w >= want_w && z->h >= want_h && !z->outdated) {
                z->last_use = g.frames;
                eng_zdepth_extend(z, rt_w, rt_h);
                return i;
            }
            slot = i;
            if (want_w < z->w) want_w = z->w;
            if (want_h < z->h) want_h = z->h;
            break;
        }
    }
    int evicted = 0;
    if (slot == ENG_MAX_ZDEPTHS) {
        if (g.n_zdepths < ENG_MAX_ZDEPTHS) {
            slot = g.n_zdepths;
        } else {
            slot = eng_oldest_slot("zeta", &g.zdepths[0].last_use, sizeof(eng_zdepth),
                                   g.n_zdepths, ENG_INVALID);
            if (slot == ENG_INVALID) return ENG_INVALID;
            evicted = 1;
        }
    }

    const u32 handle = g.be->depth_target_create(g.be->user, want_w, want_h);
    if (!handle)
        return (!evicted && slot < g.n_zdepths && g.zdepths[slot].handle) ? slot : ENG_INVALID;

    eng_zdepth* z = &g.zdepths[slot];
    if (s_churn_on) {
        const int same = slot < g.n_zdepths && z->handle &&
                         z->location == location && z->offset == offset;
        eng_churn_note(1, location, offset, same ? 0u : ENG_CHURN_NONE,
                       same ? z->w : 0, same ? z->h : 0, 0u, want_w, want_h,
                       slot < g.n_zdepths && z->handle != 0);
    }
    /* The old size's snapshot goes with it: it can never be valid again. */
    if (z->handle) g.be->depth_target_release(g.be->user, z->handle);
    if (z->conv) g.be->texture_release(g.be->user, z->conv);
    if (z->snapshot) g.be->texture_release(g.be->user, z->snapshot);
    if (z->dbz_copy && g.be->texture_release) g.be->texture_release(g.be->user, z->dbz_copy);
    z->dbz_copy = 0; z->dbz_w = z->dbz_h = 0; z->dbz_serial = 0;
    z->conv = 0;
    s_targets_serial++;   /* mnc: see eng_targets_at */
    z->location = location; z->offset = offset;
    z->w = want_w; z->h = want_h;
    z->handle = handle;
    z->apart = apart;   /* mnc */
    z->outdated = 0;   /* mnc */
    z->snapshot = 0;
    z->cleared = 0;
    z->had_write = 0;
    z->snapshot_valid = 0;
    z->depth_serial = 0;
    z->guest_dirty = 0;
    z->last_use = g.frames;
    z->ext_w = z->ext_h = 0;
    eng_zdepth_extend(z, rt_w, rt_h);

    if (slot == g.n_zdepths) g.n_zdepths++;
    return slot;
}

/* mnc: the depth target of the surface the registers have now, looked up once like the colour targets
 * (eng_current_target_set). ENG_INVALID when it cannot be made; the next draw tries again. */
static u32 eng_current_zdepth(void)
{
    const rsx_dsp_surface* const sf = eng_surface_now();
    if (!s_state.zdepth_known || s_state.zdepth_serial != s_targets_serial || s_state.zdepth_frame != g.frames ||
        g_rsx_state_memo_off) {
        s_state.zdepth = eng_zdepth_get(sf);
        s_state.zdepth_known = s_state.zdepth != ENG_INVALID;
        s_state.zdepth_serial = s_targets_serial;
        s_state.zdepth_frame = g.frames;
    }
    return s_state.zdepth;
}

/* A depth target read back as a texture, but only once the pass has executed
 * a depth-WRITING draw: a write-enable bit alone does not prove the pass
 * produced a usable depth map, and a clear-only zeta falls through to guest
 * memory instead (rsx_live_draw.c:6016-6018, 6265-6269). */
static u32 eng_zdepth_snapshot(u32 slot, u32 tex_w, u32 tex_h)
{
    eng_zdepth* z = &g.zdepths[slot];
    if (!z->handle || !z->had_write) return 0;
    /* The texture covers the top-left tex_w x tex_h of the zeta. The host
     * depth target is at least canvas-sized (eng_zdepth_get), so a 128x160
     * shadow map lives in the corner of a 1280x720 image; resolving all of it
     * stretched the texture's normalized coordinates over the whole canvas
     * and the lookups landed outside the map. The snapshot is the region the
     * texture names, copied 1:1 from the top-left (as the Vulkan backend's
     * copy already does). */
    const u32 w = (tex_w && tex_w < z->w) ? tex_w : z->w;
    const u32 h = (tex_h && tex_h < z->h) ? tex_h : z->h;
    if (z->snapshot_valid && z->snapshot && z->snap_w == w && z->snap_h == h)
        return z->snapshot;
    u32 tex = g.be->depth_view ? g.be->depth_view(g.be->user, z->handle, w, h) : 0;   /* mnc: no copy where it can be had */
    if (!tex && g.be->depth_snapshot) tex = g.be->depth_snapshot(g.be->user, z->handle, w, h);
    if (!tex) return 0;
    /* The stale copy goes. A depth clear invalidates the snapshot and the
     * next read takes a new one, so a shadow map cleared and read every frame
     * used to leak one backend texture a frame per depth target, until the
     * backend's object table filled and new textures came back as 0. The
     * Metal backend keeps a released object until no recorded draw can still
     * name it; the Vulkan one hands back the same handle, refilled. */
    if (z->snapshot && z->snapshot != tex && g.be->texture_release)
        g.be->texture_release(g.be->user, z->snapshot);
    z->snapshot = tex;
    z->snap_w = w;
    z->snap_h = h;
    z->snapshot_valid = 1;
    return tex;
}

/* PS3RECOMP_ENG_DEPTH_VIA_GUEST=1 (read at engine init): a depth target read
 * as A8R8G8B8 or DEPTH16 goes through guest memory even when the backend can
 * convert it itself (eng_zdepth_as_color). */
static int s_depth_via_guest;

/* A Z24S8 depth target read as a linear A8R8G8B8 texture of its own pitch:
 * a deferred renderer rebuilding depth from the bytes. Storing it into guest
 * memory for that (eng_zdepth_to_guest) waits for the GPU, converts on the CPU
 * and decodes and uploads the texture again, every time the depth changed:
 * at several reads a frame that is most of the FIFO thread. The backend
 * converts it on the GPU instead, in command order, into the texels the
 * decode would give, and the unit samples a view of that with its own
 * crossbar. Guest memory is left as it was (guest_dirty stays set for any
 * other reader). That holds for the zeta still bound too: a title may read
 * its depth with depth writes off and the zeta left in place, and the
 * conversion, in command order, takes the depth as the draws so far left it,
 * which is what the store reads back.
 * A Z16 depth target read as a linear DEPTH16 texture of its own pitch, a
 * shadow map, takes the same way: without it every read of a freshly
 * rendered shadow map is a wait for the GPU plus a decode and an upload of
 * up to 2 MB. Returns the view, or 0 for the store through guest memory. */
static u32 eng_zdepth_as_color(u32 slot, const rsx_dsp_texture* t)
{
    eng_zdepth* z = &g.zdepths[slot];
    const u32 base_fmt = t->format & RSX_TEX_FMT_BASE_MASK & ~(u32)RSX_TEX_FMT_UNNORM;
    const int z16 = z->zfmt == 1u;      /* SURFACE_FORMAT Z16 */
    const int bytes = base_fmt == RSX_TEX_FMT_A8R8G8B8 && !z16 && !rsx_texture_argb_is_rgba();
    const int d16 = base_fmt == RSX_TEX_FMT_DEPTH16 && z16;
    if (s_depth_via_guest || !g.be->depth_as_color || !g.be->surface_view ||
        !z->handle || !(bytes || d16) || !(t->format & RSX_TEX_FMT_LINEAR) ||
        t->cubemap || t->dimension == 3 || t->mipmaps > 1)
        return 0;
    const u32 used_w = z->used_w < z->w ? z->used_w : z->w;
    const u32 used_h = z->used_h < z->h ? z->used_h : z->h;
    if (!t->width || !t->height || t->width > used_w || t->height > used_h ||
        t->pitch != z->pitch)
        return 0;
    if (!z->conv || z->conv_serial != z->depth_serial || z->conv_fmt != base_fmt ||
        z->conv_w != t->width || z->conv_h != t->height) {
        const u32 tex = g.be->depth_as_color(g.be->user, z->handle, t->width, t->height,
                                             base_fmt);
        if (!tex) return 0;
        /* mnc: a backend may hand back the texture it gave last time, refilled
         * in command order (Vulkan does); that one is kept, not released. */
        if (z->conv && z->conv != tex) g.be->texture_release(g.be->user, z->conv);
        z->conv = tex;
        z->conv_w = t->width; z->conv_h = t->height; z->conv_fmt = base_fmt;
        z->conv_serial = z->depth_serial;
    }
    return g.be->surface_view(g.be->user, z->conv, t->remap & 0xFFFFu, t->format);
}

/* ---- textures ------------------------------------------------------------ */

static rsx_be_format eng_texfmt(rsx_texfmt f)
{
    switch (f) {
    case RSX_TEXFMT_R8:              return RSX_BE_FMT_R8;
    case RSX_TEXFMT_R8G8:            return RSX_BE_FMT_R8G8;
    case RSX_TEXFMT_R8G8B8A8:        return RSX_BE_FMT_R8G8B8A8;
    case RSX_TEXFMT_BC1:             return RSX_BE_FMT_BC1;
    case RSX_TEXFMT_BC2:             return RSX_BE_FMT_BC2;
    case RSX_TEXFMT_BC3:             return RSX_BE_FMT_BC3;
    case RSX_TEXFMT_R16:             return RSX_BE_FMT_R16;
    case RSX_TEXFMT_R16G16:          return RSX_BE_FMT_R16G16;
    case RSX_TEXFMT_R16G16F:         return RSX_BE_FMT_R16G16F;
    case RSX_TEXFMT_R16G16B16A16F:   return RSX_BE_FMT_R16G16B16A16F;
    case RSX_TEXFMT_R32F:            return RSX_BE_FMT_R32F;
    case RSX_TEXFMT_R32G32B32A32F:   return RSX_BE_FMT_R32G32B32A32F;
    default:                         return RSX_BE_FMT_R8;
    }
}

/* How many guest bytes a texture occupies: the whole mip chain, times six for
 * a cube map. That is what the content hash has to cover, or a title
 * animating one face or one lower level keeps its stale upload. */
static u32 eng_texture_span(u32 fmt, u32 w, u32 h, u32 levels, u32 pitch, int cube)
{
    if (cube) return rsx_texture_cube_face_stride(fmt, w, h, levels, pitch) * 6u;
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    const u32 n = rsx_texture_mip_chain(fmt, w, h, levels, pitch, lv);
    if (!n) return 0;
    return lv[n - 1].offset + lv[n - 1].tl.face_bytes;
}

/* A 3D texture: each level is `depth` slices (halving with the level), one
 * face_bytes each -- consecutive for a linear image, one Morton block for a
 * swizzled one. */
static u32 eng_texture_span_3d(u32 fmt, u32 w, u32 h, u32 depth, u32 levels, u32 pitch)
{
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    const u32 n = rsx_texture_mip_chain(fmt, w, h, levels, pitch, lv);
    if (!n) return 0;
    u32 total = 0, d = depth ? depth : 1u;
    for (u32 m = 0; m < n; m++) { total += lv[m].tl.face_bytes * d; if (d > 1) d >>= 1; }
    return total;
}

/* Slice z of a swizzled 3D level, de-interleaved into row-major rows of
 * w * bpp bytes, so the 2D decode can convert it as a linear image. */
static void eng_deswizzle_3d_slice(u8* dst, const u8* src, u32 w, u32 h, u32 d, u32 z, u32 bpp)
{
    u32 lw = 0, lh = 0, ld = 0;
    while ((1u << lw) < w) lw++;
    while ((1u << lh) < h) lh++;
    while ((1u << ld) < d) ld++;
    for (u32 y = 0; y < h; y++)
        for (u32 x = 0; x < w; x++)
            memcpy(dst + ((size_t)y * w + x) * bpp,
                   src + (size_t)rsx_swizzle_offset_3d(x, y, z, lw, lh, ld) * bpp, bpp);
}

/* Slice z of a block-compressed 3D level in NVIDIA's VTC layout
 * (https://registry.khronos.org/OpenGL/extensions/NV/NV_texture_compression_vtc.txt),
 * into dst in plain S3TC order. Slices go in groups of four, and each 4x4x4
 * block is four consecutive 4x4 blocks, one per layer; the d % 4 slices left
 * over form a last group of 4x4x1, 4x4x2 or 4x4x3 blocks. So block i of slice
 * z is at (4 * floor(z / 4) * blocks + i * n + z % 4) * block_bytes, n the
 * layer count of z's group. For full groups that is the spec's blockIndex; for
 * the last group the spec's formula stores the slices one after another, which
 * contradicts its prose for d % 4 >= 2, and the prose is followed. `blocks` is
 * the blocks in one slice. Only a volume whose width and height are powers of
 * two is stored this way; any other is slice after slice. */
static void eng_unvtc_3d_slice(u8* dst, const u8* src, u32 blocks, u32 d, u32 z, u32 block_bytes)
{
    const u32 group = z & ~3u;
    const u32 n = group + 4 <= d ? 4 : d - group;
    const u8* base = src + (size_t)group * blocks * block_bytes;
    for (u32 i = 0; i < blocks; i++)
        memcpy(dst + (size_t)i * block_bytes,
               base + ((size_t)i * n + (z & 3)) * block_bytes, block_bytes);
}

/* One hash per cached texture per presented frame. Word-at-a-time FNV over
 * the whole span is deliberately cheap: this is a mutation detector, not a
 * content id (rsx_live_draw.c:2002-2026). */
static u64 eng_texture_content_hash(u32 location, u32 offset, u32 span,
                                    int* readable)
{
    /* in tiled main memory, every byte the texture's texels are stored in */
    if (rsx_tiling_active()) rsx_tiling_footprint(location, offset, span, &offset, &span);
    const u8* src = span ? eng_guest_ptr(NULL, location, offset, span) : NULL;
    if (!src) { *readable = 0; return 0; }
    *readable = 1;
    return rsx_texcheck_hash_all(src, span);   /* mnc: moved there, two threads use it */
}

/* The cheap per-frame change check: 64 bytes out of every 2 KB, plus the
 * last 64. A rewrite of the whole texture (a video frame, a UI redraw, a
 * streamed replacement) changes it at once; a small write between the
 * sampled blocks is left to the full hash, which every texture still gets
 * every ENG_TEXHASH_FULL_EVERY frames. */
#define ENG_TEXHASH_FULL_EVERY  8u          /* a power of two */
#define ENG_TEXHASH_SMALL       16384u      /* at or below: full every frame */
static u64 eng_texture_sparse_hash(u32 location, u32 offset, u32 span,
                                   int* readable)
{
    if (rsx_tiling_active()) rsx_tiling_footprint(location, offset, span, &offset, &span);
    const u8* src = span ? eng_guest_ptr(NULL, location, offset, span) : NULL;
    if (!src) { *readable = 0; return 0; }
    *readable = 1;
    return rsx_texcheck_hash_samples(src, span);   /* mnc: moved there, two threads use it */
}

/* Whether a cached texture gets the full hash at this use: always when it
 * is small or under PS3RECOMP_ENG_TEXHASH_FULL=1 (the old behaviour, read
 * at engine init), otherwise once ENG_TEXHASH_FULL_EVERY frames have passed
 * since its last one. New entries start staggered by slot, so the full
 * hashes of a scene's textures spread over the frames instead of landing on
 * the same one. */
static int s_texhash_full_always;

/* mnc: most textures of a scene are read from the disc once and never written again, and hashing all of them every
 * eighth frame was 10 to 20 MB of memory traffic a frame. One that has been the same for this many full looks, and has
 * never changed without the samples showing it, gets the full look less often: a large one every 25 to 40 frames
 * (by its place, so they spread out), a small one every ENG_TEXHASH_FULL_EVERY. The samples are still
 * compared every frame. One that does change on the sly goes back to the usual turns for good. */
#define ENG_TEXHASH_SETTLED_LOOKS 16u
volatile int g_rsx_texture_settle_off;   /* SPURS_AB=tsettle, see libs/spurs/cellSpurs.c */

static int eng_texture_full_rehash(const eng_texture* e, u32 span)
{
    const u32 since = g.frames - e->last_full_frame;
    if (s_texhash_full_always) return 1;
    if (e->same_looks >= ENG_TEXHASH_SETTLED_LOOKS && !e->sly && !g_rsx_texture_settle_off)
        return since >= (span <= ENG_TEXHASH_SMALL ? ENG_TEXHASH_FULL_EVERY : 25u + ((u32)(e - g.textures) & 15u));
    return span <= ENG_TEXHASH_SMALL || since >= ENG_TEXHASH_FULL_EVERY;
}

/* mnc: a full look at e is over: it found the bytes the same, or not. */
static void eng_texture_looked(eng_texture* e, int same)
{
    e->last_full_frame = g.frames;
    if (!same) e->same_looks = 0;
    else if (e->same_looks < ENG_TEXHASH_SETTLED_LOOKS) e->same_looks++;
}

static int eng_staging_reserve(u32 bytes)
{
    if (g.tex_staging_cap >= bytes) return 1;
    u8* n = (u8*)realloc(g.tex_staging, bytes);
    if (!n) return 0;
    g.tex_staging = n;
    g.tex_staging_cap = bytes;
    return 1;
}

/* Decode a guest texture out of guest memory and hand every face and level to
 * the backend. Returns the backend handle, or 0. `into`, when nonzero, is an
 * existing 2D texture of exactly this key to rewrite instead of creating one
 * (rsx_draw_backend.texture_upload_ordered). */
/* mnc: RSX_ENGINE_TEX_DUMP=<dir>:<hex offset>: each upload of the texture at that
 * offset (either location) writes its first level to <dir>/tex_<offset>_<n>.dds
 * (DXT1/3/5) or .bin (anything else), the bytes as the guest holds them, at most
 * 16 times. A debugging aid for textures the game builds at run time. */
static void eng_texture_debug_dump(u32 location, u32 offset, u32 fmt, u32 w, u32 h, u32 bytes)
{
    static int armed = -1;
    static char dir[512];
    static u32 want = 0, count = 0;
    if (armed < 0) {
        const char* e = getenv("RSX_ENGINE_TEX_DUMP");
        const char* colon = e ? strrchr(e, ':') : NULL;
        armed = colon != NULL;
        if (armed) {
            snprintf(dir, sizeof dir, "%.*s", (int)(colon - e), e);
            want = (u32)strtoul(colon + 1, NULL, 16);
        }
    }
    if (!armed || offset != want || count >= 16) return;
    const u8* src = eng_guest_linear(location, offset, bytes);
    if (!src) return;
    const u32 base = fmt & 0x9Fu;
    const char* fourcc = base == 0x86u ? "DXT1" : base == 0x87u ? "DXT3" : base == 0x88u ? "DXT5" : NULL;
    char path[600];
    snprintf(path, sizeof path, "%s/tex_%08X_%02u.%s", dir, offset, count++, fourcc ? "dds" : "bin");
    FILE* f = fopen(path, "wb");
    if (!f) return;
    if (fourcc) {
        u32 hd[31] = {0};
        hd[0] = 124; hd[1] = 0x1007u | 0x80000u; hd[2] = h; hd[3] = w; hd[4] = bytes;
        hd[18] = 32; hd[19] = 4u;                      /* pixel format: FOURCC */
        memcpy(&hd[20], fourcc, 4);
        hd[26] = 0x1000u;                              /* caps: texture */
        fwrite("DDS ", 1, 4, f);
        fwrite(hd, 4, 31, f);                          /* host little endian, as DDS wants */
    }
    fwrite(src, 1, bytes, f);
    fclose(f);
    fprintf(stderr, "[rsx engine] texture dump %s (loc %u fmt %02X %ux%u, frame %u)\n",
            path, location, fmt & 0xFFu, w, h, g.frames);
}

static const rsx_draw_backend* eng_backend(void);

/* mnc: PS3RECOMP_TEXLOAD_LOG_MS=<ms>: a frame that spends longer than this on what a new scene needs
 * (textures brought over, pipelines made) says what the time went into. */
static struct {
    unsigned long long limit_ns;   /* 0 = off */
    unsigned long long hash_ns, create_ns, decode_ns, upload_ns;
    unsigned long long bytes;
    u32 made, renewed, evicted, levels;
    unsigned long long text_ns, pipeline_ns, wait_ns;   /* new pipelines: their shaders' text, the backend's part; and
                                                         * waiting for the thread that records the draws */
    u32 pipelines, waits;
} s_texload;

static unsigned long long eng_texload_now(void)
{
    return s_texload.limit_ns ? eng_churn_now_ns() : 0;
}

/* At each flip: print the frame's sums when they are over the limit, and start over. */
static void eng_texload_report(void)
{
    if (!s_texload.limit_ns) return;
    const unsigned long long limit = s_texload.limit_ns;
    if (s_texload.hash_ns + s_texload.create_ns + s_texload.decode_ns + s_texload.upload_ns + s_texload.text_ns +
        s_texload.pipeline_ns + s_texload.wait_ns > limit)
        fprintf(stderr, "[texload] frame %u: %u pipelines: text %.1f make %.1f ms, %u waits %.1f ms, textures %u new, %u renewed, "
                "%u thrown out, %u levels, %.1f MB: hash %.1f create %.1f decode %.1f upload %.1f ms\n", g.frames,
                s_texload.pipelines, (double)s_texload.text_ns / 1e6, (double)s_texload.pipeline_ns / 1e6,
                s_texload.waits, (double)s_texload.wait_ns / 1e6, s_texload.made, s_texload.renewed, s_texload.evicted, s_texload.levels,
                (double)s_texload.bytes / 1e6, (double)s_texload.hash_ns / 1e6, (double)s_texload.create_ns / 1e6,
                (double)s_texload.decode_ns / 1e6, (double)s_texload.upload_ns / 1e6);
    memset(&s_texload, 0, sizeof s_texload);
    s_texload.limit_ns = limit;
}

static u32 eng_texture_upload(u32 location, u32 offset, u32 fmt, u32 w, u32 h,
                              u32 levels, u32 pitch, int cube, u32 remap, u32 depth,
                              u32 into)
{
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    const u32 nlv = rsx_texture_mip_chain(fmt, w, h, levels, pitch, lv);
    if (!nlv || !lv[0].tl.face_bytes) return 0;
    eng_texture_debug_dump(location, offset, fmt, w, h, lv[0].tl.face_bytes);   /* mnc */
    /* A volume: every slice of every level decoded and uploaded on its own.
     * inFAMOUS 2's occlusion volumes read an 8x8x8 cone LUT; uploaded as its
     * first slice and sampled in 2D it darkened whole boxes round every prop.
     * A DXT volume too: a retail title's explosion smoke is a 256x256x16 DXT5
     * animation, and its first 64 KB read as one 2D image (four slices'
     * blocks interleaved) drew dark squares where the smoke was. */
    if (!into && depth > 1 && !cube && g.be->texture_create_3d && g.be->texture_upload_3d &&
        (lv[0].tl.compressed || lv[0].tl.bytes_per_texel)) {
        const u32 span = eng_texture_span_3d(fmt, w, h, depth, levels, pitch);
        const u8* src = eng_guest_linear(location, offset, span);
        if (!src) return 0;
        const u32 handle = g.be->texture_create_3d(g.be->user, eng_texfmt(lv[0].tl.fmt),
                                                   w, h, depth, nlv, remap, fmt);
        if (!handle) return 0;
        const u8* level_src = src;
        u32 d = depth;
        for (u32 m = 0; m < nlv; m++) {
            const rsx_tex_layout* tl = &lv[m].tl;
            const int vtc = tl->compressed && !(lv[m].w & (lv[m].w - 1u)) &&
                            !(lv[m].h & (lv[m].h - 1u));
            const u32 lin_bytes = tl->swizzled ? tl->row_bytes * tl->rows : 0u;
            if (!eng_staging_reserve(tl->dst_row_bytes * tl->rows + lin_bytes)) {
                g.be->texture_release(g.be->user, handle);
                return 0;
            }
            for (u32 z = 0; z < d; z++) {
                if (vtc) {
                    /* Block rows go up as they are (rsx_texture_decode only copies them). */
                    eng_unvtc_3d_slice(g.tex_staging, level_src, tl->face_bytes / tl->block_bytes, d, z,
                                       tl->block_bytes);
                } else if (tl->swizzled) {
                    u8* lin = g.tex_staging + tl->dst_row_bytes * tl->rows;
                    eng_deswizzle_3d_slice(lin, level_src, lv[m].w, lv[m].h, d, z, tl->bytes_per_texel);
                    rsx_tex_layout ltl = *tl; ltl.swizzled = 0;
                    rsx_texture_decode(g.tex_staging, tl->dst_row_bytes, lin, lv[m].w, lv[m].h,
                                       &ltl, rsx_texture_argb_is_rgba());
                } else {
                    rsx_texture_decode(g.tex_staging, tl->dst_row_bytes,
                                       level_src + (size_t)z * tl->face_bytes, lv[m].w, lv[m].h,
                                       tl, rsx_texture_argb_is_rgba());
                }
                g.be->texture_upload_3d(g.be->user, handle, z, m, lv[m].w, lv[m].h,
                                        g.tex_staging, tl->dst_row_bytes);
            }
            level_src += (size_t)tl->face_bytes * d;
            if (d > 1) d >>= 1;
        }
        return handle;
    }
    const u32 faces = cube ? 6u : 1u;
    const u32 face_stride = cube
        ? rsx_texture_cube_face_stride(fmt, w, h, levels, pitch) : 0u;
    const u32 span = eng_texture_span(fmt, w, h, levels, pitch, cube);
    const u8* src = eng_guest_linear(location, offset, span);
    if (!src) return 0;

    unsigned long long from = eng_texload_now();   /* mnc: s_texload, here and below */
    const u32 handle = into ? into
        : g.be->texture_create(g.be->user, eng_texfmt(lv[0].tl.fmt), w, h, nlv, faces, remap, fmt);
    if (!handle) return 0;
    unsigned long long to = eng_texload_now();
    s_texload.create_ns += to - from;
    s_texload.made += !into;
    s_texload.renewed += into != 0;

    for (u32 f = 0; f < faces; f++) {
        const u8* face = src + (size_t)f * face_stride;
        for (u32 m = 0; m < nlv; m++) {
            const rsx_tex_layout* tl = &lv[m].tl;
            if (!eng_staging_reserve(tl->dst_row_bytes * tl->rows)) {
                if (!into) g.be->texture_release(g.be->user, handle);
                return 0;
            }
            from = eng_texload_now();
            rsx_texture_decode(g.tex_staging, tl->dst_row_bytes,
                               face + lv[m].offset, lv[m].w, lv[m].h, tl,
                               rsx_texture_argb_is_rgba());
            to = eng_texload_now();
            s_texload.decode_ns += to - from;
            g.be->texture_upload(g.be->user, handle, f, m, lv[m].w, lv[m].h,
                                 g.tex_staging, tl->dst_row_bytes, tl->rows);
            s_texload.upload_ns += eng_texload_now() - to;
            s_texload.bytes += (unsigned long long)tl->dst_row_bytes * tl->rows;
            s_texload.levels++;
        }
    }
    return handle;
}

/* mnc: nonzero = every texture is hashed on the RSX thread, as before (the in-run comparison
 * SPURS_AB=tcheck switches it, see libs/spurs/cellSpurs.c) */
volatile int g_rsx_texture_check_off;

/* mnc: a texture whose bytes changed goes back to the helper thread after this many frames
 * without another change */
#define ENG_TEXCHECK_SETTLED 120u

/* mnc: the textures this frame has used, as places in g.textures, in the order of their first
 * use. One the engine wrote to in between can be in it twice. */
static u16 s_textures_used[ENG_MAX_TEXTURES];
static u32 s_textures_used_count;
static void eng_texture_used(const eng_texture* e)
{
    if (s_textures_used_count < ENG_MAX_TEXTURES) s_textures_used[s_textures_used_count++] = (u16)(e - g.textures);
}

/* mnc: the chain of g.texture_chains for a key. */
static u32 eng_texture_chain(u32 location, u32 offset, u32 fmt, u32 w, u32 h, u32 pitch, u32 remap, u32 cube, u32 depth)
{
    const u64 mixed = (((u64)offset << 32 | w << 16 | h) * 0x9E3779B97F4A7C15ull) ^
                      (((u64)remap << 32 | pitch) * 0xC2B2AE3D27D4EB4Full) ^
                      ((u64)(fmt << 8 ^ depth << 3 ^ location << 1 ^ cube) * 0x165667B19E3779F9ull);
    return (u32)(mixed >> 40) & (ENG_TEXTURE_CHAINS - 1u);
}

/* mnc: take the texture at this place of the cache out of its chain. */
static void eng_texture_unlink(u32 index)
{
    const eng_texture* e = &g.textures[index];
    u16* link = &g.texture_chains[eng_texture_chain(e->location, e->offset, e->format, e->width, e->height, e->pitch,
                                                    e->remap, e->cubemap, e->depth)];
    while (*link && *link != index + 1u) link = &g.texture_next[*link - 1u];
    if (*link) *link = g.texture_next[index];
}

typedef struct { u64 serial; u32 index; } eng_texture_age;

static int eng_texture_age_order(const void* a, const void* b)
{
    const u64 first = ((const eng_texture_age*)a)->serial, second = ((const eng_texture_age*)b)->serial;
    return (first > second) - (first < second);
}

/* mnc: the place in a full cache for a new texture: that of the one unused for longest. After some
 * minutes of driving the cache is always full, and looking at all of it for each new texture took
 * several microseconds. The oldest few hundred are looked up at once and used up in turn; one that
 * was used in the meantime is passed over. */
static u32 eng_texture_oldest(void)
{
    enum { KEPT = 512 };
    static eng_texture_age s_ages[ENG_MAX_TEXTURES];
    static u32 s_next = KEPT;
    for (;;) {
        for (; s_next < KEPT && s_next < g.n_textures; s_next++)
            if (g.textures[s_ages[s_next].index].last_use_serial == s_ages[s_next].serial) return s_ages[s_next++].index;
        for (u32 i = 0; i < g.n_textures; i++)
            s_ages[i] = (eng_texture_age){ g.textures[i].last_use_serial, i };
        qsort(s_ages, g.n_textures, sizeof s_ages[0], eng_texture_age_order);
        s_next = 0;
    }
}

/* The cache slot for a texture unit's bytes, keyed on where they are and what
 * the registers say they are. An already-cached entry is re-hashed at most
 * once per presented frame and re-decoded when the guest changed it, which is
 * what makes an animated UI or a video texture update at all. A miss with the
 * cache full evicts the least recently used entry rather than returning
 * nothing: returning white "made the recovered orphanage render as flat
 * green/black geometry" (rsx_live_draw.c:2326-2334). */
static u32 s_texture_place;   /* mnc: where the last call found its texture in g.textures, + 1; 0: it was not there */
static u32 s_texture_evictions = 1;   /* mnc: goes up when a place in g.textures gets another texture */
static u32 eng_texture_slot(u32 location, u32 offset, u32 fmt, u32 w, u32 h,
                            u32 levels, u32 pitch, int cube, u32 remap, u32 depth)
{
    s_texture_place = 0;
    if (!w || !h || w > ENG_MAX_TEX_DIM || h > ENG_MAX_TEX_DIM) return 0;
    if (!depth) depth = 1;

    /* mnc: keys are unique in the cache. Found by a hash of the whole key: a scan of the cache for
     * every texture that is not in it was 7 ms of a new scene's first frame. */
    const u32 chain = eng_texture_chain(location, offset, fmt, w, h, pitch, remap, cube != 0, depth);
    eng_texture* hit = NULL;
    for (u32 at = g.texture_chains[chain]; at && !hit; at = g.texture_next[at - 1u]) {
        eng_texture* e = &g.textures[at - 1u];
        if (e->offset == offset && e->location == location && e->format == fmt && e->width == w && e->height == h &&
            e->pitch == pitch && e->remap == remap && e->cubemap == (u32)(cube != 0) && e->depth == depth) hit = e;
    }
    /* mnc: a texture this frame has looked at already is settled without its size */
    s_texture_place = hit ? (u32)(hit - g.textures) + 1u : 0u;
    if (hit && hit->handle && hit->last_hash_frame == g.frames) {
        hit->last_use_serial = ++g.texture_use_serial;
        return hit->handle;
    }
    const u32 span = depth > 1 ? eng_texture_span_3d(fmt, w, h, depth, levels, pitch)
                               : eng_texture_span(fmt, w, h, levels, pitch, cube);
    if (!span) return 0;
    if (hit) {
        eng_texture* e = hit;
        int all = 0;
        if (e->handle && e->last_hash_frame != g.frames && span == e->span && !e->rewritten &&
            rsx_texcheck_unchanged((u32)(e - g.textures), g.frames, &all)) {
            /* mnc: the helper thread has compared it with the same hashes already */
            if (all) eng_texture_looked(e, 1);
            e->last_hash_frame = g.frames;
            eng_texture_used(e);
        } else if (e->handle && e->last_hash_frame != g.frames) {
            /* Every cached texture used to be hashed in full every frame;
             * in a big scene that is hundreds of MB a second for the few
             * that change. Now the sparse check every frame, and the full
             * hash when it differs, when this entry's turn has come, for a
             * small texture, or after a write the engine saw. */
            int readable = 0;
            u64 hash = e->content_hash;
            const u64 sparse = eng_texture_sparse_hash(location, offset, span,
                                                       &readable);
            /* The engine just stored a surface or depth target over these
             * bytes: they are new, so upload without hashing them all. The
             * stored hash becomes unknown and the next ordinary check
             * re-uploads once rather than miss a change. */
            if (e->rewritten && readable) {
                hash = ~e->content_hash;
                e->rewritten = 0;
            } else if (readable && (sparse != e->sparse_hash ||
                             eng_texture_full_rehash(e, span))) {
                hash = eng_texture_content_hash(location, offset, span, &readable);
                eng_texture_looked(e, readable && hash == e->content_hash);   /* mnc */
                if (readable && hash != e->content_hash && sparse == e->sparse_hash) e->sly = 1;   /* mnc */
            }
            if (readable) e->sparse_hash = sparse;
            e->last_hash_frame = g.frames;
            e->span = span;   /* mnc */
            eng_texture_used(e);
            if (readable && hash != e->content_hash) {
                e->changed_frame = g.frames;   /* mnc */
                /* In place when the backend orders the upload after the draws
                 * that sampled the old bytes; a volume keeps create-and-swap,
                 * and so does a different mip count (the key does not hold it,
                 * and the levels to upload would not all exist). */
                const u32 into = (g.be->texture_upload_ordered && depth <= 1 &&
                                  e->levels == levels) ? e->handle : 0u;
                const u32 fresh = eng_texture_upload(location, offset, fmt, w, h,
                                                     levels, pitch, cube, remap, depth, into);
                if (fresh && !into) {
                    g.be->texture_release(g.be->user, e->handle);
                    e->handle = fresh;
                    e->levels = levels;
                }
                if (fresh) e->content_hash = hash;
            }
        }
        e->last_use_serial = ++g.texture_use_serial;
        return e->handle;
    }

    u32 index;
    u32 evicted = 0;
    if (g.n_textures < ENG_MAX_TEXTURES) {
        index = g.n_textures++;
    } else {
        index = eng_texture_oldest();
        evicted = g.textures[index].handle;
    }

    eng_texture e;
    memset(&e, 0, sizeof(e));
    e.location = location; e.offset = offset; e.format = fmt;
    e.width = w; e.height = h; e.pitch = pitch;
    e.remap = remap; e.cubemap = (u32)(cube != 0); e.depth = depth; e.levels = levels;
    e.last_hash_frame = g.frames;
    e.last_full_frame = g.frames - (index & (ENG_TEXHASH_FULL_EVERY - 1u));
    e.last_use_serial = ++g.texture_use_serial;
    e.span = span;   /* mnc */
    rsx_texcheck_forget(index, g.frames);
    { int readable = 0;
      const unsigned long long from = eng_texload_now();   /* mnc */
      e.content_hash = eng_texture_content_hash(location, offset, span, &readable);
      e.sparse_hash = eng_texture_sparse_hash(location, offset, span, &readable);
      s_texload.hash_ns += eng_texload_now() - from; }
    e.handle = eng_texture_upload(location, offset, fmt, w, h, levels, pitch,
                                  cube, remap, depth, 0u);
    if (e.handle && evicted) {
        /* mnc: draws that are still to be recorded are this frame's */
        const int recent = g.frames - g.textures[index].last_hash_frame < 2u;
        s_texload.evicted++;
        if (recent || !eng_backend()->texture_release_beside ||
            !eng_backend()->texture_release_beside(g.be->user, evicted)) g.be->texture_release(g.be->user, evicted);
    }
    if (e.handle || !evicted) {
        if (evicted) eng_texture_unlink(index);
        if (evicted) s_texture_evictions++;   /* mnc: see eng_unit_facts */
        g.textures[index] = e;
        g.texture_next[index] = g.texture_chains[chain];
        g.texture_chains[chain] = (u16)(index + 1u);
        eng_texture_used(&g.textures[index]);
    }
    return e.handle;
}

/* mnc: the end of a frame: the textures it used go to the helper thread, which finds out whether
 * they have changed before the next frame gets to them (rsx_texture_check.h). */
static void eng_texture_checks_post(void)
{
    const u32 used = s_textures_used_count;
    s_textures_used_count = 0;
    if (s_guest_reader || g_rsx_texture_check_off || !used || !rsx_texcheck_start()) return;
    u32 count = 0;
    for (u32 i = 0; i < used; i++) {
        const u32 index = s_textures_used[i];
        const eng_texture* e = &g.textures[index];
        if (!e->handle || e->rewritten || !e->span) continue;
        if (e->changed_frame && g.frames - e->changed_frame < ENG_TEXCHECK_SETTLED) continue;
        u32 offset = e->offset, bytes = e->span;
        if (rsx_tiling_active()) rsx_tiling_footprint(e->location, offset, bytes, &offset, &bytes);
        const u8* src = eng_guest_ptr(NULL, e->location, offset, bytes);
        if (src) count += (u32)rsx_texcheck_post(count, index, g.frames, src, bytes, e->sparse_hash, e->content_hash,
                                                 eng_texture_full_rehash(e, e->span));
    }
    if (count) rsx_texcheck_go(count);
}

/* ---- surfaces read through guest memory --------------------------------- */

/* A texture may name a surface's bytes in a format the surface was not
 * rendered in: a deferred renderer reads its D24S8 depth buffer as A8R8G8B8
 * to rebuild positions, samples its Z16 shadow map as DEPTH16, and reads back
 * as X32_FLOAT a float it packed into an RGBA8 target. On RSX that is only
 * memory. Here the surface is stored into guest memory in its own layout --
 * the bytes RSX would have left there -- and the texture is then decoded from
 * guest memory like any other, so every format the decoder knows reads them
 * the way RSX would. A surface is stored at most once per write to it. */

/* Re-hash, on their next use rather than next frame, the cached textures that
 * start inside [offset, offset + bytes): their bytes changed within this one. */
static void eng_textures_touch(u32 location, u32 offset, u32 bytes)
{
    for (u32 i = 0; i < g.n_textures; i++) {
        eng_texture* e = &g.textures[i];
        if (e->location == location && e->offset >= offset && e->offset - offset < bytes) {
            e->last_hash_frame = g.frames - 1u;
            e->last_full_frame = g.frames - ENG_TEXHASH_FULL_EVERY;   /* hash it all */
            e->same_looks = 0;   /* mnc: and soon */
            e->rewritten = 1;
        }
    }
}

/* Formats that read an RGBA8 surface's 32-bit pixels as something else: the
 * host image cannot be sampled as them, the guest bytes can. */
static int eng_format_reinterprets_rgba8(u32 base_fmt)
{
    switch (base_fmt) {
    case RSX_TEX_FMT_DEPTH24_D8:
    case 0x91u:     /* DEPTH24_D8_FLOAT */
    case 0x92u:     /* DEPTH16          */
    case 0x93u:     /* DEPTH16_FLOAT    */
    case 0x95u:     /* Y16_X16          */
    case 0x9Cu:     /* X32_FLOAT        */
    case 0x9Fu:     /* Y16_X16_FLOAT    */
        return 1;
    default:
        return 0;
    }
}

/* mnc: a float target's bytes per pixel, and per component. 0: another format. */
static u32 eng_float_pixel(rsx_be_format fmt, u32* component)
{
    *component = fmt == RSX_BE_FMT_R16G16B16A16F ? 2u : 4u;
    return fmt == RSX_BE_FMT_R16G16B16A16F ? 8u : fmt == RSX_BE_FMT_R32G32B32A32F ? 16u : fmt == RSX_BE_FMT_R32F ? 4u : 0u;
}

/* mnc: one row of a float target, each component stored big-endian. */
static void eng_float_row_to_guest(u8* dst, const u8* src, u32 row_bytes, u32 component)
{
    for (u32 c = 0; c + component <= row_bytes; c += component)
        for (u32 a = 0; a < component; a++) dst[c + a] = src[c + component - 1u - a];
}

/* mnc: where the pixels of eng_surface_to_guest_later go. component 0: 8-bit colour, bgr as in eng_surface */
typedef struct { u32 location, offset, pitch, row_bytes, rows, component, bgr; } eng_store;

/* Runs on whichever thread is in the backend, so it touches guest memory and nothing of the engine's. */
static void eng_store_done(const void* context, const void* pixels)
{
    eng_store t;
    memcpy(&t, context, sizeof t);
    for (u32 r = 0; r < t.rows; r++) {
        u8* dst = (u8*)eng_guest_ptr(NULL, t.location, t.offset + r * t.pitch, t.row_bytes);
        const u8* const src = (const u8*)pixels + (size_t)r * t.row_bytes;
        if (dst && t.component) eng_float_row_to_guest(dst, src, t.row_bytes, t.component);
        else if (dst) eng_row_convert(dst, src, t.row_bytes / 4u, 0, (int)t.bgr, 1);
    }
}

/* mnc: the same store without a wait: the pixels reach guest memory when the GPU has drawn them, a part of
 * a frame later. For small targets drawn every frame, whose reader cannot tell. Returns 0 when it
 * cannot. */
static int eng_surface_to_guest_later(u32 slot)
{
    eng_surface* s = &g.surfaces[slot];
    u32 component;
    u32 bpp = eng_float_pixel(s->fmt, &component);
    if (s->fmt == RSX_BE_FMT_R8G8B8A8 && !rsx_texture_argb_is_rgba()) { bpp = 4u; component = 0; }
    if (!g.be->readback_later || !s->handle || !bpp || s->pitch < s->w * bpp || rsx_tiling_active()) return 0;
    const eng_store t = { s->location, s->offset, s->pitch, s->w * bpp, s->h, component, (u32)s->bgr };
    if (!g.be->readback_later(g.be->user, s->handle, s->w, s->h, eng_store_done, &t, sizeof t)) return 0;
    s->guest_dirty = 0;
    eng_textures_touch(s->location, s->offset, s->pitch * s->h);
    return 1;
}

/* Store a colour surface into guest memory, A,R,G,B per pixel (mnc: or A,B,G,R, as the
 * target was bound) at its own pitch. Returns 0 when it cannot, and the caller samples as before. */
static int eng_surface_to_guest(u32 slot)
{
    eng_surface* s = &g.surfaces[slot];
    if (!s->guest_dirty) return 1;
    /* mnc: float targets too -- FP16 RGBA, FP32 RGBA and FP32 R -- each component
     * stored big-endian as the PPU reads it. Midnight Club LA's 1x1 main-memory
     * target is one of these, read back by the PPU. */
    if (s->fmt != RSX_BE_FMT_R8G8B8A8 && g.be->readback && s->handle) {
        u32 bpp = 0, comp = 0;
        if (s->fmt == RSX_BE_FMT_R16G16B16A16F)      { bpp = 8;  comp = 2; }
        else if (s->fmt == RSX_BE_FMT_R32G32B32A32F) { bpp = 16; comp = 4; }
        else if (s->fmt == RSX_BE_FMT_R32F)          { bpp = 4;  comp = 4; }
        if (!bpp || s->pitch < s->w * bpp) return 0;
        u8* rows = eng_coherence_buffer(s->w * bpp * s->h);
        if (!rows) return 0;
        g.be->submit_and_wait(g.be->user, RSX_BE_FLUSH_GUEST_REFERENCE);
        g.be->readback(g.be->user, s->handle, 0, 0, s->w, s->h, rows, s->w * bpp);
        const u32 row_bytes = s->w * bpp;
        for (u32 r = 0; r < s->h; r++) {
            u8* src = rows + (size_t)r * row_bytes;
            for (u32 c = 0; c + comp <= row_bytes; c += comp)
                for (u32 a = 0, b = comp - 1u; a < b; a++, b--) {
                    const u8 t = src[c + a]; src[c + a] = src[c + b]; src[c + b] = t;
                }
            if (rsx_tiling_active()) {
                rsx_tiled_write(&s_eng_mem, s->location, s->offset + r * s->pitch, src, row_bytes);
            } else {
                u8* dst = (u8*)eng_guest_ptr(NULL, s->location, s->offset + r * s->pitch, row_bytes);
                if (!dst) return 0;
                memcpy(dst, src, row_bytes);
            }
        }
        s->guest_dirty = 0;
        eng_textures_touch(s->location, s->offset, s->pitch * s->h);
        return 1;
    }
    if (s->fmt != RSX_BE_FMT_R8G8B8A8 || s->pitch < s->w * 4u || !g.be->readback)
        return 0;
    rsx_draw_engine_guest_read(s->location, s->offset, s->pitch, s->w, s->h);
    s->guest_dirty = 0;
    eng_textures_touch(s->location, s->offset, s->pitch * s->h);
    return 1;
}

static float* s_depth_rows;
static u32 s_depth_cap;

/* One row of depth values, clamped to [0, 1] (NaN to 0), quantized and stored
 * big-endian: Z16 as 16 bits, Z24S8 as 24 bits of depth and a zero stencil
 * byte. The format test is hoisted out of the pixel loops and the clamps are
 * selects, so both loops vectorize; a large depth target can be read back
 * several times a frame. */
static void eng_depth_row_to_guest(u8* dst, const float* src, u32 w, u32 bpp)
{
    if (bpp == 2u) {
        for (u32 c = 0; c < w; c++) {
            float d = src[c];
            d = d > 0.0f ? d : 0.0f;
            d = d < 1.0f ? d : 1.0f;
            /* Exactly round(d * 0xFFFF), as depth_as_color takes it: in
             * float the product rounds first and a value within 0.002 of a
             * half could go the other way. */
            const u32 v = (u32)((double)d * 65535.0 + 0.5);
            dst[2u * c] = (u8)(v >> 8); dst[2u * c + 1u] = (u8)v;
        }
        return;
    }
    for (u32 c = 0; c < w; c++) {
        float d = src[c];
        d = d > 0.0f ? d : 0.0f;
        d = d < 1.0f ? d : 1.0f;
        /* Float32 rounding at this magnitude can turn depth 1 into
         * 0x1000000. Quantize in double before storing the 24-bit value. */
        const u32 v = (u32)((double)d * 16777215.0 + 0.5);
        dst[4u * c] = (u8)(v >> 16); dst[4u * c + 1u] = (u8)(v >> 8);
        dst[4u * c + 2u] = (u8)v; dst[4u * c + 3u] = 0;
    }
}

/* Store a depth target into guest memory as its zeta format lays it out:
 * Z16 as one big-endian 16-bit value, Z24S8 as a big-endian word with the
 * depth in the top 24 bits. The stencil byte is written as 0: the host depth
 * target keeps no stencil to copy. Returns 0 when it cannot. */
static int eng_zdepth_to_guest(u32 slot)
{
    eng_zdepth* z = &g.zdepths[slot];
    if (!z->guest_dirty) return 1;
    if (!g.be->depth_readback || !z->handle) return 0;
    const u32 bpp = (z->zfmt == 1u) ? 2u : 4u;      /* SURFACE_FORMAT Z16 = 1 */
    const u32 w = z->used_w < z->w ? z->used_w : z->w;
    const u32 h = z->used_h < z->h ? z->used_h : z->h;
    if (!w || !h || z->pitch < w * bpp) return 0;
    if (s_depth_cap < w * h) {
        float* n = (float*)realloc(s_depth_rows, (size_t)w * h * sizeof(float));
        if (!n) return 0;
        s_depth_rows = n;
        s_depth_cap = w * h;
    }
    g.be->submit_and_wait(g.be->user, RSX_BE_FLUSH_GUEST_REFERENCE);
    if (g.be->depth_readback(g.be->user, z->handle, 0, 0, w, h, s_depth_rows,
                             w * (u32)sizeof(float)) != 0)
        return 0;
    /* Rows of a zeta in tiled main memory are built here and stored through the tiling. */
    const int tiled = eng_tiled(z->location, z->offset, z->pitch * h);
    static u8* tile_row;
    static u32 tile_row_cap;
    if (tiled && tile_row_cap < w * bpp) {
        u8* n = (u8*)realloc(tile_row, w * bpp);
        if (!n) return 0;
        tile_row = n;
        tile_row_cap = w * bpp;
    }
    for (u32 r = 0; r < h; r++) {
        u8* const row = tiled ? tile_row
                              : (u8*)eng_guest_ptr(NULL, z->location, z->offset + r * z->pitch, w * bpp);
        if (!row) return 0;
        eng_depth_row_to_guest(row, s_depth_rows + (size_t)r * w, w, bpp);
        if (tiled) rsx_tiled_write(&s_eng_mem, z->location, z->offset + r * z->pitch, row, w * bpp);
    }
    z->guest_dirty = 0;
    eng_textures_touch(z->location, z->offset, z->pitch * h);
    if (eng_coherence_log())
        fprintf(stderr, "[rsx engine] depth 0x%08X (%s, pitch %u) %ux%u stored to guest memory\n",
                z->offset, bpp == 2u ? "Z16" : "Z24S8", z->pitch, w, h);
    return 1;
}

/* A depth write or clear through the current zeta, recorded with what the
 * guest-memory copy needs to lay it out. */
static void eng_zdepth_wrote(u32 slot, const rsx_dsp_surface* sf)
{
    eng_zdepth* z = &g.zdepths[slot];
    z->depth_serial = ++g.write_serial;
    z->guest_dirty = 1;
    z->zfmt = sf->depth_format;
    z->pitch = sf->zeta_pitch;
    /* mnc: under a clip origin the write reaches origin + clip, and the quadrants of
     * a cascaded shadow map are written one after another: from the first such write
     * on, keep the union of what was written */
    if (sf->clip_x || sf->clip_y || z->used_origin) {
        u32 ew, eh;
        eng_clip_extent(sf, &ew, &eh);
        if (z->used_origin) {
            if (ew < z->used_w) ew = z->used_w;
            if (eh < z->used_h) eh = z->used_h;
        }
        z->used_w = ew;
        z->used_h = eh;
        z->used_origin = 1;
    } else {
        z->used_w = sf->clip_w ? sf->clip_w : g.width;
        z->used_h = sf->clip_h ? sf->clip_h : g.height;
    }
}

static void eng_surfaces_wrote(const u32* targets, u32 n_targets)
{
    const u64 serial = ++g.write_serial;
    for (u32 i = 0; i < n_targets; i++) {
        g.surfaces[targets[i]].color_serial = serial;
        /* mnc: a scratch target has no guest bytes to keep in step */
        g.surfaces[targets[i]].guest_dirty = g.surfaces[targets[i]].location != ENG_SCRATCH_LOCATION;
    }
}

/* SET_TEXTURE_FILTER's min field is [18:16] (1 NEAREST, 2 LINEAR, then 3..6,
 * the four combinations of a nearest/linear minification with a
 * nearest/linear mip filter) and mag [26:24]; SET_TEXTURE_CONTROL0 carries
 * max LOD at [18:7] and min LOD at [30:19], both 4.8 fixed point. RSX's LOD
 * bias, SET_TEXTURE_FILTER [12:0], is not applied: the reference engine
 * leaves it at zero too. */
/* SET_TEXTURE_BORDER_COLOR as rsx_be_sampler_desc.border. The colour is
 * ARGB; a depth texture compares against its low 24 bits as depth. inFAMOUS
 * 2's sun shadow maps (DEPTH24_D8, wrap BORDER, a depth compare) set
 * 0x00FFFFFF, depth 1.0, so a lookup outside the map compares against the far
 * plane; read as transparent black it compared against 0 instead and flipped
 * the shadow term for everything the map does not cover.
 * PS3RECOMP_ENG_BORDER=0: always transparent black, the old behaviour. */
static u8 eng_border_class(u32 format, u32 border)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_BORDER"); on = e ? atoi(e) : 1; }
    if (!on) return 0u;
    const u32 base = format & 0x9Fu;               /* without the LN/UN bits */
    if (base >= 0x90u && base <= 0x93u)            /* DEPTH24_D8(_FLOAT), DEPTH16(_FLOAT) */
        return (border & 0x00FFFFFFu) == 0x00FFFFFFu ? 2u : 0u;   /* 1.0 -> white, 0 -> black */
    if (border == 0x00000000u) return 0u;
    if (border == 0xFF000000u) return 1u;
    if (border == 0xFFFFFFFFu) return 2u;
    return 3u;                                     /* not expressible: edge clamp */
}

static void eng_decode_sampler(u32 filter, u32 wrap, u32 control0,
                               rsx_be_sampler_desc* out)
{
    const u32 minf = (filter >> 16) & 7u;
    const u32 magf = (filter >> 24) & 7u;
    out->min_linear  = (u8)(minf == 2 || minf == 4 || minf == 6);
    out->mag_linear  = (u8)(magf == 2);
    out->mip_present = (u8)(minf >= 3);
    out->mip_linear  = (u8)(minf == 5 || minf == 6);
    out->wrap_s = (u8)(wrap & 0xFu);
    out->wrap_t = (u8)((wrap >> 8) & 0xFu);
    out->wrap_r = (u8)((wrap >> 16) & 0xFu);
    out->min_lod = (float)((control0 >> 19) & 0xFFFu) / 256.0f;
    out->max_lod = out->mip_present ? (float)((control0 >> 7) & 0xFFFu) / 256.0f
                                    : 0.0f;
    if (out->max_lod < out->min_lod) out->max_lod = out->min_lod;
}

/* Test-only accounting for the pure register decode, with an uncached oracle.
 * This seam is absent from normal builds. */
#ifdef RSX_DRAW_ENGINE_TEXTURE_DECODE_TEST
static int s_texture_decode_bypass;
static u64 s_texture_decodes;
void rsx_draw_engine_test_texture_decode_bypass(int bypass)
{ s_texture_decode_bypass = bypass; s_texture_decodes = 0; }
u64 rsx_draw_engine_test_texture_decodes(void) { return s_texture_decodes; }
#endif

/* A texture descriptor depends only on its eight-word register block and
 * SIZE1 word. Keep this pure decode across draws; guest content, aliases,
 * uploads and bindings are still checked at every normal consumption point.
 * All writes to these registers enter through rsx_draw_engine_method. */
static void eng_texture_decode_invalidate(u32 method, u32 arg)
{
    u32 unit;
    if (method >= 0x1A00u && method < 0x1C00u)
        unit = (method - 0x1A00u) >> 5;
    else if (method >= 0x1840u && method < 0x1880u)
        unit = (method - 0x1840u) >> 2;
    else
        return;
    if (rsx_dsp_reg(&g.rsx, method) != arg)
        g.decoded_textures_valid &= ~(1u << unit);
}

/* mnc: what a unit's registers mean for the pipeline and for binding its texture. Worked out when they
 * are decoded: most draws find most of their units as the draw before left them. */
typedef struct {
    rsx_fp_shadow_desc shadow;
    u8 gamma, expand;               /* 0 for a unit that is off */
    u64 key;                        /* all of the above and the texture's size, mixed */
    rsx_be_sampler_desc sampler;
    /* The place in g.textures, + 1, of the texture this unit last bound, when it came from guest
     * memory and no target lies at its address. Good while both serials are the current ones. */
    u32 bound, targets_serial, evictions;
} eng_unit_facts;
static eng_unit_facts s_unit_facts[RSX_DSP_NUM_TEXTURES];

/* mnc: units decoded before, found by their registers. A scene has a few hundred different settings and
 * goes from one to the other thousands of times a frame, a unit at a time. An entry also keeps what the
 * texture was bound to, which saves looking for that. */
#define ENG_KNOWN_UNITS 2048u           /* a power of two */
#define ENG_UNIT_WORDS  9u              /* eight registers in a row and SIZE1 */
typedef struct {
    u32 regs[ENG_UNIT_WORDS];
    u32 used;                           /* 0: free */
    u8 cube, volume, unnorm;            /* 0 or 1: the unit's bit in g.cube_units and so on */
    rsx_dsp_texture texture;
    eng_unit_facts facts;
} eng_known_unit;
static eng_known_unit s_known_units[ENG_KNOWN_UNITS];
static u16 s_unit_known[RSX_DSP_NUM_TEXTURES];   /* where each unit was found */
volatile int g_rsx_known_units_off;     /* SPURS_AB=kunit: decode every time */
static u32 s_shadow_units, s_gamma_units, s_expand_units;   /* the units with one of those set */

/* mnc: one more value into a hash that only has to last for this run. Not for keys on disk. */
static inline u64 eng_mix(u64 hash, u64 value)
{
    hash = (hash ^ value) * 0x9E3779B97F4A7C15ull;
    return hash ^ hash >> 29;
}

static u8 eng_border_class(u32 format, u32 border);
static void eng_decode_sampler(u32 filter, u32 wrap, u32 control0, rsx_be_sampler_desc* out);

static void eng_unit_facts_get(u32 unit, const rsx_dsp_texture* t)
{
    const u32 bit = 1u << unit;
    eng_unit_facts* const f = &s_unit_facts[unit];
    memset(f, 0, sizeof *f);
    rsx_fp_shadow_desc_from_texture(&f->shadow, t->format, t->dimension, t->cubemap, t->mipmaps,
                                    t->filter, t->wrap, t->control0);
    if (t->enabled) {
        f->gamma = rsx_texture_gamma_mask(t->format, t->remap, t->filter, t->wrap);
        f->expand = rsx_texture_expand_mask(t->format, t->remap, t->filter, t->wrap);
    }
    u32 shadow;
    _Static_assert(sizeof shadow == sizeof f->shadow, "four bytes");
    memcpy(&shadow, &f->shadow, sizeof shadow);
    f->key = eng_mix(eng_mix(shadow, (u64)f->gamma << 8 | f->expand), (u64)t->width << 40 | (u64)t->height << 20 | t->depth);
    eng_decode_sampler(t->filter, t->wrap, t->control0, &f->sampler);
    f->sampler.border = eng_border_class(t->format, t->border_color);
    s_shadow_units = (s_shadow_units & ~bit) | (f->shadow.enabled ? bit : 0u);
    s_gamma_units  = (s_gamma_units & ~bit)  | (f->gamma ? bit : 0u);
    s_expand_units = (s_expand_units & ~bit) | (f->expand ? bit : 0u);
}

/* mnc: decodes a unit's registers into g.decoded_textures and notes what kind of texture it is */
static void eng_texture_decode(u32 unit)
{
    const u32 bit = 1u << unit;
    rsx_dsp_texture* const t = &g.decoded_textures[unit];
#ifdef RSX_DRAW_ENGINE_TEXTURE_DECODE_TEST
    s_texture_decodes++;
#endif
    /* mnc: the same registers as some unit had before? */
    u32 regs[ENG_UNIT_WORDS];
    memcpy(regs, &g.rsx.regs[(0x1A00u + unit * 0x20u) >> 2], 32u);
    regs[8] = rsx_dsp_reg(&g.rsx, 0x1840u + unit * 4u);
    u64 hash = regs[8];
    for (u32 i = 0; i < 8u; i += 2u) hash = eng_mix(hash, (u64)regs[i] << 32 | regs[i + 1u]);
    const u32 place = (u32)hash & (ENG_KNOWN_UNITS - 1u);
    eng_known_unit* const known = &s_known_units[place];
    s_unit_known[unit] = (u16)place;
    g.decoded_textures_valid |= bit;
    if (known->used && !memcmp(known->regs, regs, sizeof regs) && !g_rsx_known_units_off) {
        *t = known->texture;
        s_unit_facts[unit] = known->facts;
        g.cube_units   = (g.cube_units & ~bit)   | (u32)known->cube << unit;
        g.volume_units = (g.volume_units & ~bit) | (u32)known->volume << unit;
        g.unnorm_units = (g.unnorm_units & ~bit) | (u32)known->unnorm << unit;
        s_shadow_units = (s_shadow_units & ~bit) | (known->facts.shadow.enabled ? bit : 0u);
        s_gamma_units  = (s_gamma_units & ~bit)  | (known->facts.gamma ? bit : 0u);
        s_expand_units = (s_expand_units & ~bit) | (known->facts.expand ? bit : 0u);
        return;
    }
    rsx_dsp_get_texture(&g.rsx, unit, t);
    const int sized = t->enabled && t->width && t->height;
    /* A cube face is square by construction, so a non-square image
     * cannot be one; the fragment program is compiled against this mask
     * and a texturecube slot filled with a 2D texture is a validation
     * failure, not a wrong pixel. */
    g.cube_units = (g.cube_units & ~bit) | (sized && t->cubemap && t->width == t->height ? bit : 0u);
    g.volume_units = (g.volume_units & ~bit) |
        (sized && !t->cubemap && t->dimension == 3 && t->depth > 1 ? bit : 0u);
    g.unnorm_units = (g.unnorm_units & ~bit) | (sized && (t->format & RSX_TEX_FMT_UNNORM) ? bit : 0u);
    eng_unit_facts_get(unit, t);
    memcpy(known->regs, regs, sizeof regs);
    known->used = 1;
    known->cube   = (g.cube_units & bit) != 0;
    known->volume = (g.volume_units & bit) != 0;
    known->unnorm = (g.unnorm_units & bit) != 0;
    known->texture = *t;
    known->facts = s_unit_facts[unit];
}

/* mnc: a unit's texture has just been bound (s_unit_facts[unit].bound): also for the next unit with
 * these registers, if they are still the ones in the table */
static void eng_unit_bound(u32 unit)
{
    eng_known_unit* const known = &s_known_units[s_unit_known[unit]];
    if (memcmp(known->regs, &g.rsx.regs[(0x1A00u + unit * 0x20u) >> 2], 32u) != 0 ||
        known->regs[8] != rsx_dsp_reg(&g.rsx, 0x1840u + unit * 4u)) return;
    known->facts = s_unit_facts[unit];
}

static void eng_get_texture(u32 unit, rsx_dsp_texture* out)
{
#ifdef RSX_DRAW_ENGINE_TEXTURE_DECODE_TEST
    if (s_texture_decode_bypass == 1) {
        s_texture_decodes++;
        rsx_dsp_get_texture(&g.rsx, unit, out);
        return;
    }
#endif
    if (!(g.decoded_textures_valid & (1u << unit))) eng_texture_decode(unit);
    *out = g.decoded_textures[unit];
}

/* mnc: what the decoded state of a unit says about the pipeline, for all units: a draw asks for
 * these masks every time and most units are as they were. */
static void eng_texture_decode_all(void)
{
    for (u32 left = ~g.decoded_textures_valid & 0xFFFFu; left; left &= left - 1u)
        eng_texture_decode((u32)__builtin_ctz(left));
}

#ifdef RSX_DRAW_ENGINE_TEXTURE_DECODE_TEST
void rsx_draw_engine_test_get_texture(u32 unit, rsx_dsp_texture* out)
{ eng_get_texture(unit, out); }
#endif

/* ---- pipelines ----------------------------------------------------------- */

static u32 eng_vtex_mask(void)
{
    u32 mask = 0;
    for (u32 u = 0; u < RSX_DSP_NUM_VERTEX_TEXTURES; u++) {
        /* mnc: every draw asks, and nearly all have none: look at the unit's enable bit
         * (control 0) before the rest */
        if (!(rsx_dsp_reg(&g.rsx, 0x090Cu + u * 0x20u) >> 31)) continue;
        rsx_dsp_vertex_texture vt;
        rsx_dsp_get_vertex_texture(&g.rsx, u, &vt);
        if (vt.enabled && vt.width && vt.height) mask |= 1u << u;
    }
    return mask;
}

/* Units addressed in texels (RSX_TEX_FMT_UNNORM), with each one's size in
 * dim. No host sampling mode is unnormalised for these, so the fragment
 * program divides the coordinates instead, and the divisor makes the sizes
 * pipeline identity (rsx_live_draw.c keys them the same way). */
static u32 eng_unnorm_units(u32 dim[RSX_DSP_NUM_TEXTURES][3])
{
    eng_texture_decode_all();
    memset(dim, 0, RSX_DSP_NUM_TEXTURES * sizeof *dim);
    for (u32 left = g.unnorm_units; left; left &= left - 1u) {
        const u32 u = (u32)__builtin_ctz(left);
        dim[u][0] = g.decoded_textures[u].width;
        dim[u][1] = g.decoded_textures[u].height;
        dim[u][2] = g.decoded_textures[u].depth;
    }
    return g.unnorm_units;
}

/* Units bound to a 3D texture (SET_TEXTURE_FORMAT dimension 3 with a
 * depth), declared Texture3D and sampled with three coordinates. Only when
 * the backend can create one: otherwise the first slice stays a 2D texture
 * and the program samples it in 2D, as before. */
static u32 eng_volume_mask(void)
{
    if (!g.be->texture_create_3d || !g.be->texture_upload_3d) return 0;
    eng_texture_decode_all();
    return g.volume_units;
}

static u32 eng_cube_mask(void)
{
    eng_texture_decode_all();
    return g.cube_units;
}

/* mnc: the scan of the fragment program eng_guest_programs last returned (rsx_fp_scan_cached),
 * valid while s_fp_scan_uc is that program's address; NULL when it was not cached. */
static rsx_fp_scan s_fp_scan;
static const u8* s_fp_scan_uc;

/* mnc: when a block of values stands in for that program (rsx_pixel_values.h): the block, and what
 * is known about the program it names; else NULL. */
static const rsx_pixel_program* s_pixel_program;
static const u8* s_pixel_values;

/* mnc: eng_guest_programs' answer for the draw sink_end is working on. The vertex layout,
 * the depth-bounds unit and the pipeline each ask, and nothing a program is found by
 * changes between them: sink_end clears this when it starts and the first call fills it.
 * vp_facts is the vertex program's memo entry (eng_draw_vp_facts). */
static struct {
    int valid;
    const u8* vp_uc;
    u32 vp_instrs;
    const u8* fp_uc;
    u32 fp_size;
    const eng_vp_memo* vp_facts;
} s_draw_programs;

/* Are both of the guest's own programs resident? One answer, used by the
 * layout and by the pipeline, because they must not disagree: the built-in
 * program declares all sixteen inputs, so narrowing the layout for it would
 * leave the pipeline's vertex descriptor short of what the shader reads. */
static int eng_guest_programs(const u8** out_vp, u32* out_vp_instrs,
                              const u8** out_fp, u32* out_fp_size)
{
    if (s_draw_programs.valid) {   /* mnc: asked before for this draw */
        if (out_vp) *out_vp = s_draw_programs.vp_uc;
        if (out_vp_instrs) *out_vp_instrs = s_draw_programs.vp_instrs;
        if (out_fp) *out_fp = s_draw_programs.fp_uc;
        if (out_fp_size) *out_fp_size = s_draw_programs.fp_size;
        return s_draw_programs.vp_instrs && s_draw_programs.fp_size;
    }
    const u8* vp_uc = NULL;
    u32 vp_instrs = 0;
    int fp_detiled = 0;   /* mnc: fp_uc points into the detiling buffer */
    const u32 start = rsx_dsp_vp_start(&g.rsx);
    /* mnc: most draws use the program of the draw before */
    const int same_vp = g.vp_last.instrs && g.vp_last.start == start && g.vp_last.changes == g.rsx.vp_changes &&
        !g_rsx_draw_memo_off && g.vp_last.facts && g.vp_last.facts->uc == (const u8*)(g.rsx.vp + start * 4) &&
        g.vp_last.facts->bytes == g.vp_last.instrs * 16u && g.vp_last.facts->seed == ENG_FNV_BASIS;
    if (same_vp) {
        vp_uc = g.vp_last.facts->uc;
        vp_instrs = g.vp_last.instrs;
    } else if (start < RSX_DSP_VP_INSTR) {
        vp_uc = (const u8*)(g.rsx.vp + start * 4);
        vp_instrs = rsx_vp_program_size_instrs(
            vp_uc, (RSX_DSP_VP_INSTR - start) * 16u);
    }

    /* A zero SET_SHADER_PROGRAM is "none", not "the program at offset 0": the
     * register carries the location in its low two bits, so a real program can
     * never read back as zero. */
    const u8* fp_uc = NULL;
    u32 fp_size = 0;
    u32 fp_loc = 0, fp_off = 0;
    s_pixel_program = NULL;
    if (rsx_dsp_reg(&g.rsx, 0x08E4)) {
        fp_off = rsx_dsp_fragment_program(&g.rsx, &fp_loc);
        fp_uc = eng_guest_ptr(NULL, fp_loc, fp_off, 16);
    }
    if (fp_uc && rsx_pixel_values_at(fp_uc)) {
        /* mnc: no program but the values for one; it is named by its guest address, which a reader
         * of captured memory does not know */
        s_pixel_values = eng_guest_ptr(NULL, fp_loc, fp_off, RSX_PIXEL_VALUES_SIZE(RSX_PIXEL_VALUES_MOST));
        fp_uc = s_guest_reader || !s_pixel_values ? NULL
            : rsx_pixel_program_of(s_pixel_values, g.frames, vm_base, ppu_vm_size, &s_pixel_program, &fp_size);
        s_fp_scan_uc = NULL;
        if (s_pixel_program) {
            s_fp_scan = s_pixel_program->scan;
            s_fp_scan_uc = fp_uc;
        }
    } else if (rsx_dsp_reg(&g.rsx, 0x08E4)) {
        /* in tiled main memory: as far as the size scan may look, detiled */
        const int fp_tiled = fp_uc && eng_tiled(fp_loc, fp_off, ENG_FP_MAX_BYTES);
        fp_detiled = fp_tiled;
        if (fp_tiled) fp_uc = eng_fetch_detiled(fp_loc, fp_off, ENG_FP_MAX_BYTES);
        /* mnc: the size comes from the per-program scan cache when the program is kept
         * there; s_fp_scan then also carries its structural hash and sampled units for
         * eng_pipeline_get, which would otherwise rescan the program on every draw. */
        s_fp_scan_uc = NULL;
        if (fp_uc && !fp_tiled && rsx_fp_scan_cached(fp_uc, ENG_FP_MAX_BYTES, &s_fp_scan)) {
            fp_size = s_fp_scan.size;
            s_fp_scan_uc = fp_uc;
        } else {
            fp_size = fp_uc ? rsx_fp_program_size(fp_uc, ENG_FP_MAX_BYTES) : 0;
        }
        if (fp_size && !fp_tiled) fp_uc = eng_guest_ptr(NULL, fp_loc, fp_off, fp_size);
        if (!fp_uc) fp_size = 0;
        if (fp_uc != s_fp_scan_uc) s_fp_scan_uc = NULL;
    } else {
        s_fp_scan_uc = NULL;
    }

    /* mnc: kept for the rest of the draw (see s_draw_programs), but not a fragment program
     * read through the detiling buffer, which a later fetch may fill with something else */
    s_draw_programs.vp_uc = vp_uc;
    s_draw_programs.vp_instrs = vp_instrs;
    s_draw_programs.fp_uc = fp_uc;
    s_draw_programs.fp_size = fp_size;
    s_draw_programs.vp_facts = same_vp ? g.vp_last.facts : (vp_instrs && !g_rsx_draw_memo_off)
        ? eng_vp_memo_get(vp_uc, vp_instrs * 16u, ENG_FNV_BASIS) : NULL;
    if (!same_vp) {
        g.vp_last.start = start;
        g.vp_last.changes = g.rsx.vp_changes;
        g.vp_last.instrs = vp_instrs;
        g.vp_last.facts = s_draw_programs.vp_facts;
    }
    s_draw_programs.valid = !fp_detiled && !g_rsx_draw_memo_off;

    if (out_vp) *out_vp = vp_uc;
    if (out_vp_instrs) *out_vp_instrs = vp_instrs;
    if (out_fp) *out_fp = fp_uc;
    if (out_fp_size) *out_fp_size = fp_size;
    return vp_instrs && fp_size;
}

/* mnc: the memo entry of the vertex program eng_guest_programs just returned for this
 * draw, NULL when it has none (a program too long to keep, or the memo switched off) */
static const eng_vp_memo* eng_draw_vp_facts(const u8* vp_uc, u32 vp_instrs)
{
    const eng_vp_memo* m = s_draw_programs.vp_facts;
    return (m && m->uc == vp_uc && m->bytes == vp_instrs * 16u) ? m : NULL;
}

/* The layout the active vertex program actually reads. An uncertain analysis
 * falls back to all sixteen registers (rsx_live_draw.c:3625-3643). */
static const rsx_vertex_layout_plan* eng_vertex_layout(void)
{
    u32 mask = 0xFFFFu;
    const u8* uc = NULL;
    u32 instrs = 0;
    if (eng_guest_programs(&uc, &instrs, NULL, NULL)) {
        const eng_vp_memo* facts = eng_draw_vp_facts(uc, instrs);
        rsx_vp_input_analysis analysis = { 0xFFFFu, 0 };
        if (facts) {   /* mnc: the analysis kept with the program's bytes */
            if (facts->input_mask) mask = facts->input_mask;
        } else if (rsx_vp_analyze_inputs(uc, instrs * 16u, &analysis) == (int)instrs &&
                   analysis.exact && analysis.input_mask) {
            mask = analysis.input_mask;
        }
    }
    /* mnc: it follows from the mask alone, and there are only a few: made once each */
    static struct { rsx_vertex_layout_plan plan; int made; } s_known[64];
    const u32 at = (mask ^ mask >> 6 ^ mask >> 12) & 63u;
    if (!s_known[at].made || s_known[at].plan.mask != mask) {
        rsx_vertex_layout_plan_init(&s_known[at].plan, mask);
        s_known[at].made = 1;
    }
    return &s_known[at].plan;
}

/* What a draw runs before a title has loaded programs of its own.
 *
 * The reference engine has no fallback and drops such a draw, because a title
 * always has both programs resident by the time it draws anything. A general
 * toolkit does not get to assume that: the host harness's fixed-function modes
 * are exactly this case, and so is the first frame of a title that clears and
 * flips before its first SET_TRANSFORM_PROGRAM. It is written in the same HLSL
 * shape the decompilers emit -- ATTRn inputs, the COLOR0/TEXCOORD varyings, the
 * VPConst block and the viewport epilogue -- so it goes through the one
 * pipeline_create the backend already implements rather than needing a second
 * entry point for a built-in shader.
 *
 * Vertex constant rows 0..3 are the transform when the guest programmed them
 * and identity when it did not: an all-zero matrix would collapse every vertex
 * onto the origin. */
static const char* const kEngFixedVS =
"struct VSInput {\n"
"    float4 a0:ATTR0;  float4 a1:ATTR1;  float4 a2:ATTR2;  float4 a3:ATTR3;\n"
"    float4 a4:ATTR4;  float4 a5:ATTR5;  float4 a6:ATTR6;  float4 a7:ATTR7;\n"
"    float4 a8:ATTR8;  float4 a9:ATTR9;  float4 a10:ATTR10; float4 a11:ATTR11;\n"
"    float4 a12:ATTR12; float4 a13:ATTR13; float4 a14:ATTR14; float4 a15:ATTR15;\n"
"};\n"
"struct VSOutput {\n"
"    float4 pos:SV_Position; float4 col0:COLOR0; float4 col1:COLOR1;\n"
"    float4 fog:FOG;\n"
"    float4 t0:TEXCOORD0; float4 t1:TEXCOORD1; float4 t2:TEXCOORD2; float4 t3:TEXCOORD3;\n"
"    float4 t4:TEXCOORD4; float4 t5:TEXCOORD5; float4 t6:TEXCOORD6; float4 t7:TEXCOORD7;\n"
"    float4 t8:TEXCOORD8; float4 t9:TEXCOORD9;\n"
RSX_VP_HLSL_PSIZE_MEMBER
"};\n"
"cbuffer VPConst : register(b0) {\n"
"    float4 vp_c[512];\n"
"    float4 vp_posscale;\n"
"    float4 vp_posoffset;\n"
RSX_VP_HLSL_PSIZE_ROW
"};\n"
RSX_VP_HLSL_PSIZE_FUNC
"VSOutput main(VSInput input) {\n"
"    float4 _p = float4(dot(vp_c[0], input.a0), dot(vp_c[1], input.a0),\n"
"                       dot(vp_c[2], input.a0), dot(vp_c[3], input.a0));\n"
"    float _m = dot(abs(vp_c[0]), 1.0) + dot(abs(vp_c[1]), 1.0)\n"
"             + dot(abs(vp_c[2]), 1.0) + dot(abs(vp_c[3]), 1.0);\n"
"    if (_m == 0.0) _p = input.a0;\n"
"    VSOutput Out;\n"
"    Out.pos = float4(_p.xyz * vp_posscale.xyz + _p.w * vp_posoffset.xyz, _p.w);\n"
"    Out.col0 = input.a3; Out.col1 = float4(0,0,0,1); Out.fog = (float4)0;\n"
"    Out.t0 = input.a8; Out.t1 = (float4)0; Out.t2 = (float4)0; Out.t3 = (float4)0;\n"
"    Out.t4 = (float4)0; Out.t5 = (float4)0; Out.t6 = (float4)0; Out.t7 = (float4)0;\n"
"    Out.t8 = (float4)0; Out.t9 = (float4)0;\n"
/* No vertex program, so no o[6]: always the guest's register, whatever the
 * output mask a previous program left says. */
RSX_VP_HLSL_PSIZE_STORE("vp_pointsize.x")
"    return Out;\n"
"}\n";

static const char* const kEngFixedPS =
"struct PSInput {\n"
"    float4 position : SV_POSITION; float4 col0 : COLOR0; float4 col1 : COLOR1;\n"
"    float4 fog : FOG;\n"
"    float4 tc0:TEXCOORD0; float4 tc1:TEXCOORD1; float4 tc2:TEXCOORD2; float4 tc3:TEXCOORD3;\n"
"    float4 tc4:TEXCOORD4; float4 tc5:TEXCOORD5; float4 tc6:TEXCOORD6; float4 tc7:TEXCOORD7;\n"
"};\n"
"float4 main(PSInput input) : SV_TARGET { return input.col0; }\n";

/* The texture units a translated pixel program samples. Every sampling call
 * the decompiler emits names its unit's sampler, rsx_samp[N], whatever the
 * texture's own spelling (rsx_tex[N] or, with a cube unit, rsx_texN); the
 * declaration's rsx_samp[16] is out of range and so not counted. */
static u32 eng_sampled_units(const char* ps)
{
    u32 mask = 0;
    for (const char* q = ps; (q = strstr(q, "rsx_samp[")) != NULL; q += 9) {
        const unsigned long u = strtoul(q + 9, NULL, 10);
        if (u < RSX_BE_MAX_TEXTURES) mask |= 1u << u;
    }
    return mask;
}

/* The pipeline for this draw, built once per distinct key. A negative result
 * is cached too (handle 0), so a program pair that will not translate is not
 * retried on every draw of every frame. `out_tex_used` gets the units the
 * pixel program samples: all of them for the built-in pair, which keeps
 * every enabled unit bound as before. */
/* Up to 16 comma-separated hex hashes from an environment variable. */
static u32 eng_parse_hash_list(const char* name, u64 out[16])
{
    const char* e = getenv(name);
    u32 n = 0;
    while (e && *e && n < 16) {
        char* end;
        const u64 v = strtoull(e, &end, 16);
        if (end == e) break;
        if (v) out[n++] = v;
        if (*end != ',') break;
        e = end + 1;
    }
    return n;
}

/* The per-draw fragment-program debug knobs; nonzero drops the draw.
 *
 * RSX_ENGINE_SKIP_FP=<hex>[,<hex>...] drops every draw through those
 * fragment programs: which pass paints a wrong smear, halo or black band is
 * found by removing passes one at a time.
 *
 * RSX_ENGINE_REGDUMP_FP=<hex>[,<hex>...] prints the non-zero words of the
 * whole RSX register file at the first draw through each of those programs,
 * so the state of a broken pass can be diffed register by register against a
 * working one -- which state it sets that the engine does not honour. */
static int eng_debug_fp(u64 fp_hash, u32 pipeline)
{
    static int init;
    static u64 skip[16], dump[16];
    static u32 n_skip, n_dump, dumped;
    if (!init) {
        init = 1;
        n_skip = eng_parse_hash_list("RSX_ENGINE_SKIP_FP", skip);
        n_dump = eng_parse_hash_list("RSX_ENGINE_REGDUMP_FP", dump);
    }
    for (u32 i = 0; i < n_dump; i++) {
        if (dump[i] != fp_hash || (dumped & (1u << i))) continue;
        dumped |= 1u << i;
        fprintf(stderr, "[rsx regdump] fp %016llx pipe %u frame %u begin\n",
                (unsigned long long)fp_hash, pipeline, g.frames);
        for (u32 r = 0; r < RSX_DSP_NUM_REGS; r++)
            if (g.rsx.regs[r])
                fprintf(stderr, "[rsx regdump] 0x%04X = 0x%08X\n", r * 4u, g.rsx.regs[r]);
        fprintf(stderr, "[rsx regdump] fp %016llx end\n", (unsigned long long)fp_hash);
    }
    for (u32 i = 0; i < n_skip; i++)
        if (skip[i] == fp_hash) return 1;
    return 0;
}

/* User clip planes. NV4097_SET_USER_CLIP_PLANE_CONTROL (0x1478) holds one
 * 4-bit op per plane (bits 0..23, planes 0..5): 0 disabled, 1 ENABLE_LT, 2
 * ENABLE_GE. The vertex program writes the six distances into o[5].yzw and
 * o[6].yzw (o[5].x is fog, o[6].x the point size). As RPCS3 does
 * (fill_user_clip_data + the VP reg_table): GE keeps d >= 0 (factor +1), LT
 * keeps d <= 0 (factor -1), a disabled plane never clips. A planar
 * reflection clips its mirrored scene at the mirror plane this way; ignored,
 * everything behind the plane was drawn into the reflection.
 * Returns the op per plane, two bits each (0 = no plane enabled), the form
 * rsx_vp_apply_user_clip takes. PS3RECOMP_ENG_USER_CLIP=0 ignores the
 * register (the old behaviour). */
static u32 eng_user_clip_key(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_USER_CLIP"); on = e ? atoi(e) : 1; }
    if (!on) return 0;
    const u32 ctl = rsx_dsp_reg(&g.rsx, 0x1478u);
    u32 key = 0;
    for (u32 p = 0; p < 6; p++) {
        const u32 op = (ctl >> (p * 4u)) & 0xFu;
        if (op == 1u || op == 2u) key |= op << (p * 2u);
    }
    return key;
}

/* A guest fragment program's name for the debug knobs: its structural hash
 * (inline constants excluded) seeded with the FNV offset basis, the value
 * RSX_FP_DEBUG matches in the decompiler. Unlike a backend pipeline handle it
 * does not depend on the order programs are first drawn in, so a program
 * found in one run is named the same in the next. 0 for the built-in one. */
static u64 eng_fp_debug_hash(const u8* fp_uc, u32 fp_size)
{
    return fp_uc && fp_size
        ? rsx_fp_structural_hash(fp_uc, fp_size, 1469598103934665603ull) : 0;
}

/* The depth-bounds test (SET_DEPTH_BOUNDS_TEST_ENABLE 0x0380, MIN 0x0384,
 * MAX 0x0388) on a backend without one (no set_depth_bounds: Metal). A
 * fragment survives only where the depth ALREADY STORED at its pixel lies in
 * [min, max]; the fragment's own depth plays no part. Deferred renderers
 * bound their light volumes and per-cascade shadow passes with it; ignored,
 * those passes reach every pixel their geometry covers. The fragment program
 * does the test instead: a float copy of the depth buffer, taken before the
 * draw (so a bounded draw that also writes depth is tested against the
 * depth before it, as one draw on the hardware is), goes on a texture unit
 * the program does not sample, and rsx_fp_apply_depth_bounds reads it at the
 * pixel and discards. The bounds go in the float4 after fp_alpha. A bound of
 * [0, 1] is no bound. s_dbz says what eng_pipeline_get, the texture binding
 * and the constants need for the current draw. The modes are below
 * (eng_depth_bounds_mode). */
static struct { u32 unit; u32 copy; float mn, mx; } s_dbz;   /* unit + 1, or 0 */

/* PS3RECOMP_ENG_DEPTH_BOUNDS, for a backend without a depth-bounds test of
 * its own. Each snapshot is a pass of its own on a tile-based GPU: Metal ends
 * the render pass it falls in, stores and reloads every attachment around a
 * resolve pass, so its count is the cost.
 *   0: off. The test is ignored, as before the emulation existed.
 *   1 (the default): exact. A new snapshot whenever depth was written since
 *      the last one, into the same texture where the backend can
 *      (depth_snapshot_into) rather than a new allocation each time.
 *   2: per pass. At most one snapshot per render pass (a run of draws on the
 *      same colour targets and zeta), taken at its first bounded draw: depth
 *      written later in the same pass is not seen by its later bounded
 *      draws. Exact for the usual deferred shape (geometry writes depth,
 *      then bounded lights or material passes that do not), and it bounds
 *      the cost at one pass split per pass.
 * s_dbz_mode is file-level so the GPU test can switch modes in one process. */
static int s_dbz_mode = -1;
static int eng_depth_bounds_mode(void)
{
    if (s_dbz_mode < 0) {
        const char* e = getenv("PS3RECOMP_ENG_DEPTH_BOUNDS");
        const int v = e && *e ? atoi(e) : 1;   /* default: exact */
        s_dbz_mode = v == 0 || v == 2 ? v : 1;
    }
    return s_dbz_mode;
}
static int eng_depth_bounds_on(void) { return eng_depth_bounds_mode() != 0; }

/* The render pass a draw belongs to, for mode 2: its colour targets and zeta.
 * Tracked on every draw (so returning to an earlier target set is a new
 * pass) and restarted at every present. */
static u64 s_dbz_pass_key;
static u32 s_dbz_pass_id;
static void eng_dbz_pass_note(const u32* targets, u32 n_targets, u32 zslot)
{
    u64 k = eng_fnv1a(targets, n_targets * sizeof *targets, 1469598103934665603ull);
    k = eng_fnv1a(&zslot, sizeof zslot, k);
    if (k != s_dbz_pass_key) { s_dbz_pass_key = k; s_dbz_pass_id++; }
}

/* RSX_ENG_DBZ_STATS=1: what the emulation costs, per frame, averaged and
 * printed every 60 frames: draws with the test on, those whose bounds were
 * the whole range (skipped), snapshots taken and reused, and the distinct
 * non-trivial bounds the frames used (up to 8 listed). */
static struct {
    int on; u32 flips, draws, trivial, snaps, reused;
    u32 n_pairs; float pairs[8][2];
} s_dbz_stats = { .on = -1 };
static void eng_dbz_stats_pair(float mn, float mx)
{
    for (u32 i = 0; i < s_dbz_stats.n_pairs; i++)
        if (s_dbz_stats.pairs[i][0] == mn && s_dbz_stats.pairs[i][1] == mx) return;
    if (s_dbz_stats.n_pairs < 8) {
        s_dbz_stats.pairs[s_dbz_stats.n_pairs][0] = mn;
        s_dbz_stats.pairs[s_dbz_stats.n_pairs][1] = mx;
        s_dbz_stats.n_pairs++;
    }
}
static void eng_dbz_stats_frame(void)
{
    if (s_dbz_stats.on < 0) s_dbz_stats.on = getenv("RSX_ENG_DBZ_STATS") ? 1 : 0;
    if (!s_dbz_stats.on || ++s_dbz_stats.flips < 60) return;
    const float n = (float)s_dbz_stats.flips;
    fprintf(stderr, "[rsx engine dbz] per frame over %u frames: bounded draws %.1f, whole-range %.1f, "
            "snapshots %.1f, reused %.1f; bounds seen:", s_dbz_stats.flips,
            s_dbz_stats.draws / n, s_dbz_stats.trivial / n, s_dbz_stats.snaps / n, s_dbz_stats.reused / n);
    for (u32 i = 0; i < s_dbz_stats.n_pairs; i++)
        fprintf(stderr, " [%.4f,%.4f]", s_dbz_stats.pairs[i][0], s_dbz_stats.pairs[i][1]);
    fprintf(stderr, "%s\n", s_dbz_stats.n_pairs == 8 ? " ..." : "");
    s_dbz_stats.flips = s_dbz_stats.draws = s_dbz_stats.trivial = 0;
    s_dbz_stats.snaps = s_dbz_stats.reused = s_dbz_stats.n_pairs = 0;
}

static void eng_depth_bounds_prepare(u32 zslot, const rsx_be_render_state* rs,
                                     const u32* targets, u32 n_targets)
{
    eng_dbz_pass_note(targets, n_targets, zslot);
    s_dbz.unit = 0; s_dbz.copy = 0;
    if (g.be->set_depth_bounds || !g.be->depth_snapshot || !rs->depth_bounds_test ||
        zslot == ENG_INVALID || !eng_depth_bounds_on())
        return;
    float mn, mx;
    { const u32 a = rsx_dsp_reg(&g.rsx, M_DEPTH_BOUNDS_MIN), b = rsx_dsp_reg(&g.rsx, M_DEPTH_BOUNDS_MAX);
      memcpy(&mn, &a, 4); memcpy(&mx, &b, 4); }
    /* Saturated into the depth range, as the hardware does (RPCS3
     * clamp_depth_bounds_value); NaN reads as 0. */
    mn = mn > 0.0f ? (mn < 1.0f ? mn : 1.0f) : 0.0f;
    mx = mx > 0.0f ? (mx < 1.0f ? mx : 1.0f) : 0.0f;
    if (s_dbz_stats.on > 0) s_dbz_stats.draws++;
    if (mn <= 0.0f && mx >= 1.0f) { if (s_dbz_stats.on > 0) s_dbz_stats.trivial++; return; }
    if (s_dbz_stats.on > 0) eng_dbz_stats_pair(mn, mx);
    const u8* vp_uc = NULL; const u8* fp_uc = NULL; u32 vp_instrs = 0, fp_size = 0;
    if (!eng_guest_programs(&vp_uc, &vp_instrs, &fp_uc, &fp_size)) return;
    /* A unit the program neither samples nor has declared as a cube or a
     * volume (rsx_fp_apply_depth_bounds reads it as a Texture2D). */
    const u32 busy = rsx_fp_texture_units(fp_uc, fp_size) | eng_cube_mask() | eng_volume_mask();
    int unit = -1;
    for (int u = RSX_BE_MAX_TEXTURES - 1; u >= 0 && unit < 0; u--)
        if (!((busy >> u) & 1u)) unit = u;
    eng_zdepth* z = &g.zdepths[zslot];
    if (unit < 0 || !z->handle) {
        static u32 said;
        if (PS3_LOG_FIRST(said, 4))
            fprintf(stderr, "[rsx engine] depth bounds %.4f..%.4f not applied: %s\n",
                    mn, mx, unit < 0 ? "no free texture unit" : "no depth target");
        return;
    }
    const int same_size = z->dbz_copy && z->dbz_w == z->w && z->dbz_h == z->h;
    const int current = same_size &&
        (z->dbz_serial == z->depth_serial ||
         (eng_depth_bounds_mode() == 2 && z->dbz_pass == s_dbz_pass_id));
    if (!current) {
        if (s_dbz_stats.on > 0) s_dbz_stats.snaps++;
        u32 tex = 0;
        if (same_size && g.be->depth_snapshot_into)   /* reuse the copy's texture */
            tex = g.be->depth_snapshot_into(g.be->user, z->handle, z->dbz_copy);
        if (!tex) tex = g.be->depth_snapshot(g.be->user, z->handle, z->w, z->h);
        if (!tex) return;
        if (z->dbz_copy && z->dbz_copy != tex && g.be->texture_release)
            g.be->texture_release(g.be->user, z->dbz_copy);
        z->dbz_copy = tex; z->dbz_w = z->w; z->dbz_h = z->h;
        z->dbz_serial = z->depth_serial;
        z->dbz_pass = s_dbz_pass_id;
    }
    else if (s_dbz_stats.on > 0) s_dbz_stats.reused++;
    s_dbz.unit = (u32)unit + 1u; s_dbz.copy = z->dbz_copy;
    s_dbz.mn = mn; s_dbz.mx = mx;
}

/* mnc: nonzero = every draw hands the backend the whole vertex constant block, as before
 * (the in-run comparison SPURS_AB=vsc switches it, see libs/spurs/cellSpurs.c) */
volatile int g_rsx_vs_constant_runs_off;

/* mnc: the constant rows the vertex program at `uc` can read, as runs for
 * bind_vs_constants_runs; returns how many (0 for a program that names no constant).
 * Rows less than `gap` rows apart share a run, since a few rows copied for nothing cost
 * less than one more run; `gap` doubles until the runs fit, so the worst case is one run
 * over everything between the first and the last row. A program that can reach any row
 * (rsx_vp_constant_row_mask returns 0), and a NULL `uc`, give one run of all 512. */
static u32 eng_vp_constant_runs(const u8* uc, u32 bytes, rsx_be_constant_run* runs)
{
    u64 mask[8];
    if (!uc || !rsx_vp_constant_row_mask(uc, bytes, mask)) {
        runs[0].first = 0;
        runs[0].count = RSX_DSP_NUM_CONSTANTS;
        return 1;
    }
    for (u32 gap = 4u; ; gap *= 2u) {
        u32 n = 0;
        int fits = 1;
        for (u32 row = 0; row < RSX_DSP_NUM_CONSTANTS; row++) {
            if (!(mask[row >> 6] & (1ull << (row & 63u)))) continue;
            if (n && row - (runs[n - 1u].first + runs[n - 1u].count) < gap) {
                runs[n - 1u].count = (u16)(row + 1u - runs[n - 1u].first);
                continue;
            }
            if (n == RSX_BE_MAX_CONSTANT_RUNS) { fits = 0; break; }
            runs[n].first = (u16)row;
            runs[n].count = 1;
            n++;
        }
        if (fits) return n;
    }
}

/* mnc: everything a pipeline is made from, besides the bytes of its two guest programs. Kept on disk
 * as it is (rsx_pipeline_store.h), so clear it before filling it in; ENG_RECIPE_VERSION goes up when
 * a field changes its meaning or the key is worked out in another way. */
#define ENG_RECIPE_VERSION 1u
typedef struct {
    u64 key;                /* see eng_pipeline_get */
    u32 fixed;              /* the built-in programs, not the guest's */
    u32 vp_instrs, fp_size; /* 16-byte instructions; bytes */
    u32 vp_branch_bits, vtex_mask, ucp;
    u32 fp_ctrl, srgb_output, cube_mask, vol_mask, dbz, n_constants;
    u32 shadow_mask, expand_units, unnorm_mask, wpos_scaled;
    u32 wpos_grid[2];
    u32 unnorm_dim[RSX_DSP_NUM_TEXTURES][3];
    rsx_fp_shadow_desc shadow[RSX_DSP_NUM_TEXTURES];
    u8 gamma_masks[RSX_DSP_NUM_TEXTURES], expand_masks[RSX_DSP_NUM_TEXTURES];
    rsx_be_render_state rs;
    rsx_vertex_layout_plan layout;
    rsx_be_format rt_fmt;
    u32 rt_count;
    u32 topology;           /* of the draw that asked for it */
} eng_pipeline_recipe;

/* Make a pipeline and enter it in g.pipelines, where its key must not be yet; also one that cannot be
 * made (handle 0), so that it is not tried again. NULL when the table is full. */
static const eng_pipeline* eng_pipeline_make(const eng_pipeline_recipe* r, const u8* vp_uc, const u8* fp_uc)
{
    if (g.n_pipelines >= ENG_MAX_PIPELINES) return NULL;
    const int fixed = r->fixed;
    const u32 vp_instrs = r->vp_instrs, fp_size = r->fp_size, dbz = r->dbz;
    const rsx_be_render_state* rs = &r->rs;
    const rsx_vertex_layout_plan* layout = &r->layout;

    u32 handle = 0;
    int vi = 1, fi = 1;
    u32 nconst = 0;
    u32 dbz_bit = 0;
    const unsigned long long text_from = eng_texload_now();   /* mnc: s_texload */
    if (fixed) {
        snprintf(s_vs_hlsl, sizeof s_vs_hlsl, "%s", kEngFixedVS);
        snprintf(s_ps_hlsl, sizeof s_ps_hlsl, "%s", kEngFixedPS);
    } else {
        rsx_vp_set_branch_bits(r->vp_branch_bits);
        vi = rsx_vp_decompile_compact_ex(vp_uc, vp_instrs * 16u, r->vtex_mask,
                                         layout->mask, s_vs_hlsl,
                                         sizeof s_vs_hlsl);
        if (vi > 0 && r->ucp && rsx_vp_apply_user_clip(s_vs_hlsl, sizeof s_vs_hlsl, r->ucp) < 0) {
            vi = -1;
            static u32 said;
            if (PS3_LOG_FIRST(said, 8))
                fprintf(stderr, "[rsx engine] user clip planes 0x%06X: vertex program text not in the"
                                " decompiler's form, draw skipped\n", rsx_dsp_reg(&g.rsx, 0x1478u));
        }
        fi = rsx_fp_decompile_buffered_shadow_color_expand_vol_ex(fp_uc, fp_size, r->fp_ctrl, r->cube_mask, r->vol_mask,
                r->shadow_mask ? r->shadow : NULL, r->gamma_masks, r->expand_units ? r->expand_masks : NULL,
                s_ps_hlsl, sizeof s_ps_hlsl, &nconst);
        if (fi > 0 && nconst != r->n_constants) fi = -1;
        if (fi > 0 && r->wpos_scaled &&
            rsx_fp_apply_wpos_grid(s_ps_hlsl, sizeof s_ps_hlsl, r->wpos_grid[0], r->wpos_grid[1]) < 0)
            fi = -1;
        if (fi > 0 && rsx_fp_apply_unnorm_scale(s_ps_hlsl, sizeof s_ps_hlsl, r->unnorm_mask,
                                                (const u32 (*)[3])r->unnorm_dim, r->cube_mask,
                                                r->vol_mask) < 0)
            fi = -1;
        if (fi > 0 && r->srgb_output &&
            rsx_fp_apply_srgb_output(s_ps_hlsl, sizeof s_ps_hlsl) < 0)
            fi = -1;
        if (fi > 0 && rs->alpha_test_enable &&
            rsx_fp_apply_alpha_test_buffered(s_ps_hlsl, sizeof s_ps_hlsl,
                                             rs->alpha_func) < 0)
            fi = -1;
        if (fi > 0 && dbz) {
            if (rsx_fp_apply_depth_bounds(s_ps_hlsl, sizeof s_ps_hlsl, dbz - 1u) > 0) {
                dbz_bit = 1u << (dbz - 1u);   /* read with Load: no rsx_samp[] names it */
            } else {
                static u32 said;   /* drawn unbounded rather than dropped */
                if (PS3_LOG_FIRST(said, 8))
                    fprintf(stderr, "[rsx engine] depth bounds not applied to a fragment program"
                                    " (unexpected text)\n");
            }
        }
    }
    const unsigned long long text_to = eng_texload_now();
    if (vi > 0 && fi > 0)
        handle = g.be->pipeline_create(g.be->user, s_vs_hlsl, s_ps_hlsl, rs,
                                       layout, layout->stride, r->rt_fmt, r->rt_count);
    s_texload.text_ns += text_to - text_from;
    s_texload.pipeline_ns += eng_texload_now() - text_to;
    s_texload.pipelines++;
    const u64 fp_hash = fixed ? 0 : eng_fp_debug_hash(fp_uc, fp_size);
    /* RSX_ENGINE_SHADER_DUMP=<existing dir>: each new pipeline's two programs
     * as <dir>/pipe<handle>.vs.hlsl and .ps.hlsl, the handle being the one
     * RSX_ENGINE_PASS_DUMP's index names, and a guest fragment program's own
     * ucode as .fp.bin with its address and debug hash (the value
     * RSX_FP_DEBUG, RSX_ENGINE_SKIP_FP and RSX_ENGINE_REGDUMP_FP take) in
     * .fp.txt. A failed pipeline is pipe0. */
    {
        const char* dir = getenv("RSX_ENGINE_SHADER_DUMP");
        if (dir && *dir) {
            char path[1024];
            FILE* f;
            snprintf(path, sizeof path, "%s/pipe%u.vs.hlsl", dir, handle);
            if ((f = fopen(path, "w"))) { fputs(s_vs_hlsl, f); fclose(f); }
            snprintf(path, sizeof path, "%s/pipe%u.ps.hlsl", dir, handle);
            if ((f = fopen(path, "w"))) { fputs(s_ps_hlsl, f); fclose(f); }
            if (!fixed && fp_uc && fp_size) {
                u32 fp_loc = 0;
                const u32 fp_off = rsx_dsp_fragment_program(&g.rsx, &fp_loc);
                snprintf(path, sizeof path, "%s/pipe%u.fp.bin", dir, handle);
                if ((f = fopen(path, "wb"))) { fwrite(fp_uc, 1, fp_size, f); fclose(f); }
                snprintf(path, sizeof path, "%s/pipe%u.fp.txt", dir, handle);
                if ((f = fopen(path, "w"))) {
                    fprintf(f, "location %u offset 0x%08X size %u ctrl 0x%08X\n"
                               "fp %016llx\n",
                            fp_loc, fp_off, fp_size, r->fp_ctrl,
                            (unsigned long long)fp_hash);
                    fclose(f);
                }
            }
        }
    }
    { static u32 logs = 0; if (PS3_LOG_FIRST(logs, 32))
        fprintf(stderr, "[rsx engine] pipeline %016llx: %s vp %d, fp %d,"
                        " %u constants, fp %016llx -> %s\n",
                (unsigned long long)r->key, fixed ? "built-in" : "guest",
                vi, fi, nconst, (unsigned long long)fp_hash,
                handle ? "ok" : "FAILED (draw dropped)"); }

    g.pipelines[g.n_pipelines].key = r->key;
    g.pipelines[g.n_pipelines].fp_hash = fp_hash;
    g.pipelines[g.n_pipelines].handle = handle;
    g.pipelines[g.n_pipelines].fixed = (u8)fixed;
    g.pipelines[g.n_pipelines].tex_used =
        (u16)(fixed ? 0xFFFFu : (eng_sampled_units(s_ps_hlsl) | dbz_bit));
    /* mnc: the vertex program's bytes are part of the key, so the rows it can read are a
     * fact of the pipeline. The built-in program is given the whole block. */
    g.pipelines[g.n_pipelines].n_vp_runs = (u8)eng_vp_constant_runs(
        fixed ? NULL : vp_uc, vp_instrs * 16u, g.pipelines[g.n_pipelines].vp_runs);
    u32 slot = eng_pipeline_slot(r->key);
    while (g.pipeline_index[slot]) slot = (slot + 1u) & (ENG_PIPELINE_INDEX - 1u);
    g.pipeline_index[slot] = (u16)(g.n_pipelines + 1u);
    return &g.pipelines[g.n_pipelines++];
}

/* mnc: the pipeline with this key, NULL when there is none yet. */
static const eng_pipeline* eng_pipeline_find(u64 key)
{
    for (u32 slot = eng_pipeline_slot(key); g.pipeline_index[slot]; slot = (slot + 1u) & (ENG_PIPELINE_INDEX - 1u)) {
        const eng_pipeline* p = &g.pipelines[g.pipeline_index[slot] - 1u];
        if (p->key == key) return p;
    }
    return NULL;
}

/* mnc: the pipelines by a key that is quick to work out (eng_pipeline_quick_key). The full key lists the
 * whole state byte by byte, since it also names the pipeline on disk, and was a quarter of the time of a
 * draw. Its answer is kept here. Entries point into g.pipelines, so they go when that is cleared. */
#define ENG_QUICK_PIPELINES 4096u
static struct { u64 key; const eng_pipeline* pipeline; } s_quick_pipelines[ENG_QUICK_PIPELINES];

/* mnc: PS3RECOMP_ENG_PIPELINE_CHECK=1: work the full key out as well, and report when the two disagree. */
static int eng_pipeline_check(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_PIPELINE_CHECK"); on = e && atoi(e) != 0; }
    return on;
}

/* mnc: a hash of the state a pipeline is made from; most draws have the one of the draw before. */
static u64 eng_render_state_quick(const rsx_be_render_state* rs)
{
    if (rs == &s_state.render && s_state.quick) return s_state.quick;   /* decoded once, hashed once */
    static rsx_be_render_state last;
    static u64 hash;
    if (!hash || memcmp(&last, rs, sizeof last) != 0) {
        last = *rs;
        hash = rsx_draw_engine_hash_render_state(rs, ENG_FNV_BASIS);
    }
    if (rs == &s_state.render) s_state.quick = hash;
    return hash;
}

/* `out_entry` (mnc): the pipeline's entry in g.pipelines, NULL when there is none. */
static u32 eng_pipeline_get(const rsx_vertex_layout_plan* layout,
                            const rsx_be_render_state* rs,
                            rsx_be_format rt_fmt, u32 rt_count, rsx_topology topology, int* out_fixed,
                            u32* out_tex_used, u64* out_fp_hash,
                            const eng_pipeline** out_entry)
{
    *out_fixed = 1;
    *out_tex_used = 0;
    *out_fp_hash = 0;
    *out_entry = NULL;
    const u8* vp_uc = NULL;
    const u8* fp_uc = NULL;
    u32 vp_instrs = 0, fp_size = 0;
    /* No resident program pair means the built-in one; see kEngFixedVS. */
    const int fixed = !eng_guest_programs(&vp_uc, &vp_instrs, &fp_uc, &fp_size);

    const u32 fp_ctrl  = rsx_dsp_shader_control(&g.rsx);
    const u32 srgb_output = !fixed && rsx_fp_srgb_output_enabled(
        rsx_dsp_reg(&g.rsx, 0x1FECu), fp_ctrl,
        rsx_dsp_reg(&g.rsx, 0x0208u) & 0x1Fu);
    const u32 cube_mask = eng_cube_mask();
    const u32 vol_mask = eng_volume_mask();
    const u32 vtex_mask = eng_vtex_mask();
    /* BRB/CLB outcomes are baked into the program: the branch bits are
     * identity only for a program that tests them. */
    /* mnc: kept with the program's bytes when the draw has a memo entry for them */
    const eng_vp_memo* vp_facts = fixed ? NULL : eng_draw_vp_facts(vp_uc, vp_instrs);
    const int vp_branch_bits_used = !fixed && (vp_facts ? vp_facts->branch_bits_used
        : rsx_vp_uses_branch_bits(vp_uc, vp_instrs * 16u));
    const u32 vp_branch_bits = vp_branch_bits_used ? rsx_dsp_reg(&g.rsx, 0x1FF8u) : 0;
    const u32 ucp = fixed ? 0 : eng_user_clip_key();
    const u32 dbz = fixed ? 0 : s_dbz.unit;   /* eng_depth_bounds_prepare: unit + 1 */

    rsx_fp_shadow_desc shadow[RSX_DSP_NUM_TEXTURES] = {{0}};
    u32 shadow_mask = 0;
    /* mnc: the cached scan of this program, when eng_guest_programs found one */
    const rsx_fp_scan* scan = (!fixed && fp_uc && s_fp_scan_uc == fp_uc) ? &s_fp_scan : NULL;
    const u32 sampled_units = fixed ? 0
        : scan ? scan->texture_units : rsx_fp_texture_units(fp_uc, fp_size);

    g.fp_constants.count = 0;
    if (scan && s_pixel_program) rsx_pixel_program_constants(s_pixel_program, s_pixel_values, &g.fp_constants);   /* mnc */
    else if (!fixed && (scan ? rsx_fp_scan_constants(scan, fp_uc, &g.fp_constants)   /* mnc */
                             : rsx_fp_collect_constants(fp_uc, fp_size, &g.fp_constants)) < 0)
        return 0;

    /* mnc: a target the title fills with several samples a pixel, which the backend draws as whole pixels */
    int whole_pixels = 0;
    if ((rsx_dsp_reg(&g.rsx, 0x0208u) >> 12 & 0xFu) != 0 && g.be->target_samples) {
        rsx_dsp_surface target;
        rsx_dsp_get_surface(&g.rsx, &target);
        whole_pixels = target.aa_sx > 1u && g.be->target_samples(g.be->user, target.clip_w, target.clip_h, target.aa_sx) == 1u;
    }

    /* mnc: the quick key. Everything the full key below is made from is in it, or something that decides
     * it: the masks say which units count, and s_unit_facts[].key what those are set to. */
    u64 quick = 0;
    const eng_pipeline* quick_known = NULL;
    if (scan && scan->structural && vp_facts && !g_rsx_unit_memo_off) {
        const u32 shadow_units = sampled_units & s_shadow_units;
        const u32 gamma_set_units = scan->gamma_units & s_gamma_units;
        const u32 expand_set_units = scan->expand_units & s_expand_units;
        const u32 unnorm_units = sampled_units & g.unnorm_units & ~shadow_units;
        const u32 antialias = rsx_dsp_reg(&g.rsx, 0x0208u) >> 12 & 0xFu;
        quick = eng_mix(vp_facts->hash, scan->structural);
        quick = eng_mix(quick, (u64)vp_branch_bits << 32 | ucp);
        quick = eng_mix(quick, (u64)cube_mask | (u64)vol_mask << 16 | (u64)vtex_mask << 32 | (u64)(fp_ctrl & 0x4Eu) << 40 |
                               (u64)antialias << 48 | (u64)dbz << 52 | (u64)(srgb_output != 0) << 60 |
                               (u64)(vp_branch_bits_used != 0) << 61 | (u64)(whole_pixels != 0) << 62);
        quick = eng_mix(quick, (u64)shadow_units | (u64)gamma_set_units << 16 | (u64)expand_set_units << 32 | (u64)unnorm_units << 48);
        quick = eng_mix(quick, (u64)layout->mask << 32 | layout->stride);
        quick = eng_mix(quick, (u64)rt_count << 32 | (u32)rt_fmt);
        quick = eng_mix(quick, eng_render_state_quick(rs));
        for (u32 left = shadow_units | gamma_set_units | expand_set_units | unnorm_units; left; left &= left - 1u)
            quick = eng_mix(quick, s_unit_facts[__builtin_ctz(left)].key);
        if (s_quick_pipelines[quick & (ENG_QUICK_PIPELINES - 1u)].key == quick)
            quick_known = s_quick_pipelines[quick & (ENG_QUICK_PIPELINES - 1u)].pipeline;
        if (quick_known && !eng_pipeline_check()) {
            *out_fixed = quick_known->fixed;
            *out_tex_used = quick_known->tex_used;
            *out_fp_hash = quick_known->fp_hash;
            *out_entry = quick_known;
            return quick_known->handle;
        }
    }
    for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; u++) {
        if (!(sampled_units & (1u << u))) continue;
        rsx_dsp_texture t;
        eng_get_texture(u, &t);
        rsx_fp_shadow_desc_from_texture(&shadow[u], t.format, t.dimension,
            t.cubemap, t.mipmaps, t.filter, t.wrap, t.control0);
        if (shadow[u].enabled) shadow_mask |= 1u << u;
    }
    /* mnc: with the cached scan at hand (scan->gamma_units, scan->expand_units: the units the
     * program could ask it for) only those units' registers are decoded, and the program is not
     * walked again. The same answer: the walk returns the units it finds whose mask is not 0. */
    u8 gamma_masks[RSX_DSP_NUM_TEXTURES] = {0};
    const u32 gamma_ask = fixed ? 0 : scan ? scan->gamma_units : 0xFFFFu;
    u32 gamma_set = 0;
    for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; ++u) {
        if (!(gamma_ask & (1u << u))) continue;
        rsx_dsp_texture t; eng_get_texture(u, &t);
        if (t.enabled) gamma_masks[u] = rsx_texture_gamma_mask(t.format, t.remap, t.filter, t.wrap);
        if (gamma_masks[u]) gamma_set |= 1u << u;
    }
    const u32 gamma_units = fixed || scan ? gamma_set
        : rsx_fp_texture_gamma_units(fp_uc, fp_size, gamma_masks);
    for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; ++u)
        if (!(gamma_units & (1u << u))) gamma_masks[u] = 0;
    /* Texture sign expansion: SET_TEXTURE_ADDRESS's UNSIGNED_REMAP_BIASED
     * asks that every fetch come back re-centred to -1..1. Same rule as
     * gamma: only units the program samples count. */
    u8 expand_masks[RSX_DSP_NUM_TEXTURES] = {0};
    const u32 expand_ask = fixed ? 0 : scan ? scan->expand_units : 0xFFFFu;   /* mnc: as above */
    u32 expand_set = 0;
    for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; ++u) {
        if (!(expand_ask & (1u << u))) continue;
        rsx_dsp_texture t; eng_get_texture(u, &t);
        if (t.enabled) expand_masks[u] = rsx_texture_expand_mask(t.format, t.remap, t.filter, t.wrap);
        if (expand_masks[u]) expand_set |= 1u << u;
    }
    const u32 expand_units = fixed || scan ? expand_set
        : rsx_fp_texture_expand_units(fp_uc, fp_size, expand_masks);
    for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; ++u)
        if (!(expand_units & (1u << u))) expand_masks[u] = 0;

    u32 unnorm_dim[RSX_DSP_NUM_TEXTURES][3];
    /* Shadow helpers normalize against the bound resource themselves. Only
     * sampled ordinary UN units need baked dimensions or cache identity. */
    const u32 unnorm_mask = eng_unnorm_units(unnorm_dim) &
        (fixed ? 0xFFFFu : sampled_units) & ~shadow_mask;
    for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; u++)
        if (!(unnorm_mask & (1u << u)))
            unnorm_dim[u][0] = unnorm_dim[u][1] = unnorm_dim[u][2] = 0;

    /* An antialiased target is held at its sample grid; WPOS must still count
     * pixels (rsx_fp_apply_wpos_grid). */
    rsx_dsp_surface sf;
    rsx_dsp_get_surface(&g.rsx, &sf);
    const u32 wpos_grid[2] = { whole_pixels || !sf.aa_sx ? 1u : sf.aa_sx, sf.aa_sy ? sf.aa_sy : 1u };
    const int wpos_scaled = !fixed && (wpos_grid[0] > 1u || wpos_grid[1] > 1u);

    /* Identity: the vertex program's own bytes, the fragment program's
     * STRUCTURE (its inline constants are hoisted into the buffered block, so
     * a constant change must not be a new pipeline), the export-width bit of
     * SHADER_CONTROL, the cube and vertex-texture masks, the input layout,
     * and the structural render state. */
    u64 key = ENG_FNV_BASIS;
    if (fixed) {
        static const u32 fixed_tag = 0x4E464958u;   /* "XIFN" */
        key = eng_fnv1a(&fixed_tag, sizeof fixed_tag, key);
    } else {
        key = vp_facts ? vp_facts->hash : eng_vp_hash(vp_uc, vp_instrs * 16u, key);
        if (vp_branch_bits_used) key = eng_fnv1a(&vp_branch_bits, sizeof vp_branch_bits, key);
        if (scan) {
            /* mnc: the cached structural hash, mixed in; zero means a malformed program */
            if (!scan->structural) return 0;
            key = eng_fnv1a(&scan->structural, sizeof scan->structural, key);
        } else {
            key = rsx_fp_structural_hash(fp_uc, fp_size, key);
            if (!key) return 0;
        }
        const u32 fp_ctrl_key = fp_ctrl & 0x4Eu; /* colour width and fragment depth export */
        key = eng_fnv1a(&fp_ctrl_key, sizeof fp_ctrl_key, key);
        if (srgb_output) key = eng_fnv1a(&srgb_output, sizeof srgb_output, key);
        if (gamma_units) key = eng_fnv1a(gamma_masks, sizeof gamma_masks, key);
        if (expand_units) key = eng_fnv1a(expand_masks, sizeof expand_masks, key);
        key = eng_fnv1a(&cube_mask, sizeof cube_mask, key);
        if (vol_mask) key = eng_fnv1a(&vol_mask, sizeof vol_mask, key);
        if (shadow_mask) {
            key = eng_fnv1a(&shadow_mask, sizeof shadow_mask, key);
            key = eng_fnv1a(shadow, sizeof shadow, key);
        }
        key = eng_fnv1a(&vtex_mask, sizeof vtex_mask, key);
        if (ucp) key = eng_fnv1a(&ucp, sizeof ucp, key);
        if (dbz) { const u32 tag = 0x5A424400u | dbz; key = eng_fnv1a(&tag, sizeof tag, key); }
        key = eng_fnv1a(&unnorm_mask, sizeof unnorm_mask, key);
        if (unnorm_mask) key = eng_fnv1a(unnorm_dim, sizeof unnorm_dim, key);
        if (wpos_scaled) key = eng_fnv1a(wpos_grid, sizeof wpos_grid, key);
    }
    key = eng_fnv1a(&layout->mask, sizeof layout->mask, key);
    key = eng_fnv1a(&layout->stride, sizeof layout->stride, key);
    key = eng_fnv1a(&rt_fmt, sizeof rt_fmt, key);
    /* How many colour attachments the pass will have is pipeline identity:
     * a host API matches the two against each other. */
    key = eng_fnv1a(&rt_count, sizeof rt_count, key);
    key = rsx_draw_engine_hash_render_state(rs, key);

    const eng_pipeline* known = eng_pipeline_find(key);
    if (quick_known && known != quick_known) {   /* mnc: only with PS3RECOMP_ENG_PIPELINE_CHECK */
        static u32 said;
        if (PS3_LOG_FIRST(said, 16))
            fprintf(stderr, "[rsx engine] the quick pipeline key %016llx is WRONG: %016llx, not %016llx\n",
                    (unsigned long long)quick, (unsigned long long)quick_known->key, (unsigned long long)key);
    }
    if (known) {
        if (quick) {
            s_quick_pipelines[quick & (ENG_QUICK_PIPELINES - 1u)].key = quick;
            s_quick_pipelines[quick & (ENG_QUICK_PIPELINES - 1u)].pipeline = known;
        }
        *out_fixed = known->fixed;
        *out_tex_used = known->tex_used;
        *out_fp_hash = known->fp_hash;
        *out_entry = known;
        return known->handle;
    }
    /* mnc: made from a description, so that a later run can make it from the same one */
    static eng_pipeline_recipe r;
    memset(&r, 0, sizeof r);
    r.key = key;
    r.fixed = (u32)fixed;
    r.vp_instrs = fixed ? 0 : vp_instrs;
    r.fp_size = fixed ? 0 : fp_size;
    r.vp_branch_bits = vp_branch_bits;
    r.vtex_mask = vtex_mask;
    r.ucp = ucp;
    r.fp_ctrl = fp_ctrl;
    r.srgb_output = srgb_output;
    r.cube_mask = cube_mask;
    r.vol_mask = vol_mask;
    r.dbz = dbz;
    r.n_constants = g.fp_constants.count;
    r.shadow_mask = shadow_mask;
    r.expand_units = expand_units;
    r.unnorm_mask = unnorm_mask;
    r.wpos_scaled = (u32)wpos_scaled;
    memcpy(r.wpos_grid, wpos_grid, sizeof r.wpos_grid);
    memcpy(r.unnorm_dim, unnorm_dim, sizeof r.unnorm_dim);
    memcpy(r.shadow, shadow, sizeof r.shadow);
    memcpy(r.gamma_masks, gamma_masks, sizeof r.gamma_masks);
    memcpy(r.expand_masks, expand_masks, sizeof r.expand_masks);
    r.rs = *rs;
    r.layout = *layout;
    r.rt_fmt = rt_fmt;
    r.rt_count = rt_count;
    r.topology = (u32)topology;
    const eng_pipeline* p = eng_pipeline_make(&r, vp_uc, fp_uc);
    if (!p) return 0;
    if (p->handle) rsx_pstore_add(&r, vp_uc, r.vp_instrs * 16u, fp_uc, r.fp_size);
    *out_fixed = p->fixed;
    *out_tex_used = p->tex_used;
    *out_fp_hash = p->fp_hash;
    *out_entry = p;
    return p->handle;
}

/* mnc: PS3RECOMP_PIPELINE_STORE=<file>: open the list of the pipelines that earlier runs needed. */
static void eng_pipelines_open(void)
{
    const char* path = getenv("PS3RECOMP_PIPELINE_STORE");
    if (!path || !*path) return;
    const int known = rsx_pstore_open(path, ENG_RECIPE_VERSION, sizeof(eng_pipeline_recipe));
    if (known < 0) fprintf(stderr, "[rsx engine] pipeline list %s cannot be written\n", path);
    else fprintf(stderr, "[rsx engine] pipeline list: %d known from earlier runs\n", known);
}

/* mnc: at each flip: make pipelines of that list, for about ENG_PREPARE_NS and at least one, until all
 * are there. A few hundred flips are enough, and a title shows its logos for longer. */
#define ENG_PREPARE_NS 2000000ull
static void eng_pipelines_prepare(void)
{
    static u32 s_made;
    static unsigned long long s_spent;
    if (!s_pstore.data) return;
    const unsigned long long from = eng_churn_now_ns();
    static eng_pipeline_recipe r;
    const u8 *vp_uc, *fp_uc;
    u32 vp_bytes, fp_bytes;
    unsigned long long now = from;
    while (now - from < ENG_PREPARE_NS) {
        if (!rsx_pstore_next(&r, &vp_uc, &vp_bytes, &fp_uc, &fp_bytes)) {
            fprintf(stderr, "[rsx engine] pipeline list: %u made ahead in %.0f ms\n", s_made, (double)(s_spent + now - from) / 1e6);
            return;
        }
        if (r.vp_instrs * 16u == vp_bytes && r.fp_size == fp_bytes && !eng_pipeline_find(r.key)) {
            const eng_pipeline* p = eng_pipeline_make(&r, vp_uc, fp_uc);
            if (p && p->handle && g.be->pipeline_prepare) g.be->pipeline_prepare(g.be->user, p->handle, (rsx_topology)r.topology);
            s_made++;
        }
        now = eng_churn_now_ns();
    }
    s_spent += now - from;
}

/* ---- draw accumulation --------------------------------------------------- */

static void dc_reset(void)
{
    dc.n_arr = dc.n_idx = dc.n_packets = 0;
    dc.n_refs = dc.n_source_refs = dc.n_verts = dc.n_cuts = 0;
    dc.refs_remapped = 0;
    dc.fetch_ok = 1;
    dc.inl = NULL;
    dc.inl_bytes = 0;
    dc.n_immediate = 0;
    dc.mesh = 0;
}

static int dc_push_ref(u32 vertex_id, u32 base_index)
{
    if (dc.n_refs >= dc.cap_refs) {
        const u32 next = dc.cap_refs ? dc.cap_refs * 2u : 4096u;
        rsx_vertex_ref* r = (rsx_vertex_ref*)realloc(dc.refs,
                                                     (size_t)next * sizeof(*r));
        if (!r) return 0;
        dc.refs = r;
        dc.cap_refs = next;
    }
    dc.refs[dc.n_refs].vertex_id = vertex_id;
    dc.refs[dc.n_refs].base_index = base_index;
    dc.n_refs++;
    return 1;
}

/* Room for `more` references past dc.n_refs, grown as dc_push_ref grows. */
static int dc_reserve_refs(u32 more)
{
    const u64 want = (u64)dc.n_refs + more;
    if (want <= dc.cap_refs) return 1;
    if (want > 0xFFFFFFFFull) return 0;
    u64 next = dc.cap_refs ? dc.cap_refs : 4096u;
    while (next < want) next *= 2u;
    if (next > 0xFFFFFFFFull) next = want;
    rsx_vertex_ref* r = (rsx_vertex_ref*)realloc(dc.refs, (size_t)next * sizeof(*r));
    if (!r) return 0;
    dc.refs = r;
    dc.cap_refs = (u32)next;
    return 1;
}

/* A run of big-endian indices appended as references in one pass: the
 * capacity is reserved up front and the loop works on locals, which the
 * per-index dc_push_ref (reloading dc after every store) could not. A
 * restart sentinel still cuts the strip where it stands. */
/* mnc: the wide loop below stores a reference as its two 32-bit words side by side */
_Static_assert(sizeof(rsx_vertex_ref) == 8u && offsetof(rsx_vertex_ref, base_index) == 4u,
               "rsx_vertex_ref is vertex_id then base_index, four bytes each");
static int dc_push_index_run(const u8* run, u32 count, int is_u32, u32 base_index,
                             int restart_en, u32 restart_val)
{
    if (!dc_reserve_refs(count)) return 0;
    rsx_vertex_ref* out = dc.refs;
    u32 n = dc.n_refs;
    if (is_u32) {
        for (u32 i = 0; i < count; i++) {
            const u8* p = run + (size_t)i * 4u;
            const u32 index = ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
            if (restart_en && index == restart_val) {
                dc.n_refs = n;
                if (!rsx_restart_cut_push(&dc.cuts, &dc.n_cuts, &dc.cap_cuts, n)) return 0;
                continue;
            }
            out[n].vertex_id = index; out[n].base_index = base_index; n++;
        }
    } else if (!restart_en) {
        u32 i = 0;
#if defined(__SSE4_1__)
        /* mnc: eight indices a step: the bytes of each swapped, widened to 32 bits and
         * laid out with the base index beside each (a reference is those two words, see
         * the assert above this function). One index at a time this loop was half of
         * sink_end in Midnight Club LA. */
        if (!g_rsx_draw_memo_off) {
            const __m128i swap = _mm_setr_epi8(1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14);
            const __m128i base = _mm_set1_epi32((int)base_index);
            for (; i + 8u <= count; i += 8u) {
                const __m128i ids = _mm_shuffle_epi8(
                    _mm_loadu_si128((const __m128i*)(run + 2u * (size_t)i)), swap);
                const __m128i lo = _mm_cvtepu16_epi32(ids);
                const __m128i hi = _mm_cvtepu16_epi32(_mm_srli_si128(ids, 8));
                _mm_storeu_si128((__m128i*)&out[n + i],      _mm_unpacklo_epi32(lo, base));
                _mm_storeu_si128((__m128i*)&out[n + i + 2u], _mm_unpackhi_epi32(lo, base));
                _mm_storeu_si128((__m128i*)&out[n + i + 4u], _mm_unpacklo_epi32(hi, base));
                _mm_storeu_si128((__m128i*)&out[n + i + 6u], _mm_unpackhi_epi32(hi, base));
            }
        }
#endif
        for (; i < count; i++) {
            out[n + i].vertex_id = (u32)((run[2u * i] << 8) | run[2u * i + 1u]);
            out[n + i].base_index = base_index;
        }
        n += count;
    } else {
        for (u32 i = 0; i < count; i++) {
            const u32 index = (u32)((run[2u * i] << 8) | run[2u * i + 1u]);
            if (index == restart_val) {
                dc.n_refs = n;
                if (!rsx_restart_cut_push(&dc.cuts, &dc.n_cuts, &dc.cap_cuts, n)) return 0;
                continue;
            }
            out[n].vertex_id = index; out[n].base_index = base_index; n++;
        }
    }
    dc.n_refs = n;
    return 1;
}

static int dc_reserve_verts(u64 bytes)
{
    if (bytes <= dc.verts_cap) return 1;
    u64 next = dc.verts_cap ? dc.verts_cap : (1u << 20);
    while (next < bytes) next *= 2u;
    u8* v = (u8*)realloc(dc.verts, (size_t)next);
    if (!v) return 0;
    dc.verts = v;
    dc.verts_cap = next;
    return 1;
}

static int dc_reserve_indices(u32 count)
{
    if (count <= g.index_cap) return 1;
    u32 next = g.index_cap ? g.index_cap : 4096u;
    while (next < count) next *= 2u;
    u32* p = (u32*)realloc(g.indices, (size_t)next * sizeof(u32));
    if (!p) return 0;
    g.indices = p;
    g.index_cap = next;
    return 1;
}

/* Turn this group's batches into a reference list, recording a CUT rather
 * than fetching a phantom vertex wherever the restart sentinel appears, then
 * collapse repeated references and fetch each unique vertex once.
 * rsx_live_draw.c's fetch_batches_hoisted (4165-4292). */
static void dc_fetch(const rsx_vertex_layout_plan* layout, int allow_remap)
{
    if (dc.n_immediate) {
        dc.n_source_refs = dc.n_immediate;
        if (!dc_reserve_verts((u64)dc.n_immediate * layout->stride)) {
            dc.fetch_ok = 0;
            return;
        }
        for (u32 v = 0; v < dc.n_immediate; v++)
            for (u32 slot = 0; slot < layout->count; slot++)
                memcpy(dc.verts + (u64)v * layout->stride + slot * 16u,
                       dc.immediate[v][layout->attrs[slot]], 16u);
        dc.n_verts = dc.n_immediate;
        return;
    }
    for (u32 b = 0; b < dc.n_arr && dc.fetch_ok; b++)
        for (u32 i = 0; i < dc.arr[b].count && dc.fetch_ok; i++)
            if (!dc_push_ref(dc.arr[b].first + i, 0)) dc.fetch_ok = 0;

    if (dc.n_idx && dc.fetch_ok) {
        const u32 base_index = rsx_dsp_vertex_data_base_index(&g.rsx);
        rsx_dsp_index_array ia;
        rsx_dsp_get_index_array(&g.rsx, &ia);
        const u32 esz = ia.is_u32 ? 4u : 2u;
        const int restart_en = rsx_dsp_restart_index_enabled(&g.rsx, ia.is_u32);
        const u32 restart_val = rsx_dsp_restart_index(&g.rsx);
        /* The index array's location field is a DMA selector, not the
         * rsx_dsp location enum: 0 selects local memory. */
        const u32 ia_loc = ia.location ? RSX_LOCATION_MAIN : RSX_LOCATION_LOCAL;

        for (u32 b = 0; b < dc.n_idx && dc.fetch_ok; b++) {
            const u32 first = dc.idx[b].first, count = dc.idx[b].count;
            const u64 start = (u64)ia.offset + (u64)first * esz;
            const u64 bytes = (u64)count * esz;
            const u8* run = NULL;
            if (count && start <= 0xFFFFFFFFull && bytes <= 0xFFFFFFFFull &&
                start + bytes <= 0x100000000ull)
                run = eng_fetch_ptr(NULL, ia_loc, (u32)start, (u32)bytes);
            if (run) {
                if (!dc_push_index_run(run, count, ia.is_u32, base_index, restart_en, restart_val))
                    dc.fetch_ok = 0;
                continue;
            }
            for (u32 i = 0; i < count && dc.fetch_ok; i++) {
                const u8* p = run ? run + (size_t)i * esz
                    : eng_fetch_ptr(NULL, ia_loc, ia.offset + (first + i) * esz, esz);
                if (!p) { dc.fetch_ok = 0; break; }
                const u32 index = ia.is_u32
                    ? (((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3])
                    : (u32)((p[0] << 8) | p[1]);
                if (restart_en && index == restart_val) {
                    if (!rsx_restart_cut_push(&dc.cuts, &dc.n_cuts, &dc.cap_cuts,
                                              dc.n_refs))
                        dc.fetch_ok = 0;
                    continue;
                }
                if (!dc_push_ref(index, base_index)) dc.fetch_ok = 0;
            }
        }
    }
    if (!dc.fetch_ok) return;

    dc.n_source_refs = dc.n_refs;
    /* Only a topology this engine rebuilds through an index buffer may share
     * repeated references. A line strip or a point list is drawn in the order
     * it arrived, so collapsing duplicates would reorder it. */
    int run = 0;   /* mnc: the references left are one run of consecutive vertices */
    if (allow_remap && dc.n_refs > 1) {
        u32 unique = dc.n_refs;
        if (rsx_vertex_remap_build(&dc.ref_remap, dc.refs, dc.n_refs, &unique)) {
            dc.refs_remapped = unique < dc.n_refs;
            dc.n_refs = unique;
            run = dc.ref_remap.run != 0;
        }
    }

    dc.layout = *layout;
    rsx_vertex_fetch_plan_init(&dc.fetch_plan, &g.rsx, layout, eng_fetch_ptr, NULL);
    rsx_vertex_fetch_plan_set_inline(&dc.fetch_plan, &g.rsx, dc.inl, dc.inl_bytes);
    if (run) rsx_vertex_fetch_plan_prepare_run(&dc.fetch_plan, dc.refs, dc.n_refs);   /* mnc */
    else rsx_vertex_fetch_plan_prepare(&dc.fetch_plan, dc.refs, dc.n_refs);
    if (!dc_reserve_verts((u64)dc.n_refs * layout->stride)) {
        dc.fetch_ok = 0;
        return;
    }
    /* mnc: a run is fetched as consecutive elements, see rsx_vertex_fetch_many_run */
    if (!(run ? rsx_vertex_fetch_many_run(&dc.fetch_plan, dc.refs, dc.n_refs,
                                          layout->stride ? dc.verts : NULL)
              : rsx_vertex_fetch_many(&dc.fetch_plan, dc.refs, dc.n_refs,
                                      layout->stride ? dc.verts : NULL))) {
        dc.fetch_ok = 0;
        return;
    }
    dc.n_verts = dc.n_refs;
}

/* ---- sink ---------------------------------------------------------------- */

static void sink_begin(void* user, const rsx_dispatch* r, u32 prim)
{
    (void)user; (void)prim;
    dc_reset();
    dc.inline_dropped_at_begin = r->inline_dropped;
}

/* A malformed/unbounded group must not render a truncated primitive. */
#define ENG_MAX_IMMEDIATE_VERTICES 4096u
static void sink_immediate_vertex(void* user, const rsx_dispatch* r)
{
    (void)user;
    dc.n_packets++;
    if (!dc.fetch_ok) return;
    if (dc.n_immediate == ENG_MAX_IMMEDIATE_VERTICES) {
        dc.fetch_ok = 0;
        return;
    }
    if (dc.n_immediate == dc.cap_immediate) {
        const u32 next = dc.cap_immediate ? dc.cap_immediate * 2u : 64u;
        void* p = realloc(dc.immediate, (size_t)next * sizeof(*dc.immediate));
        if (!p) { dc.fetch_ok = 0; return; }
        dc.immediate = p;
        dc.cap_immediate = next;
    }
    for (u32 attr = 0; attr < RSX_DSP_NUM_VERTEX_ATTR; attr++) {
        float* value = dc.immediate[dc.n_immediate][attr];
        rsx_dsp_vertex_default(r, attr, value);
        /* The legacy default getter treats all-zero words as unwritten.
         * Direct and folded constants may explicitly set W/alpha to zero. */
        const u32 base = (0x1C00u + attr * 16u) >> 2;
        if (r->seen[base] || r->seen[base + 1] ||
            r->seen[base + 2] || r->seen[base + 3])
            memcpy(value, &r->regs[base], 16u);
    }
    dc.n_immediate++;
}

static void sink_draw_arrays(void* user, const rsx_dispatch* r, u32 first, u32 count)
{
    (void)user; (void)r;
    dc.n_packets++;
    if (dc.n_arr >= ENG_MAX_BATCHES) return;
    dc.arr[dc.n_arr].first = first;
    dc.arr[dc.n_arr].count = count;
    dc.n_arr++;
}

/* INLINE_ARRAY delivers one finished stream rather than a (first, count)
 * range; queue it as an ordinary consecutive batch and let the fetch plan
 * read the vertices out of it (rsx_vertex_fetch_plan_set_inline). */
static void sink_inline_array(void* user, const rsx_dispatch* r,
                              const u8* data, u32 bytes)
{
    (void)user;
    /* Record source presence even when its declaration or length is invalid,
     * so mixed immediate/inline groups cannot draw a partial prefix. */
    dc.inl = data;
    dc.inl_bytes = bytes;
    const u32 stride = rsx_vertex_inline_layout(r, NULL);
    if (!stride || bytes < stride) return;
    dc.n_packets++;
    if (dc.n_arr >= ENG_MAX_BATCHES) return;
    dc.arr[dc.n_arr].first = 0;
    dc.arr[dc.n_arr].count = bytes / stride;
    dc.n_arr++;
}

static void sink_draw_index(void* user, const rsx_dispatch* r, u32 first, u32 count)
{
    (void)user; (void)r;
    dc.n_packets++;
    if (dc.n_idx >= ENG_MAX_BATCHES) return;
    dc.idx[dc.n_idx].first = first;
    dc.idx[dc.n_idx].count = count;
    dc.n_idx++;
}

/* Which texture units this draw binds, and from where: a unit naming a
 * registered colour surface samples that live target rather than guest
 * memory (every post-process, shadow and reflection in a PS3 title is a
 * render-to-texture read back through a texture unit), a unit naming a
 * tracked zeta in DEPTH24_D8 samples its snapshot, and everything else is a
 * guest upload (rsx_live_draw.c:5986-6062). */
/* A direct copy is valid only for the entire matching physical sample
 * layout. Reinterpreted, swizzled, mipmapped and subrectangle aliases need a
 * different conversion and must not silently sample stale guest bytes. */
static int eng_color_feedback_compatible(const eng_surface* s,
                                          const rsx_dsp_texture* t,
                                          const rsx_dsp_surface* sf)
{
    const u32 base = t->format & 0x9fu;
    u32 bpp = 0, color = 0;
    switch (s->fmt) {
    /* mnc: A8B8G8R8 too (its other order of bytes is a matter of the view, eng_view_remap). Midnight
     * Club LA draws every dent and scratch of a car into such a target while it samples it. */
    case RSX_BE_FMT_R8G8B8A8:        if (base == 0x85u) { bpp = 4; color = sf->color_format == 16u ? 16u : 8u; } break;
    case RSX_BE_FMT_R16G16B16A16F:   if (base == 0x9au) { bpp = 8; color = 11; } break;
    case RSX_BE_FMT_R32G32B32A32F:   if (base == 0x9bu) { bpp = 16; color = 12; } break;
    case RSX_BE_FMT_R32F:            if (base == 0x9cu) { bpp = 4; color = 13; } break;
    default: break;
    }
    if (!bpp || sf->color_format != color || sf->raster_type != 1 ||
        !(t->format & 0x20u) || t->dimension != 2 ||
        t->cubemap || t->mipmaps > 1 || t->depth > 1 ||
        t->width != s->w || t->height != s->h) return 0;
    const u64 row = (u64)s->w * bpp;
    const u64 sp = s->pitch ? s->pitch : row;
    const u64 tp = t->pitch ? t->pitch : row;
    return row && sp >= row && tp == sp;
}

static u32 eng_color_feedback_failure(u32 unit, const eng_surface* s,
                                       const rsx_dsp_texture* t)
{
    static u32 logs;
    rsx_dsp_surface sf;
    rsx_dsp_get_surface(&g.rsx, &sf);
    if (PS3_LOG_FIRST(logs, 8))
        fprintf(stderr, "[rsx engine] rejected colour feedback unit %u: "
                "target %ux%u fmt%u pitch%u, texture %ux%u fmt%02X pitch%u "
                "dim%u levels%u cube%u color%u raster%u\n", unit, s->w, s->h, (u32)s->fmt,
                s->pitch, t->width, t->height, t->format, t->pitch,
                t->dimension, t->mipmaps, t->cubemap, sf.color_format, sf.raster_type);
    return ENG_INVALID;
}

/* PS3RECOMP_ENG_FEEDBACK_PER_PASS=1 (off by default): own-target samples in
 * one pass share a snapshot (eng_feedback_shared). Without it every such
 * sample takes its own. */
static int eng_feedback_per_pass(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_FEEDBACK_PER_PASS"); on = e && *e && atoi(e) != 0; }
    return on;
}

/* Note the colour target set and zeta a draw or clear goes to: a change from
 * the last one starts a new pass (g.pass_serial). The zeta is told apart by
 * its location and offset registers, which is all a clear has to hand without
 * creating the target; a change of the zeta's format alone does not start a
 * pass. */
static void eng_pass_note(const u32* targets, u32 n_targets)
{
    const rsx_dsp_surface* const sf = eng_surface_now();
    int same = g.pass_serial && g.pass_n == n_targets &&
               g.pass_zloc == sf->zeta_location && g.pass_zoff == sf->zeta_offset;
    for (u32 k = 0; same && k < n_targets; k++) same = g.pass_targets[k] == targets[k];
    if (same) return;
    /* mnc: a colour target in main memory is there because the PPU or an SPU reads
     * it, and nothing tells the engine when that read comes. So when a pass that
     * drew into one ends, its pixels go to guest memory at once. Midnight Club LA
     * draws a car's vinyls into a main-memory target that an SPU job then DXT-
     * compresses into the car's livery texture; left on the host, the job compressed
     * the heap's 0xCD fill and every car came out flat light grey.
     * PS3RECOMP_ENG_MAIN_RT_STORE=0: off. */
    {
        static int on = -1;
        static u32 logs = 0;
        if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_MAIN_RT_STORE"); on = !(e && *e && atoi(e) == 0); }
        /* Each store waits for the GPU to finish everything queued so far, which
         * serialises CPU and GPU for the rest of the frame. A small target
         * re-rendered every frame (the 1x1 above: a scene average the PPU reads for
         * exposure) is stored on every PS3RECOMP_ENG_MAIN_RT_EVERY-th frame only,
         * default 4: the value the PPU sees is then up to three frames old, as a
         * slowly adapting exposure tolerates. A target that is not re-rendered
         * every frame is still stored the first time its pass ends. */
        static int every = -1;
        if (every < 0) { const char* e = getenv("PS3RECOMP_ENG_MAIN_RT_EVERY"); every = e && atoi(e) > 0 ? atoi(e) : 4; }
        for (u32 k = 0; on && g.pass_serial && k < g.pass_n; k++) {
            const u32 slot = g.pass_targets[k];
            if (slot == ENG_INVALID || g.surfaces[slot].location != 1u || !g.surfaces[slot].guest_dirty)
                continue;
            eng_surface* ms = &g.surfaces[slot];
            const int small = ms->w * ms->h <= 64u * 64u;
            const int per_frame = ms->main_drawn_frame && ms->main_drawn_frame + 1u >= g.frames;
            ms->main_drawn_frame = g.frames;
            if (small && per_frame && eng_surface_to_guest_later(slot))
                continue;   /* no wait, so no need to skip frames */
            /* Not a target with 8-bit colour: a car's damage is drawn only while something hits it, and
             * after the last hit nothing would store it. */
            if (small && per_frame && ms->fmt != RSX_BE_FMT_R8G8B8A8 && (g.frames % (u32)every) != 0u)
                continue;   /* drawn last frame too: a per-frame target, throttled */
            const int ok = eng_surface_to_guest(slot);
            if (PS3_LOG_FIRST(logs, 16))
                fprintf(stderr, "[rsx engine] main-memory target 0x%08X %ux%u fmt %d pitch %u stored to guest memory%s (frame %u)\n",
                        g.surfaces[slot].offset, g.surfaces[slot].w, g.surfaces[slot].h,
                        (int)g.surfaces[slot].fmt, g.surfaces[slot].pitch, ok ? "" : " FAILED", g.frames);
        }
    }
    g.pass_serial++;
    g.pass_n = n_targets;
    memcpy(g.pass_targets, targets, n_targets * sizeof(u32));
    g.pass_zloc = sf->zeta_location;
    g.pass_zoff = sf->zeta_offset;
}

/* Whether surface `s`'s own-target copy may serve another sample. Only with
 * PS3RECOMP_ENG_FEEDBACK_PER_PASS=1; by default it never does.
 *
 * A host pass cannot sample a colour attachment it is writing (Metal), so a
 * draw that samples the target it draws into reads a copy of it, and the copy
 * used to be taken again for every such draw. A frame that draws a few
 * hundred sprites into a full-size scene target, with two fragment programs
 * sampling that target, then copies the whole target a few hundred times.
 *
 * Opted in, the copy is made once per pass and shared by every own-target
 * sample in it, so it shows the target as it was at the pass's first such
 * draw, not as the draws before it in the same pass left it. A new pass (the
 * colour set or zeta changed, or a frame was presented), a clear of the
 * target and a guest write into it each retire the copy. The copy is
 * released only when replaced or with its surface, never while a queued draw
 * could still name it: a backend retires a released handle only after the
 * draws recorded against it are encoded. */
static int eng_feedback_shared(const eng_surface* s)
{
    return eng_feedback_per_pass() && s->feedback && s->feedback_pass &&
           s->feedback_pass == g.pass_serial;
}

/* mnc: what a texture that reads colour surface `slot` samples: the whole target, or a
 * copy of its top-left corner when the texture is smaller than the target.
 *
 * eng_surface_get keeps a target when a smaller surface is set up at its address with the
 * same row pitch, because the small one is the top-left corner of the same memory. A
 * texture over the small surface has to stop at that corner too: its coordinates run from
 * 0 to 1 over its own size. Sampling the whole target instead squeezed everything into the
 * corner of the picture. Midnight Club LA draws its minimap and its expanded map into one
 * buffer (440x220 and 1280x430 samples), so after the map had been expanded once the
 * minimap was drawn small and off to the upper left.
 *
 * The copy is made again only after the target was written. Only a plain 2D linear texture
 * with the target's own pitch qualifies: any other names different bytes. */
static u32 eng_surface_corner(u32 slot, const rsx_dsp_texture* t)
{
    eng_surface* s = &g.surfaces[slot];
    if (!g.be->color_corner || !(t->format & RSX_TEX_FMT_LINEAR) || t->dimension != 2 || t->cubemap ||
        t->mipmaps > 1 || !s->pitch || t->pitch != s->pitch || !t->width || !t->height ||
        t->width > s->w || t->height > s->h || (t->width == s->w && t->height == s->h))
        return s->handle;
    const int same_size = s->corner && s->corner_w == t->width && s->corner_h == t->height;
    if (same_size && s->corner_valid && s->corner_serial == s->color_serial) return s->corner;
    if (s->corner && !same_size) {
        g.be->texture_release(g.be->user, s->corner);
        s->corner = 0;
    }
    s->corner_valid = 0;
    const u32 copy = g.be->color_corner(g.be->user, s->handle, t->width, t->height, s->corner);
    if (!copy) return s->handle;
    static u32 logs = 0;
    if (!same_size && PS3_LOG_FIRST(logs, 16))
        fprintf(stderr, "[rsx engine] texture %u:0x%08X %ux%u reads a corner of its %ux%u target\n",
                t->location, t->offset, t->width, t->height, s->w, s->h);
    s->corner = copy;
    s->corner_w = t->width;
    s->corner_h = t->height;
    s->corner_serial = s->color_serial;
    s->corner_valid = 1;
    return copy;
}

static u32 sink_bind_textures(const u32* target_slots, u32 n_targets,
                              u32 current_zslot, u32 tex_used,
                              u32 textures[RSX_BE_MAX_TEXTURES],
                              rsx_be_sampler_desc samplers[RSX_BE_MAX_TEXTURES])
{
    u32 mask = 0;
    u32 feedback[RSX_BE_MAX_COLOR_TARGETS] = {0};
    eng_pass_note(target_slots, n_targets);
    for (u32 u = 0; u < RSX_BE_MAX_TEXTURES; u++) {
        /* A unit left enabled by an earlier draw but not sampled by this
         * program is skipped: resolving it would cost a cache check, and an
         * aliased surface a store to guest memory, for nothing. */
        if (!((tex_used >> u) & 1u)) continue;   /* mnc: asked before the unit is looked at */
        /* mnc: a unit nobody has touched since it bound a texture from guest memory, whose bytes this
         * frame has checked already: the same again. That is most of them. */
        if (!(g.decoded_textures_valid & (1u << u))) eng_texture_decode(u);
        eng_unit_facts* const facts = &s_unit_facts[u];
        if (facts->bound && facts->targets_serial == s_targets_serial && facts->evictions == s_texture_evictions &&
            !g_rsx_unit_memo_off) {
            eng_texture* const e = &g.textures[facts->bound - 1u];
            if (e->handle && e->last_hash_frame == g.frames) {
                e->last_use_serial = ++g.texture_use_serial;
                mask |= 1u << u;
                samplers[u] = facts->sampler;
                textures[u] = e->handle;
                continue;
            }
        }
        rsx_dsp_texture t;
        eng_get_texture(u, &t);
        if (!t.enabled) continue;
        mask |= 1u << u;
        samplers[u] = facts->sampler;   /* mnc: decoded with the unit */

        int sampled = -1, own = 0, surface_at = -1;
        /* DXT data is never a render target's output: no surface colour
         * format is block-compressed, so whatever a compressed texture names
         * came from memory. Matching it against a target at the same offset
         * found the current colour target and dropped the draw as an
         * incompatible feedback read (a 16x16 DXT1 texture over a 1280x720
         * target in Resistance: Fall of Man). Neither colour nor depth
         * surfaces are looked up for it. */
        const u32 base_fmt = t.format & RSX_TEX_FMT_BASE_MASK & ~(u32)RSX_TEX_FMT_UNNORM;
        const int compressed = base_fmt == RSX_TEX_FMT_DXT1 ||
                               base_fmt == RSX_TEX_FMT_DXT23 ||
                               base_fmt == RSX_TEX_FMT_DXT45;
        const eng_targets* const there = eng_targets_at(t.location, t.offset);   /* mnc */
        for (u32 i = there->surface; i < g.n_surfaces && !compressed; i = ENG_INVALID) {
            if (!g.surfaces[i].handle || g.surfaces[i].location != t.location ||
                g.surfaces[i].offset != t.offset)
                continue;
            surface_at = (int)i;
            g.surfaces[i].last_use = g.frames;
            /* A current attachment requires an ordered immutable copy; it
             * cannot be sampled directly while the host pass writes it. */
            for (u32 k = 0; k < n_targets; k++) if (target_slots[k] == i) own = 1;
            if (own) break;
            sampled = (int)i;
            break;
        }
        /* The depth at this address, when it was written after any colour
         * there: a depth-only pass names its zeta as a colour target too. */
        int zsrc = -1;
        for (u32 i = eng_zdepth_to_read(there); i < g.n_zdepths && !compressed; i = ENG_INVALID) {
            const eng_zdepth* z = &g.zdepths[i];
            if (z->location != t.location || z->offset != t.offset || !z->depth_serial)
                continue;
            if (surface_at < 0 || z->depth_serial > g.surfaces[surface_at].color_serial) {
                zsrc = (int)i;
                g.zdepths[i].last_use = g.frames;
            }
            break;
        }
        if (zsrc >= 0) {
            /* DEPTH24_D8 keeps the backend's own snapshot when it has one;
             * anything else goes through guest memory. */
            if (base_fmt == RSX_TEX_FMT_DEPTH24_D8 && current_zslot != (u32)zsrc) {
                const u32 snap = eng_zdepth_snapshot((u32)zsrc, t.width, t.height);
                if (snap) { textures[u] = snap; continue; }
            }
            const u32 conv = eng_zdepth_as_color((u32)zsrc, &t);
            if (conv) { textures[u] = conv; continue; }
            if (eng_zdepth_to_guest((u32)zsrc)) {
                textures[u] = eng_texture_slot(t.location, t.offset, t.format,
                                               t.width, t.height, t.mipmaps, t.pitch,
                                               (int)t.cubemap, t.remap & 0xFFFFu,
                                       (t.dimension == 3 && !t.cubemap) ? t.depth : 1u);
                continue;
            }
        }
        if (own && zsrc < 0 && g.be->color_snapshot) {
            eng_surface* s = &g.surfaces[surface_at];
            rsx_dsp_surface sf;
            rsx_dsp_get_surface(&g.rsx, &sf);
            if (!eng_color_feedback_compatible(s, &t, &sf))
                return eng_color_feedback_failure(u, s, &t);
            u32 k = 0;
            while (k < n_targets && target_slots[k] != (u32)surface_at) k++;
            if (k == n_targets) return eng_color_feedback_failure(u, s, &t);
            if (!feedback[k] && eng_feedback_shared(s)) feedback[k] = s->feedback;
            if (!feedback[k]) {
                const u32 copy = g.be->color_snapshot(g.be->user, s->handle);
                if (!copy) return eng_color_feedback_failure(u, s, &t);
                if (s->feedback) g.be->texture_release(g.be->user, s->feedback);
                s->feedback = feedback[k] = copy;
                s->feedback_pass = g.pass_serial;
            }
            if (g.be->surface_view) {
                textures[u] = g.be->surface_view(g.be->user, feedback[k],
                                               eng_view_remap(s, t.remap & 0xffffu, t.format), t.format);
                if (!textures[u]) return eng_color_feedback_failure(u, s, &t);
            } else if ((t.remap & 0xffffu) == 0xaae4u) {
                textures[u] = feedback[k];
            } else {
                return eng_color_feedback_failure(u, s, &t);
            }
            continue;
        }
        if (sampled >= 0 && zsrc < 0 &&
            g.surfaces[sampled].fmt == RSX_BE_FMT_R8G8B8A8 &&
            eng_format_reinterprets_rgba8(base_fmt) &&
            eng_surface_to_guest((u32)sampled)) {
            textures[u] = eng_texture_slot(t.location, t.offset, t.format,
                                           t.width, t.height, t.mipmaps, t.pitch,
                                           (int)t.cubemap, t.remap & 0xFFFFu,
                                       (t.dimension == 3 && !t.cubemap) ? t.depth : 1u);
            continue;
        }
        if (sampled >= 0) {
            const u32 source = eng_surface_corner((u32)sampled, &t);   /* mnc */
            const u32 view = g.be->surface_view
                ? g.be->surface_view(g.be->user, source,
                                     eng_view_remap(&g.surfaces[sampled], t.remap & 0xFFFFu, t.format),
                                     t.format)
                : 0;
            textures[u] = view ? view : source;
            continue;
        }
        if (base_fmt == RSX_TEX_FMT_DEPTH24_D8) {
            for (u32 i = 0; i < g.n_zdepths; i++)
                if (g.zdepths[i].location == t.location &&
                    g.zdepths[i].offset == t.offset && current_zslot != i) {
                    g.zdepths[i].last_use = g.frames;
                    const u32 snap = eng_zdepth_snapshot(i, t.width, t.height);
                    if (snap) textures[u] = snap;
                    break;
                }
            if (textures[u]) continue;
        }
        textures[u] = eng_texture_slot(t.location, t.offset, t.format,
                                       t.width, t.height, t.mipmaps, t.pitch,
                                       (int)t.cubemap, t.remap & 0xFFFFu,
                                       (t.dimension == 3 && !t.cubemap) ? t.depth : 1u);
        /* mnc: nothing but the texture cache was asked for this address */
        facts->bound = textures[u] && (compressed || (there->surface == ENG_INVALID && eng_zdepth_to_read(there) == ENG_INVALID))
            ? s_texture_place : 0u;
        facts->targets_serial = s_targets_serial;
        facts->evictions = s_texture_evictions;
        if (facts->bound) eng_unit_bound(u);
    }
    return mask;
}

static u32 sink_bind_vertex_textures(
    u32 vtex_mask, u32 textures[RSX_BE_MAX_VERTEX_TEXTURES],
    rsx_be_sampler_desc samplers[RSX_BE_MAX_VERTEX_TEXTURES])
{
    u32 bound = 0;
    for (u32 u = 0; u < RSX_BE_MAX_VERTEX_TEXTURES; u++) {
        if (!((vtex_mask >> u) & 1u)) continue;
        rsx_dsp_vertex_texture vt;
        rsx_dsp_get_vertex_texture(&g.rsx, u, &vt);
        eng_decode_sampler(vt.filter, vt.wrap, vt.control0, &samplers[u]);
        samplers[u].border = eng_border_class(vt.format, vt.border_color);
        /* mnc: a vertex texture can name a render target the engine holds on the host
         * (no vertex-unit view of a surface exists here), so store that target to guest
         * memory first and the texture below reads what was drawn. Midnight Club LA's
         * car paint vertex shader reads a per-car map on unit 0 that sets how much of
         * the scrape layer shows; read stale, every car was covered in scrapes. */
        for (u32 i = eng_targets_at(vt.location, vt.offset)->surface; i < g.n_surfaces; i = ENG_INVALID) {
            eng_surface* s = &g.surfaces[i];
            if (!s->handle || s->location != vt.location || s->offset != vt.offset) continue;
            s->last_use = g.frames;
            if (s->guest_dirty) {
                static u32 logs = 0;
                const int ok = eng_surface_to_guest(i);
                if (PS3_LOG_FIRST(logs, 8))
                    fprintf(stderr, "[rsx engine] vertex texture %u:0x%08X fmt %02X %ux%u: target stored%s\n",
                            vt.location, vt.offset, vt.format & 0xFFu, vt.width, vt.height,
                            ok ? "" : " FAILED (format)");
            }
            break;
        }
        /* A vertex unit has no crossbar, so its remap is the identity. */
        textures[u] = eng_texture_slot(vt.location, vt.offset, vt.format,
                                       vt.width, vt.height, vt.mipmaps,
                                       vt.pitch, 0, 0xAAE4u, 1u);
        if (textures[u]) bound |= 1u << u;
    }
    return bound;
}

/* ---- per-pass capture (diagnostic) --------------------------------------- */

/* RSX_ENGINE_PASS_DUMP=<existing dir>: capture the draws pass by pass, from
 * the first draw RSX_ENGINE_PASS_DUMP_AFTER seconds after the engine's first
 * one or, without that, from the frame after the first presented frame of at
 * least RSX_ENGINE_PASS_DUMP_MINDRAWS guest draws (default 1).
 *
 * A pass is a run of draws and clears into one target set and zeta. When the
 * set changes, each colour target of the pass that ended is read back to
 * <dir>/passNNN_tK.ppm, its zeta to <dir>/passNNN_z.pgm (stretched from its
 * smallest to its largest value), and <dir>/passes.txt gets one line: the
 * targets, the zeta and its depth range, the draw and clear counts, each
 * clear's scissor, and the first draw's state and textures. Each texture
 * names the colour surface (S) and the depth target (Z) at its address with
 * the serial of their last write -- the newer one is what was sampled -- or G
 * for guest memory. Each presented surface goes to <dir>/presentNNN.ppm,
 * named after the pass count, and the capture runs on across presents until
 * RSX_ENGINE_PASS_DUMP_MAX passes (default 64). RSX_ENGINE_PASS_DUMP_DRAWS=1
 * also writes one line per draw to <dir>/draws.txt: its pipeline, colour
 * mask, blend, depth state and the textures it samples.
 *
 * The question it answers is which pass of a multi-pass frame first comes out
 * wrong. */
static struct {
    int state;              /* 0 unread, 1 waiting, 2 capturing, 3 done/off */
    const char* dir;
    u32 min_draws;
    u32 after_s;
    u32 max_passes;
    u32 first_pass;         /* mnc: number of the first pass of the capture under way */
    time_t start;
    /* mnc: RSX_ENGINE_PASS_DUMP_TRIGGER=<file>: start when that file appears (checked
     * once a second), so a capture can be taken at a moment a player picks */
    const char* trigger;
    time_t last_check;
    FILE* index;
    FILE* draws_log;        /* RSX_ENGINE_PASS_DUMP_DRAWS: one line a draw */
    u32 pass;
    int open;
    u32 n_targets, targets[RSX_BE_MAX_COLOR_TARGETS], zslot;
    u32 draws, clears;
    char first[2048];
} s_pd;

static int pd_open_index(void)
{
    char path[1024];
    snprintf(path, sizeof path, "%s/passes.txt", s_pd.dir);
    s_pd.index = fopen(path, s_pd.pass ? "a" : "w");
    s_pd.first_pass = s_pd.pass;
    if (!s_pd.index) { s_pd.state = 3; return 0; }
    if (getenv("RSX_ENGINE_PASS_DUMP_DRAWS")) {
        snprintf(path, sizeof path, "%s/draws.txt", s_pd.dir);
        s_pd.draws_log = fopen(path, s_pd.pass ? "a" : "w");
    }
    s_pd.state = 2;
    s_pd.open = 0;
    return 1;
}

static int pd_capturing(void)
{
    if (s_pd.state == 0) {
        s_pd.dir = getenv("RSX_ENGINE_PASS_DUMP");
        const char* m = getenv("RSX_ENGINE_PASS_DUMP_MINDRAWS");
        s_pd.min_draws = m ? (u32)strtoul(m, NULL, 0) : 1u;
        const char* a = getenv("RSX_ENGINE_PASS_DUMP_AFTER");
        s_pd.after_s = a ? (u32)strtoul(a, NULL, 0) : 0u;
        const char* x = getenv("RSX_ENGINE_PASS_DUMP_MAX");
        s_pd.max_passes = x ? (u32)strtoul(x, NULL, 0) : 64u;
        s_pd.start = time(NULL);
        s_pd.trigger = getenv("RSX_ENGINE_PASS_DUMP_TRIGGER");
        s_pd.state = (s_pd.dir && *s_pd.dir) ? 1 : 3;
    }
    if (s_pd.state == 1 && s_pd.trigger && *s_pd.trigger) {
        const time_t now = time(NULL);
        if (now == s_pd.last_check) return 0;
        s_pd.last_check = now;
        FILE* t = fopen(s_pd.trigger, "r");
        if (!t) return 0;
        fclose(t);
        if (pd_open_index())
            fprintf(s_pd.index, "from a draw of frame %u, on the trigger file\n", g.frames);
        return s_pd.state == 2;
    }
    if (s_pd.state == 1 && s_pd.after_s &&
        difftime(time(NULL), s_pd.start) >= (double)s_pd.after_s && pd_open_index())
        fprintf(s_pd.index, "from a draw of frame %u, %u s in\n", g.frames, s_pd.after_s);
    return s_pd.state == 2;
}

static float pd_half(u16 h)
{
    const u32 e = (h >> 10) & 0x1Fu, m = h & 0x3FFu;
    float v;
    if (e == 0)       v = (float)m / 16777216.0f;              /* m * 2^-24 */
    else if (e == 31) v = m ? 0.0f : 65504.0f;
    else {
        v = (1.0f + (float)m / 1024.0f);
        for (u32 i = e; i > 15; i--) v *= 2.0f;
        for (u32 i = e; i < 15; i++) v *= 0.5f;
    }
    return (h & 0x8000u) ? -v : v;
}

static u8 pd_unit(float v)
{
    if (!(v > 0.0f)) return 0;
    if (v >= 1.0f) return 255;
    return (u8)(v * 255.0f + 0.5f);
}

/* One colour surface to a binary PPM, alpha dropped, floats clamped to [0,1]. */
static void pd_write_surface(u32 slot, const char* path)
{
    const eng_surface* s = &g.surfaces[slot];
    u32 bpp;
    switch (s->fmt) {
    case RSX_BE_FMT_R8G8B8A8:      bpp = 4;  break;
    case RSX_BE_FMT_R16G16B16A16F: bpp = 8;  break;
    case RSX_BE_FMT_R32G32B32A32F: bpp = 16; break;
    case RSX_BE_FMT_R32F:          bpp = 4;  break;
    default: return;
    }
    if (!s->handle || !s->w || !s->h || !g.be->readback) return;
    u8* raw = (u8*)malloc((size_t)s->w * s->h * bpp);
    u8* rgb = (u8*)malloc((size_t)s->w * s->h * 3u);
    FILE* f = (raw && rgb) ? fopen(path, "wb") : NULL;
    if (f) {
        memset(raw, 0, (size_t)s->w * s->h * bpp);
        g.be->submit_and_wait(g.be->user, RSX_BE_FLUSH_GUEST_REFERENCE);
        g.be->readback(g.be->user, s->handle, 0, 0, s->w, s->h, raw, s->w * bpp);
        for (size_t i = 0; i < (size_t)s->w * s->h; i++) {
            const u8* p = raw + i * bpp;
            u8* o = rgb + i * 3u;
            if (s->fmt == RSX_BE_FMT_R8G8B8A8) {
                o[0] = p[0]; o[1] = p[1]; o[2] = p[2];
            } else if (s->fmt == RSX_BE_FMT_R16G16B16A16F) {
                for (u32 c = 0; c < 3; c++) {
                    u16 h; memcpy(&h, p + c * 2u, 2);
                    o[c] = pd_unit(pd_half(h));
                }
            } else if (s->fmt == RSX_BE_FMT_R32G32B32A32F) {
                for (u32 c = 0; c < 3; c++) {
                    float v; memcpy(&v, p + c * 4u, 4);
                    o[c] = pd_unit(v);
                }
            } else {
                float v; memcpy(&v, p, 4);
                o[0] = o[1] = o[2] = pd_unit(v);
            }
        }
        fprintf(f, "P6\n%u %u\n255\n", s->w, s->h);
        fwrite(rgb, 1, (size_t)s->w * s->h * 3u, f);
        fclose(f);
        /* mnc: an RGBA8 target's alpha too, as <name>_a.pgm beside the .ppm (masks and
         * blend factors often live only in alpha) */
        if (s->fmt == RSX_BE_FMT_R8G8B8A8) {
            char apath[1100];
            const size_t n = strlen(path);
            snprintf(apath, sizeof apath, "%.*s_a.pgm", (int)(n > 4 ? n - 4 : n), path);
            FILE* af = fopen(apath, "wb");
            if (af) {
                fprintf(af, "P5\n%u %u\n255\n", s->w, s->h);
                for (size_t i = 0; i < (size_t)s->w * s->h; i++)
                    fputc(raw[i * 4u + 3u], af);
                fclose(af);
            }
        }
    }
    free(raw);
    free(rgb);
}

/* A depth target to a greyscale PPM, stretched from its smallest to its
 * largest value so a shallow range still shows; the range goes to the index. */
static void pd_write_depth(u32 zslot, const char* path, float* lo_out, float* hi_out)
{
    const eng_zdepth* z = &g.zdepths[zslot];
    *lo_out = *hi_out = -1.0f;
    if (!g.be->depth_readback || !z->handle) return;
    const u32 w = z->used_w && z->used_w < z->w ? z->used_w : z->w;
    const u32 h = z->used_h && z->used_h < z->h ? z->used_h : z->h;
    float* d = (float*)malloc((size_t)w * h * sizeof(float));
    u8* px = (u8*)malloc((size_t)w * h);
    FILE* f = (d && px) ? fopen(path, "wb") : NULL;
    if (f) {
        g.be->submit_and_wait(g.be->user, RSX_BE_FLUSH_GUEST_REFERENCE);
        if (g.be->depth_readback(g.be->user, z->handle, 0, 0, w, h, d, w * 4u) == 0) {
            float lo = 1.0f, hi = 0.0f;
            for (size_t i = 0; i < (size_t)w * h; i++) {
                if (d[i] < lo) lo = d[i];
                if (d[i] > hi) hi = d[i];
            }
            const float span = hi > lo ? hi - lo : 1.0f;
            for (size_t i = 0; i < (size_t)w * h; i++)
                px[i] = (u8)((d[i] - lo) / span * 255.0f);
            fprintf(f, "P5\n%u %u\n255\n", w, h);
            fwrite(px, 1, (size_t)w * h, f);
            *lo_out = lo; *hi_out = hi;
        }
        fclose(f);
    }
    free(d);
    free(px);
}

static void pd_close_pass(void)
{
    if (!s_pd.open) return;
    char path[1024];
    fprintf(s_pd.index, "pass %03u: draws %u clears %u |", s_pd.pass, s_pd.draws,
            s_pd.clears);
    for (u32 k = 0; k < s_pd.n_targets; k++) {
        const eng_surface* s = &g.surfaces[s_pd.targets[k]];
        fprintf(s_pd.index, " %c 0x%08X fmt %d %ux%u p%u", 'A' + (int)k, s->offset,
                (int)s->fmt, s->w, s->h, s->pitch);
        snprintf(path, sizeof path, "%s/pass%03u_t%u.ppm", s_pd.dir, s_pd.pass, k);
        pd_write_surface(s_pd.targets[k], path);
    }
    if (s_pd.zslot != ENG_INVALID) {
        float lo, hi;
        snprintf(path, sizeof path, "%s/pass%03u_z.pgm", s_pd.dir, s_pd.pass);
        pd_write_depth(s_pd.zslot, path, &lo, &hi);
        const eng_zdepth* z = &g.zdepths[s_pd.zslot];
        fprintf(s_pd.index, " | zeta 0x%08X p%u depth %.9g..%.9g (%ux%u, written %ux%u)",
                z->offset, z->pitch, lo, hi, z->w, z->h, z->used_w, z->used_h);
    }
    fprintf(s_pd.index, " |%s\n", s_pd.first);
    fflush(s_pd.index);
    s_pd.pass++;
    s_pd.open = 0;
    if (s_pd.pass - s_pd.first_pass >= s_pd.max_passes) {
        fprintf(s_pd.index, "stopped after %u passes\n", s_pd.pass - s_pd.first_pass);
        fclose(s_pd.index);
        s_pd.index = NULL;
        if (s_pd.draws_log) { fclose(s_pd.draws_log); s_pd.draws_log = NULL; }
        s_pd.state = 3;
        fprintf(stderr, "[rsx engine] pass dump: passes %u to %u written to %s\n",
                s_pd.first_pass, s_pd.pass - 1u, s_pd.dir);
        /* mnc: with a trigger file, take it away and wait for the next one: a second
         * capture in the same run goes on counting passes, so it overwrites nothing. */
        if (s_pd.trigger && *s_pd.trigger && remove(s_pd.trigger) == 0) s_pd.state = 1;
    }
}

/* mnc: see rsx_draw_engine.h */
static rsx_polygon_slope_fn s_polygon_slope;
void rsx_draw_engine_set_polygon_slope(rsx_polygon_slope_fn fn) { s_polygon_slope = fn; }

/* PS3RECOMP_ENG_POLY_OFFSET=0: draw without the guest's polygon offset (the
 * behaviour before it was honoured). */
static int eng_poly_offset_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("PS3RECOMP_ENG_POLY_OFFSET");
        on = !(e && *e && atoi(e) == 0);
    }
    return on;
}

/* A draw (or, with rs NULL, a clear) into this target set: close the pass
 * when the set changed, and describe the first draw of a new one. */
static void pd_note(const u32* targets, u32 n_targets, u32 zslot,
                    const rsx_be_render_state* rs, u32 pipeline, u32 tex_mask)
{
    if (!pd_capturing()) return;
    int same = s_pd.open && s_pd.n_targets == n_targets && s_pd.zslot == zslot;
    for (u32 k = 0; same && k < n_targets; k++) same = s_pd.targets[k] == targets[k];
    if (!same) {
        pd_close_pass();
        s_pd.open = 1;
        s_pd.n_targets = n_targets;
        memcpy(s_pd.targets, targets, n_targets * sizeof(u32));
        s_pd.zslot = zslot;
        s_pd.draws = s_pd.clears = 0;
        s_pd.first[0] = 0;
    }
    if (!rs) {
        s_pd.clears++;
        const u32 h = rsx_dsp_reg(&g.rsx, M_SCISSOR_HORIZONTAL);
        const u32 v = rsx_dsp_reg(&g.rsx, M_SCISSOR_VERTICAL);
        const size_t n = strlen(s_pd.first);
        snprintf(s_pd.first + n, sizeof s_pd.first - n,
                 " [clear after %u draws, scissor %u,%u %ux%u]",
                 s_pd.draws, h & 0xFFFFu, v & 0xFFFFu, h >> 16, v >> 16);
        return;
    }
    if (s_pd.draws_log) {
        fprintf(s_pd.draws_log, "pass %03u draw %u: pipe %u cmask %08X blend %u %X/%X"
                " dt %u dw %u at %u |", s_pd.pass, s_pd.draws, pipeline, rs->color_mask,
                rs->blend_enable, rs->sf_rgb, rs->df_rgb, rs->depth_test, rs->depth_write,
                rs->alpha_test_enable);
        if (rsx_dsp_reg(&g.rsx, M_POLY_OFFSET_FILL) & 1u) {
            const u32 f = rsx_dsp_reg(&g.rsx, M_POLY_OFFSET_FACTOR);
            const u32 b = rsx_dsp_reg(&g.rsx, M_POLY_OFFSET_BIAS);
            float ff, fb;
            memcpy(&ff, &f, sizeof ff);
            memcpy(&fb, &b, sizeof fb);
            fprintf(s_pd.draws_log, " po %g/%g", ff, fb);
        }
        {
            /* mnc: surface clip, viewport rectangle and transform, scissor (raw registers,
             * x | w << 16), to see where a draw lands inside its target */
            float vt[2], vs[2];
            const u32 t0 = rsx_dsp_reg(&g.rsx, 0x0A20u), t1 = rsx_dsp_reg(&g.rsx, 0x0A24u);
            const u32 s0 = rsx_dsp_reg(&g.rsx, 0x0A30u), s1 = rsx_dsp_reg(&g.rsx, 0x0A34u);
            memcpy(&vt[0], &t0, 4); memcpy(&vt[1], &t1, 4);
            memcpy(&vs[0], &s0, 4); memcpy(&vs[1], &s1, 4);
            fprintf(s_pd.draws_log, " clip %08X/%08X vpr %08X/%08X vpt %g,%g vps %g,%g sc %08X/%08X",
                    rsx_dsp_reg(&g.rsx, 0x0200u), rsx_dsp_reg(&g.rsx, 0x0204u),
                    rsx_dsp_reg(&g.rsx, 0x0A00u), rsx_dsp_reg(&g.rsx, 0x0A04u),
                    vt[0], vt[1], vs[0], vs[1],
                    rsx_dsp_reg(&g.rsx, M_SCISSOR_HORIZONTAL), rsx_dsp_reg(&g.rsx, M_SCISSOR_VERTICAL));
        }
        for (u32 u = 0; u < RSX_BE_MAX_TEXTURES; u++) {
            if (!(tex_mask & (1u << u))) continue;
            rsx_dsp_texture t;
            eng_get_texture(u, &t);
            fprintf(s_pd.draws_log, " t%u %u:0x%08X f%02X %ux%u", u, t.location, t.offset,
                    t.format & 0xFFu, t.width, t.height);
            /* mnc: the wrap word and border colour too, to tell edge-sampling bugs apart */
            fprintf(s_pd.draws_log, " w%06X b%08X", t.wrap & 0xFFFFFFu, t.border_color);
            /* mnc: the crossbar and whether a host render target backs the unit (S)
             * or guest memory does (G), to tell channel-order bugs apart */
            u32 xb_unused = 0, y_unused = 0;
            const int host = eng_surface_at(t.location, t.offset, t.pitch, &xb_unused, &y_unused) != ENG_INVALID;
            fprintf(s_pd.draws_log, " r%04X%s", t.remap & 0xFFFFu, host ? "S" : "G");
        }
        /* mnc: RSX_ENGINE_PASS_DUMP_FPC=1 adds the fragment program's inline constants */
        static int fpc = -1;
        if (fpc < 0) fpc = getenv("RSX_ENGINE_PASS_DUMP_FPC") != NULL;
        if (fpc && g.fp_constants.count) {
            fprintf(s_pd.draws_log, " | fpc");
            for (u32 i = 0; i < g.fp_constants.count; i++) {
                float c[4];
                memcpy(c, g.fp_constants.values[i], sizeof c);
                fprintf(s_pd.draws_log, " [%.9g %.9g %.9g %.9g]", (double)c[0], (double)c[1], (double)c[2], (double)c[3]);
            }
        }
        fprintf(s_pd.draws_log, "\n");
    }
    if (s_pd.draws++) return;

    rsx_dsp_surface sf;
    rsx_dsp_viewport vp;
    rsx_dsp_get_surface(&g.rsx, &sf);
    rsx_dsp_get_viewport(&g.rsx, &vp);
    size_t at = strlen(s_pd.first);
    at += (size_t)snprintf(s_pd.first + at, sizeof s_pd.first - at,
        " rt_sel %u cfmt %u zfmt %u clip %ux%u | pipe %u dt %u dw %u df %u cmask %08X"
        " blend %u %X/%X stencil %u vpz %g+%g |",
        sf.color_target, sf.color_format, sf.depth_format, sf.clip_w, sf.clip_h,
        pipeline, rs->depth_test, rs->depth_write, rs->depth_func, rs->color_mask,
        rs->blend_enable, rs->sf_rgb, rs->df_rgb, rs->stencil_enable,
        vp.scale[2], vp.translate[2]);
    for (u32 u = 0; u < RSX_BE_MAX_TEXTURES && at < sizeof s_pd.first; u++) {
        if (!(tex_mask & (1u << u))) continue;
        rsx_dsp_texture t;
        eng_get_texture(u, &t);
        /* S<n> a colour surface, Z<n> a depth target, each with the serial
         * of its last write: the newer one is what the binding sampled. */
        char src[48] = "G";
        size_t sl = 0;
        for (u32 i = 0; i < g.n_surfaces; i++)
            if (g.surfaces[i].handle && g.surfaces[i].location == t.location &&
                g.surfaces[i].offset == t.offset) {
                sl = (size_t)snprintf(src, sizeof src, "S%u@%llu", i,
                                      (unsigned long long)g.surfaces[i].color_serial);
                break;
            }
        for (u32 i = 0; i < g.n_zdepths; i++)
            if (g.zdepths[i].location == t.location && g.zdepths[i].offset == t.offset) {
                snprintf(src + sl, sizeof src - sl, "%sZ%u@%llu", sl ? "," : "", i,
                         (unsigned long long)g.zdepths[i].depth_serial);
                break;
            }
        at += (size_t)snprintf(s_pd.first + at, sizeof s_pd.first - at,
            " t%u %u:0x%08X f%02X %ux%u p%u%s r%04X zf%u %s", u, t.location, t.offset,
            t.format & 0xFFu, t.width, t.height, t.pitch, t.cubemap ? " cube" : "",
            t.remap & 0xFFFFu, t.wrap >> 28, src);
    }
}

/* Called on every present: arm on the first frame heavy enough when no delay
 * was asked for, and while capturing, close the pass in progress and write
 * the presented surface. */
static void pd_present(u32 presented)
{
    if (s_pd.state == 0) pd_capturing();
    if (s_pd.state == 1 && !s_pd.after_s && !(s_pd.trigger && *s_pd.trigger)
        && g.guest_draws >= s_pd.min_draws) {   /* mnc: a trigger file waits instead */
        if (pd_open_index())
            fprintf(s_pd.index, "frame %u (after a frame of %u guest draws)\n",
                    g.frames + 1, g.guest_draws);
        return;
    }
    if (s_pd.state == 2) {
        char path[1024];
        pd_close_pass();
        if (s_pd.state != 2) return;               /* that pass was the last */
        snprintf(path, sizeof path, "%s/present%03u.ppm", s_pd.dir, s_pd.pass);
        pd_write_surface(presented, path);
        fprintf(s_pd.index, "present%03u: surface %u 0x%08X, %u guest draws\n",
                s_pd.pass, presented, g.surfaces[presented].offset, g.guest_draws);
        fflush(s_pd.index);
    }
}

/* The guest scissor intersected with a w x h target, as out[x, y, w, h] in
 * the target's sample grid. The nv40 reset is a full 4096x4096 window and a
 * never-written register reads 0 here, which is no scissor: only a real game
 * scissor narrows anything (the scissor intersection in rsx_live_draw.c's
 * sink_end_impl). A register the game WROTE with a zero width or height is a
 * different thing, an empty scissor, and comes back as a zero-sized rectangle:
 * the draw is dropped (sink_end) and a clear does nothing. A game's empty
 * gauge fill (a long quad cut down to the gauge's value) is exactly that, and
 * drawn unclipped it ran to the edge of the screen. The D3D12 path takes the
 * scissor as written when either register was; here only a register written
 * with a zero dimension makes it empty, so a title that writes one register
 * and never the other keeps drawing as before. */
static void eng_scissor_rect(const rsx_dsp_surface* sf, u32 w, u32 h, u32 out[4])
{
    u32 sx = 0, sy = 0, sw = w, sh = h;
    const u32 hr = rsx_dsp_reg(&g.rsx, M_SCISSOR_HORIZONTAL);
    const u32 vr = rsx_dsp_reg(&g.rsx, M_SCISSOR_VERTICAL);
    /* The scissor is in pixels: scale it to the sample grid. */
    const u32 gx = (hr & 0xFFFFu) * sf->aa_sx, gw = (hr >> 16) * sf->aa_sx;
    const u32 gy = (vr & 0xFFFFu) * sf->aa_sy, gh = (vr >> 16) * sf->aa_sy;
    const int written_empty =
        (gw == 0 && g.rsx.seen[M_SCISSOR_HORIZONTAL >> 2]) ||
        (gh == 0 && g.rsx.seen[M_SCISSOR_VERTICAL >> 2]);
    if (written_empty) {
        sw = sh = 0;
    } else if (gw > 0 && gh > 0) {
        u32 right = sx + sw, bottom = sy + sh;
        if (gx > sx) sx = gx;
        if (gy > sy) sy = gy;
        if (gx + gw < right)  right = gx + gw;
        if (gy + gh < bottom) bottom = gy + gh;
        sw = right > sx ? right - sx : 0;
        sh = bottom > sy ? bottom - sy : 0;
    }
    out[0] = sx; out[1] = sy; out[2] = sw; out[3] = sh;
}

/* mnc: eng_scissor_rect for a draw, shifted by the clip origin and kept inside the
 * tw x th target. Without an origin it is eng_scissor_rect unchanged. */
static void eng_draw_scissor(const rsx_dsp_surface* sf, u32 tw, u32 th, u32 out[4])
{
    if (!sf->clip_x && !sf->clip_y) { eng_scissor_rect(sf, tw, th, out); return; }
    const u32 cw = sf->clip_w ? sf->clip_w : (tw > sf->clip_x ? tw - sf->clip_x : 0u);
    const u32 ch = sf->clip_h ? sf->clip_h : (th > sf->clip_y ? th - sf->clip_y : 0u);
    eng_scissor_rect(sf, cw, ch, out);
    out[0] += sf->clip_x;
    out[1] += sf->clip_y;
    if (out[0] >= tw || out[1] >= th) { out[0] = out[1] = out[2] = out[3] = 0; return; }
    if (out[0] + out[2] > tw) out[2] = tw - out[0];
    if (out[1] + out[3] > th) out[3] = th - out[1];
}

/* What a CLEAR_SURFACE may write in a w x h target: the surface clip from
 * the origin, then the scissor, as for a draw. Returns 0 when nothing is
 * left, 1 for the whole target, 2 for part of it (out[] the rectangle).
 *
 * Resistance: Fall of Man's co-op split screen renders both views into one
 * 2x1 antialiased 1280x720 scene target: the scissor on the left half (0,0
 * 640x720), a colour and depth clear and player 1's view, then the scissor
 * on the right half (640,0 640x720), a clear and player 2's view. Cleared
 * whole, the second clear wiped player 1's view, and only the HUD, drawn
 * later into the display buffer, was left on that side. */
static int eng_clear_rect(const rsx_dsp_surface* sf, u32 w, u32 h, u32 out[4])
{
    const u32 cw = sf->clip_w && sf->clip_w < w ? sf->clip_w : w;
    const u32 ch = sf->clip_h && sf->clip_h < h ? sf->clip_h : h;
    eng_scissor_rect(sf, cw, ch, out);
    if (!out[2] || !out[3]) return 0;
    /* mnc: a clear under a clip origin is a partial clear at that origin */
    if (sf->clip_x || sf->clip_y) {
        eng_draw_scissor(sf, w, h, out);
        if (!out[2] || !out[3]) return 0;
        static int on_o = -1;
        if (on_o < 0) { const char* e = getenv("PS3RECOMP_ENG_RECT_CLEAR"); on_o = !(e && *e && atoi(e) == 0); }
        return on_o ? 2 : 1;
    }
    /* Only a scissor narrower than the clip makes a clear partial. A clip
     * smaller than the target alone (a 1280x720 composite pass clearing the
     * 2560x720 zeta of a 2x1 antialiased scene, every frame) stays a whole
     * clear as before: as a partial one it cost every frame a pass of its
     * own, and Resistance's campaign fell from ~30 fps to ~1. */
    const int whole = out[0] == 0 && out[1] == 0 && out[2] >= cw && out[3] >= ch;
    if (whole) { out[0] = out[1] = 0; out[2] = w; out[3] = h; return 1; }
    /* PS3RECOMP_ENG_RECT_CLEAR=0: every clear whole, as before. */
    static int on = -1;
    if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_RECT_CLEAR"); on = !(e && *e && atoi(e) == 0); }
    if (!on) { out[0] = out[1] = 0; out[2] = w; out[3] = h; return 1; }
    return 2;
}

static void eng_log_rect_clear(const char* what, const u32 rc[4], u32 w, u32 h)
{
    static u32 logs = 0;
    if (PS3_LOG_FIRST(logs, 8))
        fprintf(stderr, "[rsx engine] %s clear limited to %u,%u %ux%u of a %ux%u target\n",
                what, rc[0], rc[1], rc[2], rc[3], w, h);
}

/* The vp_pointsize row for the draw being recorded; see rsx_vp_decompiler.h. */
static void eng_point_row(float row[RSX_VP_POINT_SIZE_ROW_FLOATS])
{
    const u32 bits = rsx_dsp_reg(&g.rsx, M_POINT_SIZE);
    float size;
    memcpy(&size, &bits, sizeof size);
    row[0] = size;
    row[1] = (rsx_dsp_reg(&g.rsx, M_VERTEX_OUTPUT_MASK) & RSX_VP_OUTPUT_MASK_POINT_SIZE) ? 1.0f : 0.0f;
    row[2] = RSX_VP_POINT_SIZE_MAX;
    row[3] = 0.0f;
}

/* mnc: PS3RECOMP_ENG_DROP_STATS=1 (diagnostic, off by default): count why
 * sink_end draws nothing, by reason, and print the counts every two seconds.
 * Added while chasing Midnight Club LA's missing world geometry: it tells
 * draws the engine drops apart from draws that never reach the FIFO. */
enum {
    ENG_DROP_NOPACKETS, ENG_DROP_MIXED, ENG_DROP_TOPOLOGY, ENG_DROP_NOTARGET,
    ENG_DROP_SCISSOR, ENG_DROP_FETCH, ENG_DROP_REBUILD, ENG_DROP_NODRAW,
    ENG_DROP_PIPELINE, ENG_DROP_DEBUGFP, ENG_DROP_TEXTURE, ENG_DROP_INDICES,
    ENG_DROP_DRAWN, ENG_DROP_COUNT
};
static void eng_drop_note(u32 reason)
{
    static int on = -1;
    static unsigned long long counts[ENG_DROP_COUNT], t0;
    static const char* const names[ENG_DROP_COUNT] = {
        "nopackets", "mixed", "topology", "notarget", "scissor", "fetch",
        "rebuild", "nodraw", "pipeline", "debugfp", "texture", "indices", "DRAWN"
    };
    if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_DROP_STATS"); on = e && *e && atoi(e) != 0; }
    if (!on || reason >= ENG_DROP_COUNT) return;
    counts[reason]++;
    const unsigned long long now = eng_churn_now_ns();
    if (!t0) t0 = now;
    if (now - t0 < 2000000000ull) return;
    fprintf(stderr, "[eng drops] frame %u:", g.frames);
    for (u32 i = 0; i < ENG_DROP_COUNT; i++)
        if (counts[i]) fprintf(stderr, " %s=%llu", names[i], counts[i]);
    fprintf(stderr, "\n");
    memset(counts, 0, sizeof counts);
    t0 = now;
}

/* mnc: the geometry half of a draw: its vertices and indices, read out of guest memory, decoded,
 * and put where the GPU reads them when the backend can say where (rsx_draw_backend.vertex_space).
 * It depends only on the registers and on dc. */
typedef struct eng_geometry {
    /* in */
    rsx_vertex_layout_plan layout;
    u32 prim;
    int rebuild;                     /* drawn as a triangle list of our own (eng_topology_rebuild) */
    int have_space;
    rsx_be_vertex_space space;       /* where the backend will want them, when have_space */
    /* out */
    u32 drop;                        /* ENG_DROP_*: why nothing is drawn, or ENG_DROP_COUNT */
    const void* vertices;
    const u32* indices;              /* NULL: not indexed */
    u32 vertex_count, index_count;
} eng_geometry;
static eng_geometry s_geometry;

/* mnc: nonzero = no draw takes the short way (eng_geometry_direct) and none is written to the
 * GPU's memory ahead of the backend's draw: the in-run comparison SPURS_AB=direct */
volatile int g_rsx_draw_direct_off;
/* mnc: a measuring aid (SPURS_AB=slow in libs/spurs/cellSpurs.c): every draw takes this many
 * time-stamp counter cycles longer. */
volatile unsigned int g_rsx_draw_slow;
volatile unsigned int g_rsx_draw_later_slow;   /* the same for the thread that reads vertices */

/* mnc: the lowest and highest of `count` big-endian indices of `size` bytes (2 or 4), folded into
 * *lowest and *highest */
static void eng_index_range(const u8* run, u32 count, u32 size, u32* lowest, u32* highest)
{
    u32 lo = *lowest, hi = *highest, i = 0;
    if (size == 2u) {
#if defined(__AVX2__)
        if (count >= 16u) {
            const __m256i swap = _mm256_setr_epi8(1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14,
                                                  1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14);
            __m256i least = _mm256_set1_epi16(-1), most = _mm256_setzero_si256();
            /* the last step overlaps the one before it: nothing is left over */
            for (;; i += 16u) {
                if (i + 16u > count) i = count - 16u;
                const __m256i ids = _mm256_shuffle_epi8(
                    _mm256_loadu_si256((const __m256i*)(run + 2u * (size_t)i)), swap);
                least = _mm256_min_epu16(least, ids);
                most = _mm256_max_epu16(most, ids);
                if (i + 16u == count) break;
            }
            u16 a[16], b[16];
            _mm256_storeu_si256((__m256i*)a, least);
            _mm256_storeu_si256((__m256i*)b, most);
            for (u32 k = 0; k < 16u; k++) {
                if (a[k] < lo) lo = a[k];
                if (b[k] > hi) hi = b[k];
            }
            i = count;
        }
#endif
        for (; i < count; i++) {
            const u32 id = (u32)((run[2u * i] << 8) | run[2u * i + 1u]);
            if (id < lo) lo = id;
            if (id > hi) hi = id;
        }
    } else {
        for (; i < count; i++) {
            const u8* p = run + (size_t)i * 4u;
            const u32 id = ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
            if (id < lo) lo = id;
            if (id > hi) hi = id;
        }
    }
    *lowest = lo;
    *highest = hi;
}

/* mnc: `count` big-endian indices of `size` bytes, each less `lowest`, as host indices */
static void eng_index_write(u32* out, const u8* run, u32 count, u32 size, u32 lowest)
{
    u32 i = 0;
    if (size == 2u) {
#if defined(__AVX2__)
        const __m128i swap = _mm_setr_epi8(1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14);
        const __m256i less = _mm256_set1_epi32((int)lowest);
        for (; i + 8u <= count; i += 8u) {
            const __m128i ids = _mm_shuffle_epi8(
                _mm_loadu_si128((const __m128i*)(run + 2u * (size_t)i)), swap);
            _mm256_storeu_si256((__m256i*)(out + i), _mm256_sub_epi32(_mm256_cvtepu16_epi32(ids), less));
        }
#endif
        for (; i < count; i++)
            out[i] = (u32)((run[2u * i] << 8) | run[2u * i + 1u]) - lowest;
    } else {
        for (; i < count; i++) {
            const u8* p = run + (size_t)i * 4u;
            out[i] = (((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3]) - lowest;
        }
    }
}

/* mnc: the short way for the draw nearly every mesh is: a triangle list with an index array and
 * no restart, whose references outnumber the vertices of the id range they span. Its outcome
 * is known in advance (rsx_vertex_remap_build, the second run case): the whole range,
 * lowest to highest, is the draw's vertices, and a reference's index is its id less the
 * lowest. So the index array is read twice, once for its range and once to write the host's
 * indices where the GPU reads them, and none of the lists between (references, occurrences,
 * indices) is made. In Midnight Club LA three draws in four are of this kind, 400 references
 * each, and those lists were a tenth of the RSX thread.
 * Returns 1 when it has done the draw's geometry; 0, with nothing changed, for any other draw. */
static int eng_geometry_direct(eng_geometry* geo)
{
    if (!geo->rebuild || geo->prim != RSX_PRIMITIVE_TRIANGLES || !dc.n_idx || dc.n_arr ||
        dc.n_immediate || dc.inl || g_rsx_draw_direct_off) return 0;
    rsx_dsp_index_array ia;
    rsx_dsp_get_index_array(&g.rsx, &ia);
    const u32 size = ia.is_u32 ? 4u : 2u;
    const u32 location = ia.location ? RSX_LOCATION_MAIN : RSX_LOCATION_LOCAL;   /* see dc_fetch */

    /* A draw longer than 256 indices comes as several batches, each going on where the last
     * one ended: one piece of the array. */
    const u32 first = dc.idx[0].first;
    u32 count = dc.idx[0].count;
    for (u32 b = 1; b < dc.n_idx; b++) {
        if (dc.idx[b].first != first + count) return 0;
        count += dc.idx[b].count;
    }
    const u64 start = (u64)ia.offset + (u64)first * size;
    const u64 bytes = (u64)count * size;
    if (count < 3u || start + bytes > 0xFFFFFFFFull) return 0;
    const u8* run = eng_guest_ptr(NULL, location, (u32)start, (u32)bytes);
    if (!run || eng_tiled(location, (u32)start, (u32)bytes)) return 0;

    u32 lowest = 0xFFFFFFFFu, highest = 0;
    eng_index_range(run, count, size, &lowest, &highest);
    const u32 span = highest - lowest;
    if (span >= count - 1u) return 0;
    /* An index equal to the restart index would be a cut. One in the range may or may not be there. */
    if (rsx_dsp_restart_index_enabled(&g.rsx, ia.is_u32)) {
        const u32 restart = rsx_dsp_restart_index(&g.rsx);
        if (restart >= lowest && restart <= highest) return 0;
    }
    const u32 vertices = span + 1u, indices = count - count % 3u;
    const u64 vertex_bytes = (u64)vertices * geo->layout.stride;
    if (!dc_reserve_refs(vertices) || !dc_reserve_verts(vertex_bytes)) return 0;
    const int in_place = geo->have_space && vertex_bytes <= geo->space.vertex_bytes &&
                         (u64)indices * sizeof(u32) <= geo->space.index_bytes;
    if (!in_place && !dc_reserve_indices(indices)) return 0;

    /* the vertices, as dc_fetch reads a run */
    const u32 base_index = rsx_dsp_vertex_data_base_index(&g.rsx);
    for (u32 v = 0; v < vertices; v++) {
        dc.refs[v].vertex_id = lowest + v;
        dc.refs[v].base_index = base_index;
    }
    rsx_vertex_fetch_plan_init(&dc.fetch_plan, &g.rsx, &geo->layout, eng_fetch_ptr, NULL);
    rsx_vertex_fetch_plan_prepare_run(&dc.fetch_plan, dc.refs, vertices);
    if (!rsx_vertex_fetch_many_run(&dc.fetch_plan, dc.refs, vertices,
                                   geo->layout.stride ? dc.verts : NULL)) {
        geo->drop = ENG_DROP_FETCH;
        return 1;
    }
    geo->vertices = dc.verts;
    geo->indices = g.indices;
    if (in_place) {
        /* Decoded in ordinary memory and copied in one go: the GPU's is write-combined, and
         * the decoder writes one attribute of every vertex at a time. */
        memcpy(geo->space.vertices, dc.verts, (size_t)vertex_bytes);
        geo->vertices = geo->space.vertices;
        geo->indices = geo->space.indices;
    }
    eng_index_write(in_place ? geo->space.indices : g.indices, run, indices, size, lowest);
    geo->vertex_count = vertices;
    geo->index_count = indices;
    return 1;
}

/* ---- mnc: a draw whose vertices are read later ------------------------------
 *
 * PS3RECOMP_ENG_DRAW_HELPER=1: the host draw is recorded with a place in the vertex and index
 * rings (rsx_draw_backend.draw_later), and a second thread fills that place in, several draws
 * behind (rsx_draw_queue.h). Off by default: the thread keeps a core busy.
 *
 * This is for a draw whose sizes are known before its vertices are looked at: one piece of an
 * index array without a restart index, or of the vertex arrays. How many indices it makes
 * follows from the primitive and the number of references, and it has no more vertices than
 * references. In Midnight Club LA that is all but a few. Every other draw is read on the spot.
 *
 * What the draw reads is settled when it is queued, except the vertices themselves: the plan has
 * the attribute registers' values, and the index array its address. The guest leaves the memory
 * alone until GET or a label tells it that the RSX is past the draw, and those writes wait their
 * turn in the same queue (rsx_draw_engine_write_in_turn). */
#define ENG_LATER_MAX_REFS  65535u
#define ENG_LATER_MAX_BYTES (8u << 20)   /* of vertices, for one draw */
#define ENG_LATER_FP_BYTES  2048u        /* of fragment constants, for a draw that is recorded later */

/* What a draw binds before it draws, in the backend's terms (rsx_draw_backend's bind_* and set_*
 * say what each is). Filled in by sink_end, bound by eng_draw_state_bind on whichever thread
 * records the draw. */
typedef struct eng_draw_state {
    u32 targets[RSX_BE_MAX_COLOR_TARGETS], n_targets, depth;
    u32 pipeline;
    rsx_topology topology;
    const u8* vs;                    /* ENG_VP_CB_BYTES of vertex constants */
    const u8* fp;                    /* fp_bytes of fragment constants */
    u32 fp_bytes;
    u32 n_vs_runs;                   /* the rows of vs that count, ENG_VS_WHOLE: all */
    rsx_be_constant_run vs_runs[RSX_BE_MAX_CONSTANT_RUNS];
    u32 textures[RSX_BE_MAX_TEXTURES], tex_mask;
    u32 vtextures[RSX_BE_MAX_VERTEX_TEXTURES], vtex_mask;
    rsx_be_sampler_desc samplers[RSX_BE_MAX_TEXTURES];
    rsx_be_sampler_desc vsamplers[RSX_BE_MAX_VERTEX_TEXTURES];
    float viewport[4];               /* x, y, width, height */
    u32 scissor[4];                  /* the same */
    u32 stencil_ref;
    float depth_bounds[2];           /* min, max */
    float blend[4];                  /* r, g, b, a */
    float bias_slope, bias_units;
    u32 bias_depth_bits;
} eng_draw_state;
#define ENG_VS_WHOLE 0xFFFFFFFFu

/* A clear in turn with the recorded draws: rsx_draw_backend's clear_* and their parameters. */
typedef struct eng_clear {
    enum { ENG_CLEAR_COLOR, ENG_CLEAR_COLOR_RECT, ENG_CLEAR_DEPTH, ENG_CLEAR_DEPTH_RECT } kind;
    u32 target, flags;
    float rgba[4], depth;
    u8 stencil;
    u32 rect[4];                     /* x, y, width, height */
} eng_clear;

/* mnc: how a mesh from the mesh buffer moves in one draw (see "meshes that stay in GPU memory"). mirror and
 * skin NULL: not at all. */
typedef struct eng_mesh_motion {
    const struct eng_mesh_mirror* mirror;   /* its vertices are mirrored at level */
    float level;
    const struct eng_mesh_skin* skin;       /* they are moved by bones */
    const rsx_mesh_bone* bones;
} eng_mesh_motion;

typedef struct eng_later {
    rsx_vertex_fetch_plan plan;      /* the attributes, as the registers had them */
    const u8* run;                   /* the index array: count big-endian indices of size bytes, or */
    u32 first;                       /* run NULL: elements first, first + 1, ... of the vertex arrays */
    u32 count, size;
    u32 base_index;
    u32 prim;
    int rebuild;                     /* drawn as a triangle list of our own (eng_topology_rebuild) */
    u32 stride;                      /* bytes of a host vertex */
    u32 max_vertices, index_count;   /* the room asked for; no indices: the vertices in order */
    rsx_be_vertex_space space;       /* where they go */
    /* PS3RECOMP_ENG_DRAW_HELPER=2, else record = 0: the draw is not recorded yet, and this is what
     * it is recorded with */
    int record;
    int ready;                       /* the vertices were read on the RSX thread and are in own */
    u8* own;                         /* the slot's own memory for them; it stays with the slot */
    size_t own_bytes;
    int is_mesh;                     /* drawn from the mesh buffer: mesh, and nothing of the above */
    rsx_be_mesh mesh;
    eng_mesh_motion motion;          /* how its vertices move in this draw */
    int clear_first;                 /* the draw is the first into its zeta: clear.. before it */
    eng_clear clear;                 /* that, or for eng_clear_run, which uses nothing else */
    eng_draw_state state;
    _Alignas(16) u8 vs[ENG_VP_CB_BYTES];
    u8 fp[ENG_LATER_FP_BYTES];
} eng_later;
_Static_assert(sizeof(eng_later) <= RSX_QUEUE_WORK_BYTES, "a draw's work must fit its slot");

/* in-run comparison SPURS_AB=dhelp (libs/spurs/cellSpurs.c): nonzero = no draw is queued */
volatile int g_rsx_draw_helper_off;

/* in-run comparison SPURS_AB=drec: nonzero = draws are recorded on the RSX thread again */
volatile int g_rsx_draw_record_off;

/* ---- mnc: draws recorded on the queue's thread ------------------------------
 *
 * PS3RECOMP_ENG_DRAW_HELPER=2: the second thread binds a draw's state and records it, and leaves the
 * reading of its vertices to a third one behind it (rsx_queue_fill). Building the host's command
 * buffer is about a third of the RSX thread's work in a crowded street of Midnight Club LA, and there
 * that thread is what the frame waits for.
 *
 * Only one thread at a time may be inside the backend. So g.be is then not the backend but a
 * table of functions that first wait until every draw handed over has been recorded and then
 * call it (eng_guard_*): targets, copies, presents, all of them seldom next to draws. The draws
 * themselves, and what may run beside them (surface_view_known, texture_create_beside,
 * texture_upload_beside), go to s_backend directly. */
static const rsx_draw_backend* s_backend;   /* the real one, while g.be is the guard table */

static int eng_later_stats_on(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_DRAW_HELPER_STATS"); on = e && *e == '1'; }
    return on;
}

static const rsx_draw_backend* eng_backend(void) { return s_backend ? s_backend : g.be; }

/* Wait for the draws handed over, for the backend function `name`. PS3RECOMP_ENG_DRAW_HELPER_STATS=1
 * says every so often which functions had to wait. */
static void eng_guard_wait(const char* name)
{
    static struct { const char* name; u32 waits; } seen[40];
    static u32 total;
    const unsigned long long from = eng_texload_now();
    const int waited = rsx_queue_finish_marked();
    s_texload.wait_ns += eng_texload_now() - from;
    if (!waited) return;
    s_texload.waits++;
    if (!eng_later_stats_on()) return;
    for (u32 i = 0; i < sizeof seen / sizeof seen[0]; i++) {
        if (!seen[i].name) seen[i].name = name;
        if (seen[i].name != name) continue;
        seen[i].waits++;
        break;
    }
    if (++total < 100000u) return;
    total = 0;
    fprintf(stderr, "[rsx engine] waits for recorded draws, of 100000:");
    for (u32 i = 0; i < sizeof seen / sizeof seen[0] && seen[i].name; i++) {
        fprintf(stderr, " %s %u", seen[i].name, seen[i].waits);
        seen[i].waits = 0;
    }
    fprintf(stderr, "\n");
}

static void eng_clear_post(void* user, const eng_clear* c);

/* name, its parameters after user, and their names again */
#define ENG_GUARD(result, name, parameters, arguments) \
    static result eng_guard_##name parameters { eng_guard_wait(#name); return s_backend->name arguments; }
#define ENG_GUARD_VOID(name, parameters, arguments) \
    static void eng_guard_##name parameters { eng_guard_wait(#name); s_backend->name arguments; }

ENG_GUARD_VOID(shutdown, (void* user), (user))
ENG_GUARD_VOID(submit_and_wait, (void* user, u32 reason), (user, reason))
/* A new scene brings a thousand new textures in one frame, so these two only wait when they must. */
static u32 eng_guard_texture_create(void* user, rsx_be_format fmt, u32 w, u32 h, u32 mips, u32 faces, u32 remap, u32 rsx_fmt)
{
    const u32 made = s_backend->texture_create_beside
        ? s_backend->texture_create_beside(user, fmt, w, h, mips, faces, remap, rsx_fmt) : 0;
    if (made) return made;
    eng_guard_wait("texture_create");
    return s_backend->texture_create(user, fmt, w, h, mips, faces, remap, rsx_fmt);
}
static void eng_guard_texture_upload(void* user, u32 texture, u32 face, u32 mip, u32 w, u32 h, const void* src,
                                     u32 row_bytes, u32 rows)
{
    if (s_backend->texture_upload_beside &&
        s_backend->texture_upload_beside(user, texture, face, mip, w, h, src, row_bytes, rows)) return;
    eng_guard_wait("texture_upload");
    s_backend->texture_upload(user, texture, face, mip, w, h, src, row_bytes, rows);
}
ENG_GUARD_VOID(texture_release, (void* user, u32 texture), (user, texture))
ENG_GUARD(u32, color_target_create, (void* user, rsx_be_format fmt, u32 w, u32 h, const void* seed, u32 seed_row_bytes),
          (user, fmt, w, h, seed, seed_row_bytes))
ENG_GUARD_VOID(color_target_release, (void* user, u32 surface), (user, surface))
ENG_GUARD_VOID(color_target_write, (void* user, u32 surface, u32 x, u32 y, u32 w, u32 h, const void* rows, u32 row_bytes),
               (user, surface, x, y, w, h, rows, row_bytes))
static u32 eng_guard_surface_view(void* user, u32 surface, u32 remap, u32 rsx_format)
{
    const u32 known = s_backend->surface_view_known ? s_backend->surface_view_known(user, surface, remap, rsx_format) : 0;
    if (known) return known;
    eng_guard_wait("surface_view");
    return s_backend->surface_view(user, surface, remap, rsx_format);
}
ENG_GUARD(u32, depth_target_create, (void* user, u32 w, u32 h), (user, w, h))
ENG_GUARD_VOID(depth_target_release, (void* user, u32 depth), (user, depth))
ENG_GUARD(u32, depth_snapshot, (void* user, u32 depth, u32 w, u32 h), (user, depth, w, h))
ENG_GUARD(u32, depth_view, (void* user, u32 depth, u32 w, u32 h), (user, depth, w, h))
ENG_GUARD(u32, pipeline_create, (void* user, const char* vs_hlsl, const char* ps_hlsl, const rsx_be_render_state* rs,
                                 const rsx_vertex_layout_plan* layout, u32 vertex_stride, rsx_be_format rt_fmt, u32 rt_count),
          (user, vs_hlsl, ps_hlsl, rs, layout, vertex_stride, rt_fmt, rt_count))
ENG_GUARD_VOID(pipeline_release, (void* user, u32 pipeline), (user, pipeline))
ENG_GUARD_VOID(pipeline_prepare, (void* user, u32 pipeline, rsx_topology topology), (user, pipeline, topology))
ENG_GUARD(int, vertex_space, (void* user, rsx_be_vertex_space* out), (user, out))
/* Clears come once or more per pass, so the RSX thread does not wait for them either: they are
 * handed over in turn (eng_clear_post, below). */
static void eng_guard_clear_color(void* user, u32 surface, const float rgba[4])
{
    const eng_clear c = { .kind = ENG_CLEAR_COLOR, .target = surface, .rgba = { rgba[0], rgba[1], rgba[2], rgba[3] } };
    eng_clear_post(user, &c);
}
static void eng_guard_clear_depth_stencil(void* user, u32 depth, u32 flags, float depth_value, u8 stencil)
{
    const eng_clear c = { .kind = ENG_CLEAR_DEPTH, .target = depth, .flags = flags, .depth = depth_value, .stencil = stencil };
    eng_clear_post(user, &c);
}
ENG_GUARD_VOID(present, (void* user, u32 surface), (user, surface))
ENG_GUARD_VOID(readback, (void* user, u32 surface, u32 x, u32 y, u32 w, u32 h, void* out, u32 out_pitch),
               (user, surface, x, y, w, h, out, out_pitch))
ENG_GUARD(int, readback_later, (void* user, u32 surface, u32 w, u32 h, rsx_be_readback_done done, const void* context, u32 context_bytes),
          (user, surface, w, h, done, context, context_bytes))
ENG_GUARD(int, depth_readback, (void* user, u32 depth, u32 x, u32 y, u32 w, u32 h, float* out, u32 out_pitch),
          (user, depth, x, y, w, h, out, out_pitch))
ENG_GUARD(u32, color_snapshot, (void* user, u32 surface), (user, surface))
ENG_GUARD(u32, texture_create_3d, (void* user, rsx_be_format fmt, u32 w, u32 h, u32 depth, u32 mips, u32 remap, u32 rsx_fmt),
          (user, fmt, w, h, depth, mips, remap, rsx_fmt))
ENG_GUARD_VOID(texture_upload_3d, (void* user, u32 texture, u32 z, u32 mip, u32 w, u32 h, const void* src, u32 row_bytes),
               (user, texture, z, mip, w, h, src, row_bytes))
ENG_GUARD(u32, depth_as_color, (void* user, u32 depth, u32 w, u32 h, u32 rsx_fmt), (user, depth, w, h, rsx_fmt))
static void eng_guard_clear_color_rect(void* user, u32 surface, const float rgba[4], u32 x, u32 y, u32 w, u32 h)
{
    const eng_clear c = { .kind = ENG_CLEAR_COLOR_RECT, .target = surface,
                          .rgba = { rgba[0], rgba[1], rgba[2], rgba[3] }, .rect = { x, y, w, h } };
    eng_clear_post(user, &c);
}
static void eng_guard_clear_depth_stencil_rect(void* user, u32 depth, u32 flags, float depth_value, u8 stencil,
                                               u32 x, u32 y, u32 w, u32 h)
{
    const eng_clear c = { .kind = ENG_CLEAR_DEPTH_RECT, .target = depth, .flags = flags, .depth = depth_value,
                          .stencil = stencil, .rect = { x, y, w, h } };
    eng_clear_post(user, &c);
}
ENG_GUARD(u32, depth_snapshot_into, (void* user, u32 depth, u32 dst), (user, depth, dst))
ENG_GUARD(u32, color_corner, (void* user, u32 surface, u32 w, u32 h, u32 dst), (user, surface, w, h, dst))
ENG_GUARD(int, take_settings, (void* user), (user))

/* Put the guard table in the backend's place. What the backend leaves out stays left out. */
static void eng_guard_backend(void)
{
    static rsx_draw_backend guarded;
    guarded = *g.be;
#define ENG_GUARDED(name) if (guarded.name) guarded.name = eng_guard_##name
    ENG_GUARDED(shutdown);              ENG_GUARDED(submit_and_wait);      ENG_GUARDED(texture_create);
    ENG_GUARDED(texture_upload);        ENG_GUARDED(texture_release);      ENG_GUARDED(color_target_create);
    ENG_GUARDED(color_target_release);  ENG_GUARDED(color_target_write);   ENG_GUARDED(surface_view);
    ENG_GUARDED(depth_target_create);   ENG_GUARDED(depth_target_release); ENG_GUARDED(depth_snapshot);
    ENG_GUARDED(pipeline_create);       ENG_GUARDED(pipeline_release);     ENG_GUARDED(vertex_space);
    ENG_GUARDED(pipeline_prepare);
    ENG_GUARDED(clear_color);           ENG_GUARDED(clear_depth_stencil);  ENG_GUARDED(present);
    ENG_GUARDED(readback);              ENG_GUARDED(depth_readback);       ENG_GUARDED(color_snapshot);
    ENG_GUARDED(texture_create_3d);     ENG_GUARDED(texture_upload_3d);    ENG_GUARDED(depth_as_color);
    ENG_GUARDED(clear_color_rect);      ENG_GUARDED(clear_depth_stencil_rect);
    ENG_GUARDED(depth_snapshot_into);   ENG_GUARDED(color_corner);         ENG_GUARDED(readback_later);
    ENG_GUARDED(take_settings);         ENG_GUARDED(depth_view);
#undef ENG_GUARDED
    s_backend = g.be;
    g.be = &guarded;
}

/* Bind everything a draw needs. The caller must be the one thread in the backend. */
static void eng_draw_state_bind(const rsx_draw_backend* be, const eng_draw_state* d)
{
    be->bind_targets(be->user, d->targets, d->n_targets, d->depth);
    be->bind_pipeline(be->user, d->pipeline);
    if (d->n_vs_runs != ENG_VS_WHOLE)
        be->bind_vs_constants_runs(be->user, d->vs, ENG_VP_CB_BYTES, d->vs_runs, d->n_vs_runs);
    else
        be->bind_vs_constants(be->user, d->vs, ENG_VP_CB_BYTES);
    be->bind_ps_constants(be->user, d->fp, d->fp_bytes);
    be->bind_textures(be->user, d->textures, d->samplers, d->tex_mask);
    be->bind_vertex_textures(be->user, d->vtextures, d->vsamplers, d->vtex_mask);
    be->set_viewport(be->user, d->viewport[0], d->viewport[1], d->viewport[2], d->viewport[3]);
    be->set_scissor(be->user, d->scissor[0], d->scissor[1], d->scissor[2], d->scissor[3]);
    be->set_stencil_ref(be->user, d->stencil_ref);
    if (be->set_depth_bounds) be->set_depth_bounds(be->user, d->depth_bounds[0], d->depth_bounds[1]);
    if (be->set_blend_color) be->set_blend_color(be->user, d->blend);
    if (be->set_depth_bias) be->set_depth_bias(be->user, d->bias_slope, d->bias_units, d->bias_depth_bits);
}

/* The lists of the thread that reads a queued draw, what dc has on the RSX thread. Each of the queue's threads
 * has its own: the first one reads a draw itself when there is no room for it in the batch. */
static _Thread_local struct {
    rsx_vertex_ref* refs;            /* ENG_LATER_MAX_REFS of them */
    rsx_vertex_remap remap;
    u8* verts;
    u64 verts_cap;
} s_later;

/* The draw's vertices and indices, as eng_geometry_build would have made them, into the rings.
 * Runs on a thread of the queue. 0: they cannot be read. */
static int eng_later_read(eng_later* job)
{
    if (!s_later.refs) {
        s_later.refs = (rsx_vertex_ref*)malloc(ENG_LATER_MAX_REFS * sizeof(rsx_vertex_ref));
        if (!s_later.refs) return 0;
    }
    rsx_vertex_ref* refs = s_later.refs;
    const u32 count = job->count;
    u32 lowest = 0xFFFFFFFFu, highest = 0;
    if (job->run && job->prim == RSX_PRIMITIVE_TRIANGLES) eng_index_range(job->run, count, job->size, &lowest, &highest);
    const u32* unique_of = NULL;     /* reference -> vertex, when they are not the same */
    u32 vertices;
    int run = 1, by_id = job->run && job->prim == RSX_PRIMITIVE_TRIANGLES && highest - lowest < count;
    if (!job->run) {
        vertices = job->max_vertices;
        for (u32 v = 0; v < vertices; v++) {
            refs[v].vertex_id = job->first + v;
            refs[v].base_index = 0;
        }
    } else if (by_id) {
        /* the whole range, see eng_geometry_direct */
        vertices = highest - lowest + 1u;
        for (u32 v = 0; v < vertices; v++) {
            refs[v].vertex_id = lowest + v;
            refs[v].base_index = job->base_index;
        }
    } else {
        for (u32 i = 0; i < count; i++) {
            const u8* p = job->run + (size_t)i * job->size;
            refs[i].vertex_id = job->size == 4u
                ? ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3]
                : (u32)((p[0] << 8) | p[1]);
            refs[i].base_index = job->base_index;
        }
        vertices = count;
        run = 0;
        /* lines and points are drawn in the order they came: nothing is shared (see dc_fetch) */
        if (job->rebuild) {
            if (!rsx_vertex_remap_build(&s_later.remap, refs, count, &vertices)) return 0;
            run = s_later.remap.run != 0;
            if (vertices < count) unique_of = s_later.remap.occurrence_to_unique;
        }
    }

    const u64 bytes = (u64)vertices * job->stride;
    if (bytes > s_later.verts_cap) {
        u64 next = s_later.verts_cap ? s_later.verts_cap : (1u << 20);
        while (next < bytes) next *= 2u;
        u8* grown = (u8*)realloc(s_later.verts, (size_t)next);
        if (!grown) return 0;
        s_later.verts = grown;
        s_later.verts_cap = next;
    }
    if (run) rsx_vertex_fetch_plan_prepare_run(&job->plan, refs, vertices);
    else rsx_vertex_fetch_plan_prepare(&job->plan, refs, vertices);
    if (!(run ? rsx_vertex_fetch_many_run(&job->plan, refs, vertices, s_later.verts)
              : rsx_vertex_fetch_many(&job->plan, refs, vertices, s_later.verts))) return 0;
    memcpy(job->space.vertices, s_later.verts, (size_t)bytes);
    if (by_id)
        eng_index_write(job->space.indices, job->run, job->index_count, job->size, lowest);
    else if (job->index_count)
        rsx_draw_engine_write_topology_indices(job->prim, count, NULL, 0, unique_of, job->space.indices);
    return 1;
}

static void eng_clear_do(void* user, const eng_clear* c);
static int eng_mesh_record(const rsx_draw_backend* be, const rsx_be_mesh* mesh, const eng_mesh_motion* motion,
                           rsx_be_vertex_space* space);
static void eng_mesh_move(const rsx_be_mesh* mesh, const eng_mesh_motion* motion, u8* out);

/* The second half of a draw that is recorded: its vertices go where the backend said, job->space. */
static void eng_later_fill(void* work)
{
    eng_later* job = (eng_later*)work;
    if (job->is_mesh) {
        eng_mesh_move(&job->mesh, &job->motion, (u8*)job->space.vertices);
        return;
    }
    /* Vertices that cannot be read would have dropped the draw: with every corner the same it draws
     * nothing. */
    if (!eng_later_read(job)) {
        memset(job->space.vertices, 0, (size_t)job->max_vertices * job->stride);
        memset(job->space.indices, 0, (size_t)job->index_count * sizeof(u32));
    }
}

/* A draw's turn on the queue's first thread. The second half is left to the thread behind when it may be
 * (rsx_queue_fill): with everything on one thread, that one is what a frame waits for. */
static void eng_later_run(void* work)
{
    if (g_rsx_draw_later_slow) ps3_hold(g_rsx_draw_later_slow);
    eng_later* job = (eng_later*)work;
    if (job->record) {
        const rsx_draw_backend* be = eng_backend();
        if (job->clear_first) eng_clear_do(be->user, &job->clear);
        eng_draw_state_bind(be, &job->state);
        if (job->is_mesh) {
            if (eng_mesh_record(be, &job->mesh, &job->motion, &job->space) && !rsx_queue_fill(eng_later_fill))
                eng_later_fill(job);
            return;
        }
        if (job->ready) {
            const u32* indices = (const u32*)(const void*)(job->own + (size_t)job->max_vertices * job->stride);
            be->draw(be->user, job->state.topology, job->own, job->max_vertices, job->stride,
                     job->index_count ? indices : NULL, job->index_count);
            return;
        }
        if (!be->draw_later(be->user, job->state.topology, job->max_vertices, job->stride, job->index_count, &job->space)) {
            /* not possible now: an ordinary draw, from memory of our own */
            const size_t vertex_bytes = (size_t)job->max_vertices * job->stride;
            u8* own = (u8*)malloc(vertex_bytes + (size_t)job->index_count * sizeof(u32));
            if (!own) return;
            job->space.vertices = own;
            job->space.indices = (u32*)(void*)(own + vertex_bytes);   /* a stride is a multiple of 4 */
            if (eng_later_read(job))
                be->draw(be->user, job->state.topology, own, job->max_vertices, job->stride,
                         job->index_count ? job->space.indices : NULL, job->index_count);
            free(own);
            return;
        }
        if (!job->space.vertices) return;   /* dropped */
    }
    if (!rsx_queue_fill(eng_later_fill)) eng_later_fill(job);
}

int rsx_draw_engine_write_in_turn(void (*write)(u32 ea, u32 value), u32 ea, u32 value)
{
    return rsx_queue_write(write, ea, value);
}

int rsx_draw_engine_write_latest_in_turn(void (*write)(u32 ea, u32 value), u32 ea, u32 value)
{
    return rsx_queue_write_latest(write, ea, value);
}

void rsx_draw_engine_finish_vertices(void)
{
    rsx_queue_drain();
}

static int s_later_mode = -1;   /* PS3RECOMP_ENG_DRAW_HELPER: 0, 1 or 2; -1 not looked yet */
static int eng_later_on(void)
{
    static const rsx_draw_backend* seen;   /* what g.be was when this last looked */
    static int able;
    if (s_later_mode < 0) {
        const char* e = getenv("PS3RECOMP_ENG_DRAW_HELPER");
        s_later_mode = e && (*e == '1' || *e == '2') && rsx_queue_start() ? *e - '0' : 0;
        if (s_later_mode) rsx_vertex_fetch_prepare_tables();   /* before two threads fetch */
    }
    if (!s_later_mode) return 0;
    if (g.be != seen) {
        able = g.be->draw_later && g.be->set_submit_hook;
        if (able) {
            g.be->set_submit_hook(g.be->user, rsx_draw_engine_finish_vertices);
            if (s_later_mode == 2) eng_guard_backend();
        }
        seen = g.be;
    }
    return able && !g_rsx_draw_helper_off;
}

/* Whether draws are recorded on the queue's thread */
static int eng_later_records(void)
{
    return eng_later_on() && s_later_mode == 2 && !g_rsx_draw_record_off;
}

/* mnc: PS3RECOMP_ENG_DRAW_HELPER_STATS=1: why draws were read on the spot */
enum { ENG_NOW_KIND, ENG_NOW_LARGE, ENG_NOW_PIECES, ENG_NOW_RESTART, ENG_NOW_TILED,
       ENG_NOW_BACKEND, ENG_NOW_LATER, ENG_NOW_COUNT };
static int eng_now(u32 why)
{
    static u32 n, counts[ENG_NOW_COUNT];
    if (!eng_later_stats_on()) return 0;
    counts[why]++;
    if (++n >= 500000u) {
        fprintf(stderr, "[rsx engine] draws read later %u, at once: other kinds %u, large %u, in pieces %u, "
                        "restart %u, tiled %u, no room %u\n",
                counts[ENG_NOW_LATER], counts[ENG_NOW_KIND], counts[ENG_NOW_LARGE],
                counts[ENG_NOW_PIECES], counts[ENG_NOW_RESTART], counts[ENG_NOW_TILED], counts[ENG_NOW_BACKEND]);
        memset(counts, 0, sizeof counts);
        n = 0;
    }
    return 0;
}

/* Fill in a queue slot for the draw dc holds when it is one that can be read later. NULL: read it
 * now. Nothing is handed over yet. */
static eng_later* eng_later_prepare(const rsx_vertex_layout_plan* layout, u32 prim, int rebuild)
{
    if (!eng_later_on()) return NULL;
    if (!dc.n_idx == !dc.n_arr || dc.n_immediate || dc.inl || !layout->stride ||
        prim == RSX_PRIMITIVE_POINTS) { eng_now(ENG_NOW_KIND); return NULL; }
    /* A long draw comes as several batches, each going on where the last one ended. */
    const eng_batch* batches = dc.n_idx ? dc.idx : dc.arr;
    const u32 n_batches = dc.n_idx ? dc.n_idx : dc.n_arr, first = batches[0].first;
    u64 count = batches[0].count;
    for (u32 b = 1; b < n_batches; b++) {
        if (batches[b].first != first + count) { eng_now(ENG_NOW_PIECES); return NULL; }
        count += batches[b].count;
    }
    if (count > ENG_LATER_MAX_REFS || count * layout->stride > ENG_LATER_MAX_BYTES) { eng_now(ENG_NOW_LARGE); return NULL; }

    /* What the backend must make room for, as eng_geometry_build counts it: vertices no one
     * shares are drawn without indices when the primitive allows it. */
    int indexed = 0;
    u32 max_vertices = (u32)count, index_count = 0;
    if (rebuild) {
        eng_topology_rebuild(prim, dc.n_idx != 0, &indexed);
        if (indexed) index_count = rsx_draw_engine_topology_index_count(prim, (u32)count, NULL, 0);
        else max_vertices -= max_vertices % 3u;
    }
    if (!max_vertices || (indexed && !index_count)) { eng_now(ENG_NOW_KIND); return NULL; }

    const u8* run = NULL;
    u32 size = 0;
    if (dc.n_idx) {
        rsx_dsp_index_array ia;
        rsx_dsp_get_index_array(&g.rsx, &ia);
        if (rsx_dsp_restart_index_enabled(&g.rsx, ia.is_u32)) { eng_now(ENG_NOW_RESTART); return NULL; }
        size = ia.is_u32 ? 4u : 2u;
        const u32 location = ia.location ? RSX_LOCATION_MAIN : RSX_LOCATION_LOCAL;   /* see dc_fetch */
        const u64 start = (u64)ia.offset + (u64)first * size;
        if (start + count * size > 0xFFFFFFFFull) { eng_now(ENG_NOW_LARGE); return NULL; }
        run = eng_guest_ptr(NULL, location, (u32)start, (u32)count * size);
        if (!run || eng_tiled(location, (u32)start, (u32)count * size)) { eng_now(ENG_NOW_TILED); return NULL; }
    }

    eng_later* job = (eng_later*)rsx_queue_slot();
    rsx_vertex_fetch_plan_init(&job->plan, &g.rsx, layout, eng_fetch_ptr, NULL);
    /* Tiles lie over main memory only. Which elements the draw reads is not known yet, so an
     * array there is left to this thread while any tile is bound. */
    if (rsx_tiling_active())
        for (u32 slot = 0; slot < layout->count; slot++)
            if (job->plan.attr[layout->attrs[slot]].desc.location != RSX_LOCATION_LOCAL) { eng_now(ENG_NOW_TILED); return NULL; }
    job->run = run;
    job->first = first;
    job->count = (u32)count;
    job->size = size;
    job->base_index = rsx_dsp_vertex_data_base_index(&g.rsx);
    job->prim = prim;
    job->rebuild = rebuild;
    job->stride = layout->stride;
    job->max_vertices = max_vertices;
    job->index_count = index_count;
    job->record = eng_later_records();
    job->is_mesh = 0;
    job->ready = 0;
    job->clear_first = 0;
    return job;
}

/* Read the draw's geometry now, on this thread. */
static void eng_geometry_build(const rsx_vertex_layout_plan* layout, u32 prim, int rebuild)
{
    eng_geometry* geo = &s_geometry;
    geo->layout = *layout;
    geo->prim = prim;
    geo->rebuild = rebuild;
    /* Not when the draw goes to the queue's thread: the room is not known before it gets there. */
    geo->have_space = !g_rsx_draw_direct_off && !eng_later_records() &&
                      g.be->vertex_space && g.be->vertex_space(g.be->user, &geo->space);
    geo->drop = ENG_DROP_COUNT;
    geo->indices = NULL;
    geo->index_count = 0;
    if (eng_geometry_direct(geo)) return;
    dc_fetch(&geo->layout, geo->rebuild);
    if (!dc.n_verts || !dc.fetch_ok) { geo->drop = ENG_DROP_FETCH; return; }

    int indexed = 0;
    u32 n_draw = dc.n_source_refs;
    if (geo->rebuild) {
        if (!eng_topology_rebuild(geo->prim, dc.refs_remapped, &indexed)) { geo->drop = ENG_DROP_REBUILD; return; }
        n_draw = indexed
            ? rsx_draw_engine_topology_index_count(geo->prim, dc.n_source_refs,
                                                   dc.cuts, dc.n_cuts)
            : dc.n_source_refs - dc.n_source_refs % 3u;
    }
    if (!n_draw) { geo->drop = ENG_DROP_NODRAW; return; }

    if (indexed) {
        if (!dc_reserve_indices(n_draw)) { geo->drop = ENG_DROP_INDICES; return; }
        rsx_draw_engine_write_topology_indices(
            geo->prim, dc.n_source_refs, dc.cuts, dc.n_cuts,
            dc.refs_remapped ? dc.ref_remap.occurrence_to_unique : NULL,
            g.indices);
        geo->indices = g.indices;
        geo->index_count = n_draw;
    }
    geo->vertices = dc.verts;
    geo->vertex_count = indexed ? dc.n_verts : n_draw;
    if (geo->have_space) {
        const u64 vertex_bytes = (u64)geo->vertex_count * geo->layout.stride;
        const u64 index_bytes = (u64)geo->index_count * sizeof(u32);
        if (vertex_bytes <= geo->space.vertex_bytes && index_bytes <= geo->space.index_bytes) {
            memcpy(geo->space.vertices, geo->vertices, (size_t)vertex_bytes);
            geo->vertices = geo->space.vertices;
            if (indexed) {
                memcpy(geo->space.indices, geo->indices, (size_t)index_bytes);
                geo->indices = geo->space.indices;
            }
        }
    }
}

static void eng_clear_do(void* user, const eng_clear* c)
{
    const u32* r = c->rect;
    switch (c->kind) {
    case ENG_CLEAR_COLOR:      s_backend->clear_color(user, c->target, c->rgba); break;
    case ENG_CLEAR_COLOR_RECT: s_backend->clear_color_rect(user, c->target, c->rgba, r[0], r[1], r[2], r[3]); break;
    case ENG_CLEAR_DEPTH:      s_backend->clear_depth_stencil(user, c->target, c->flags, c->depth, c->stencil); break;
    case ENG_CLEAR_DEPTH_RECT:
        s_backend->clear_depth_stencil_rect(user, c->target, c->flags, c->depth, c->stencil, r[0], r[1], r[2], r[3]);
        break;
    }
}

/* on the queue's thread */
static void eng_clear_run(void* work)
{
    const eng_later* job = (const eng_later*)work;
    eng_clear_do(s_backend->user, &job->clear);
}

/* Clear in turn with the draws: on the queue's thread, or now when draws are recorded here. */
static void eng_clear_post(void* user, const eng_clear* c)
{
    if (!eng_later_records()) {
        eng_guard_wait("clear");
        eng_clear_do(user, c);
        return;
    }
    ((eng_later*)rsx_queue_slot())->clear = *c;
    rsx_queue_post(eng_clear_run);
    rsx_queue_mark();
}

/* Fill in a queue slot for the draw whose geometry eng_geometry_build has just read, so that it is
 * recorded in turn with the others. NULL: record it now. Nothing is handed over yet. */
static eng_later* eng_ready_prepare(void)
{
    if (!eng_later_records() || s_geometry.drop != ENG_DROP_COUNT) return NULL;
    const size_t vertex_bytes = (size_t)s_geometry.vertex_count * s_geometry.layout.stride;
    const size_t index_bytes = s_geometry.indices ? (size_t)s_geometry.index_count * sizeof(u32) : 0;
    if (!vertex_bytes || vertex_bytes + index_bytes > ENG_LATER_MAX_BYTES) return NULL;
    eng_later* job = (eng_later*)rsx_queue_slot();
    if (job->own_bytes < vertex_bytes + index_bytes) {
        size_t next = job->own_bytes ? job->own_bytes : 4096u;
        while (next < vertex_bytes + index_bytes) next *= 2u;
        free(job->own);
        job->own = (u8*)malloc(next);
        job->own_bytes = job->own ? next : 0;
        if (!job->own) return NULL;
    }
    memcpy(job->own, s_geometry.vertices, vertex_bytes);
    if (index_bytes) memcpy(job->own + vertex_bytes, s_geometry.indices, index_bytes);
    job->stride = s_geometry.layout.stride;
    job->max_vertices = s_geometry.vertex_count;
    job->index_count = index_bytes ? s_geometry.index_count : 0;
    job->record = 1;
    job->is_mesh = 0;
    job->ready = 1;
    job->clear_first = 0;
    return job;
}

/* ---- mnc: meshes that stay in GPU memory ------------------------------------
 *
 * RSX_DSP_MESH_DRAW (rsx_dispatch.h) draws a whole mesh that the title's port knows to be fixed.
 * Its vertices are read and its index list unpacked once, into the backend's mesh buffer; from
 * then on the draw is only recorded. The table is keyed by all that decides what the host's
 * vertices and indices look like: the list, the attribute registers of the inputs the vertex
 * program reads, how they are packed, and for an input without an array the constant that goes into
 * every vertex.
 *
 * A mirrored mesh (RSX_DSP_MESH_MIRROR) differs from frame to frame: its indices are kept the same
 * way, its vertices on the CPU's side, from where each draw writes them mirrored. So is a mesh that
 * bones move (RSX_DSP_MESH_SKIN).
 *
 * A part of a car with dents (RSX_DSP_MESH_DENTS) is made with its vertices moved, and made again when
 * the dents change: in the room it had before the last change, once no frame can still be using that.
 *
 * The guest may load something else to the same place. So once a frame a few bytes of each array
 * a mesh was made from are compared, and every ENG_MESH_FULL_EVERY frames all of them. A mesh that
 * has stayed the same for ENG_MESH_SETTLED frames is compared in one frame of ENG_MESH_REST only:
 * another one at just its place, of just its size and layout, is rare enough to be drawn three
 * frames late, and the bytes of a thousand meshes a frame are as many cache misses.
 *
 * PS3RECOMP_ENG_MESH_STATS=1 prints the counts every few hundred frames. */
#define ENG_MESH_TABLE      65536u   /* a power of two */
#define ENG_MESH_FULL_EVERY 64u      /* the same */
#define ENG_MESH_REST       4u       /* the same, and ENG_MESH_FULL_EVERY is a multiple of it */
#define ENG_MESH_SETTLED    128u     /* frames */
#define ENG_MESH_MOST       65535u   /* indices of one mesh */
#define ENG_MESH_SPARE_AFTER 16u     /* frames until the GPU is done with the room a mesh had */
/* What a mirrored mesh is drawn from: one allocation, with the three arrays behind it. */
typedef struct eng_mesh_mirror {
    rsx_mesh_mirror_limit* limits;   /* of each vertex, for the level */
    u32* indices;                    /* for a draw that cannot use the mesh buffer */
    u8* vertices;                    /* not mirrored; attribute 0 is the first in each */
} eng_mesh_mirror;

/* The same for a mesh that bones move. */
typedef struct eng_mesh_skin {
    u32 bones;                       /* how many it takes: the highest number of one, and 1 */
    u32 normal_at, tangent_at;       /* where in a vertex these are, 0: not there */
    u32* indices;
    u8* weights;                     /* eight bytes for each vertex, see rsx_mesh_blend_bones */
    u8* vertices;                    /* not moved; attribute 0 is the first in each */
} eng_mesh_skin;

/* What a mesh with dents has besides. */
typedef struct eng_mesh_dents {
    u32 state;                       /* RSX_DSP_MESH_DENTS + 4 when it was made; 0: the table changed while it was */
    u32 spare_since;                 /* g.frames when it moved out of room 1 */
    rsx_be_mesh at[2];               /* 0: where it is, 1: where it was before; no vertices: nowhere */
    rsx_be_vertex_space space[2];    /* the same, to write to */
} eng_mesh_dents;

typedef struct eng_mesh {
    u64 key;                         /* 0: free */
    u64 sample, content;             /* hashes of a few bytes, and of everything */
    u32 looked;                      /* g.frames when this mesh was looked at last */
    u32 since;                       /* g.frames when it was made or found changed */
    rsx_be_mesh at;
    eng_mesh_mirror* mirror;         /* NULL: not mirrored */
    eng_mesh_skin* skin;             /* NULL: no bones */
    eng_mesh_dents* dents;           /* NULL: has none */
} eng_mesh;
static eng_mesh* s_meshes;
static u32 s_mesh_count;
static rsx_be_mesh s_mesh_draw;      /* the mesh sink_end is drawing */
static eng_mesh_motion s_mesh_motion;   /* and how it moves */
static struct { u32 draws, made, changed, dented, skinned, late, resets, failed; u64 bytes; } s_mesh_stats;

/* The bones of the draws on their way: written when a title's port writes the draw's commands, read when
 * it is drawn. The guest's own copy may have changed by then. A ring that holds many frames. */
#define ENG_BONES 524288u   /* a power of two */
static rsx_mesh_bone* s_bones;
static u32 s_bones_put;     /* how many were ever put in, those left out at the end of the ring too */

/* See rsx_draw_engine.h. */
int rsx_draw_engine_put_bones(const u8* first, u32 first_count, const u8* second, u32 second_count, u32* which)
{
    const u32 count = first_count + second_count;
    if (!s_bones) s_bones = (rsx_mesh_bone*)malloc(ENG_BONES * sizeof *s_bones);
    if (!s_bones || !count || count > 256u) return 0;
    u32 at = s_bones_put;
    if ((at & (ENG_BONES - 1u)) + count > ENG_BONES) at = (at | (ENG_BONES - 1u)) + 1u;   /* they stay in one piece */
    rsx_mesh_bone* const out = &s_bones[at & (ENG_BONES - 1u)];
    for (u32 i = 0; i < first_count; i++) rsx_mesh_read_bone(&out[i], first + i * 48u);
    for (u32 i = 0; i < second_count; i++) rsx_mesh_read_bone(&out[first_count + i], second + i * 48u);
    __atomic_store_n(&s_bones_put, at + count, __ATOMIC_RELEASE);
    *which = at;
    return 1;
}

/* The bones rsx_draw_engine_put_bones gave the number `which` for. NULL: newer ones may be over them. */
static const rsx_mesh_bone* eng_bones(u32 which)
{
    const u32 since = __atomic_load_n(&s_bones_put, __ATOMIC_ACQUIRE) - which;
    return s_bones && since <= ENG_BONES / 2u ? &s_bones[which & (ENG_BONES - 1u)] : NULL;
}

static u64 eng_mesh_mix(u64 hash, u64 word)
{
    hash = (hash ^ word) * 0x9E3779B97F4A7C15ull;
    return hash << 31 | hash >> 33;
}

/* One array a mesh is made from: 16 bytes at its start, middle and end, or all of it. */
static u64 eng_mesh_hash_array(u64 hash, const u8* p, u32 bytes, int all)
{
    u64 word[2];
    if (all) {
        hash = eng_mesh_mix(hash, rsx_texcheck_hash_all(p, bytes));
    } else if (bytes >= 16u) {
        const u32 at[3] = { 0, (bytes / 2u) & ~15u, bytes - 16u };
        for (u32 i = 0; i < 3u; i++) {
            memcpy(word, p + at[i], sizeof word);
            hash = eng_mesh_mix(eng_mesh_mix(hash, word[0]), word[1]);
        }
    }
    return eng_mesh_mix(hash, bytes);
}

/* The hash of the guest memory behind the mesh being drawn; 0 when some of it cannot be read. */
static u64 eng_mesh_hash(const rsx_vertex_layout_plan* layout, const u8* list, u32 list_bytes, u32 vertices, int all)
{
    u64 hash = eng_mesh_hash_array(1469598103934665603ull, list, list_bytes, all);
    for (u32 slot = 0; slot < layout->count; slot++) {
        const u32 format = rsx_dsp_reg(&g.rsx, 0x1740u + layout->attrs[slot] * 4u);
        const u32 offset = rsx_dsp_reg(&g.rsx, 0x1680u + layout->attrs[slot] * 4u);
        const u32 stride = format >> 8 & 0xFFu;
        if (!(format >> 4 & 15u) || !stride) continue;
        /* attributes of one interleaved array: only the first in it, which covers them all */
        int covered = 0;
        for (u32 other = 0; other < layout->count && !covered; other++) {
            const u32 f = rsx_dsp_reg(&g.rsx, 0x1740u + layout->attrs[other] * 4u);
            const u32 o = rsx_dsp_reg(&g.rsx, 0x1680u + layout->attrs[other] * 4u);
            covered = other != slot && (f >> 4 & 15u) && (f >> 8 & 0xFFu) == stride &&
                      (o < offset || (o == offset && other < slot)) && offset - o < stride;
        }
        if (covered) continue;
        const u32 bytes = vertices * stride - (stride > 16u ? stride - 16u : 0u);
        const u8* p = eng_guest_ptr(NULL, offset >> 31 ? RSX_LOCATION_MAIN : RSX_LOCATION_LOCAL,
                                    (offset & 0x7FFFFFFFu) + rsx_dsp_vertex_data_base_offset(&g.rsx), bytes);
        if (!p) return 0;
        hash = eng_mesh_hash_array(hash, p, bytes, all);
    }
    if (rsx_dsp_reg(&g.rsx, RSX_DSP_MESH_MIRROR)) {
        const u8* p = eng_guest_ptr(NULL, RSX_LOCATION_MAIN, rsx_dsp_reg(&g.rsx, RSX_DSP_MESH_MIRROR + 8u), vertices * 4u);
        if (!p) return 0;
        hash = eng_mesh_hash_array(hash, p, vertices * 4u, all);
    }
    if (rsx_dsp_reg(&g.rsx, RSX_DSP_MESH_SKIN)) {
        const u8* p = eng_guest_ptr(NULL, RSX_LOCATION_MAIN, rsx_dsp_reg(&g.rsx, RSX_DSP_MESH_SKIN + 8u), vertices * 8u);
        if (!p) return 0;
        hash = eng_mesh_hash_array(hash, p, vertices * 8u, all);
    }
    return hash | 1u;
}

/* Reads `width` bits (1 to 16) at bit `at` of a stream that starts at the top of each byte. */
static u32 eng_mesh_bits(const u8* p, u32 at, u32 width)
{
    const u8* b = p + (at >> 3);
    const u32 word = (u32)b[0] << 16 | (u32)b[1] << 8 | b[2];
    return word >> (24u - (at & 7u) - width) & ((1u << width) - 1u);
}

/* Unpacks a mesh's index list: Edge's packed triangle list. A big-endian header: u16 listed
 * indices, s16 base of their differences, u16 bytes of the 1-bit list, u8 bits of a listed index,
 * u8 unused. Then a bit per new corner (0: the next vertex not used so far, 1: the next listed
 * index), two bits per triangle (which edge of the one before it goes on from), and the listed
 * indices, in eight interleaved chains of differences. Result: 0 when it does not fit its size
 * or names a vertex the mesh does not have. */
static int eng_mesh_unpack(const u8* p, u32 bytes, u32 vertices, u32* out, u32 indices)
{
    static u16 listed[ENG_MESH_MOST + 1u];
    if (bytes < 8u) return 0;
    const u32 n = (u32)p[0] << 8 | p[1], base = (u32)p[2] << 8 | p[3], bit_bytes = (u32)p[4] << 8 | p[5];
    const u32 width = p[6], triangles = indices / 3u;
    const u8* const news = p + 8;
    const u8* const turns = news + bit_bytes;
    const u8* const list = turns + (2u * triangles + 7u) / 8u;
    if (width > 16u || (u64)(list - p) + ((u64)n * width + 7u) / 8u > bytes) return 0;
    for (u32 i = 0; i < n; i++)
        listed[i] = (u16)((i >= 8u ? listed[i - 8u] : 0u) + (width ? eng_mesh_bits(list, i * width, width) : 0u) - base);

    u32 corner = 0, fresh = 0, taken = 0, t[3] = { 0, 0, 0 };
    for (u32 i = 0; i < triangles; i++) {
        const u32 turn = eng_mesh_bits(turns, 2u * i, 2u);
        if (turn == 0) t[1] = t[2];
        else if (turn == 1) t[0] = t[2];
        else if (turn == 2) { const u32 swap = t[0]; t[0] = t[1]; t[1] = swap; }
        for (u32 k = turn == 3u ? 0u : 2u; k < 3u; k++) {
            if (corner >= bit_bytes * 8u) return 0;
            if (!eng_mesh_bits(news, corner++, 1u)) t[k] = fresh++;
            else if (taken < n) t[k] = listed[taken++];
            else return 0;
            if (t[k] >= vertices) return 0;
        }
        out[3u * i] = t[0]; out[3u * i + 1u] = t[1]; out[3u * i + 2u] = t[2];
    }
    return 1;
}

/* Unpacks the attributes RSX_DSP_MESH_PACKED names, in the vertices just read. */
static void eng_mesh_unpack_vertices(const rsx_vertex_layout_plan* layout, u32 vertices)
{
    const u32 packed = rsx_dsp_reg(&g.rsx, RSX_DSP_MESH_PACKED);
    s32 offset[3];
    for (u32 k = 0; k < 3u; k++) offset[k] = (s32)rsx_dsp_reg(&g.rsx, RSX_DSP_MESH_PACKED + 4u + k * 4u);
    for (u32 slot = 0; slot < layout->count; slot++) {
        const u32 attr = layout->attrs[slot];
        if (!(packed >> attr & 1u)) continue;
        const int keep_sign = (packed & RSX_DSP_MESH_PACKED_SIGN << attr) != 0;
        for (u32 v = 0; v < vertices; v++) {
            float value[4];
            u8* const at = (u8*)dc.verts + (size_t)v * layout->stride + slot * 16u;
            memcpy(value, at, sizeof value);
            if (attr == 0) rsx_mesh_unpack_position(value, offset);
            else rsx_mesh_unpack_unit(value, keep_sign);
            memcpy(at, value, sizeof value);
        }
    }
}

/* Keeps the vertices in dc.verts and the indices in g.indices for a mirrored mesh. NULL: no memory, or
 * the limits cannot be read. */
static eng_mesh_mirror* eng_mesh_mirror_make(const rsx_vertex_layout_plan* layout, u32 vertices, u32 indices)
{
    const u8* const packed = eng_guest_ptr(NULL, RSX_LOCATION_MAIN, rsx_dsp_reg(&g.rsx, RSX_DSP_MESH_MIRROR + 8u), vertices * 4u);
    const size_t limit_bytes = (size_t)vertices * sizeof(rsx_mesh_mirror_limit), index_bytes = (size_t)indices * sizeof(u32);
    const size_t vertex_bytes = (size_t)vertices * layout->stride;
    if (!packed || layout->slot_by_attr[0] != 0) return NULL;
    eng_mesh_mirror* const mirror = (eng_mesh_mirror*)malloc(sizeof *mirror + limit_bytes + index_bytes + vertex_bytes);
    if (!mirror) return NULL;
    mirror->limits = (rsx_mesh_mirror_limit*)(void*)(mirror + 1);
    mirror->indices = (u32*)(void*)((u8*)mirror->limits + limit_bytes);
    mirror->vertices = (u8*)mirror->indices + index_bytes;
    for (u32 v = 0; v < vertices; v++) mirror->limits[v] = rsx_mesh_mirror_limits(packed + v * 4u);
    memcpy(mirror->indices, g.indices, index_bytes);
    memcpy(mirror->vertices, dc.verts, vertex_bytes);
    return mirror;
}

/* Writes a mesh's vertices mirrored at `level`. out may be memory that is slow to read. */
static void eng_mesh_mirror_write(const eng_mesh_mirror* mirror, const rsx_be_mesh* mesh, float level, u8* out)
{
    const u32 stride = mesh->stride;
    for (u32 v = 0; v < mesh->vertex_count; v++) {
        const u8* const in = mirror->vertices + (size_t)v * stride;
        float position[4];
        memcpy(position, in, sizeof position);
        position[1] = rsx_mesh_mirror(position[1], &mirror->limits[v], level);
        memcpy(out, position, sizeof position);
        memcpy(out + sizeof position, in + sizeof position, stride - sizeof position);
        out += stride;
    }
}

/* Keeps the vertices in dc.verts and the indices in g.indices for a mesh that bones move. NULL: no memory,
 * or the weights cannot be read. */
static eng_mesh_skin* eng_mesh_skin_make(const rsx_vertex_layout_plan* layout, u32 vertices, u32 indices)
{
    const u32 weight_bytes = vertices * 8u;
    const u8* const weights = eng_guest_ptr(NULL, RSX_LOCATION_MAIN, rsx_dsp_reg(&g.rsx, RSX_DSP_MESH_SKIN + 8u), weight_bytes);
    const size_t index_bytes = (size_t)indices * sizeof(u32), vertex_bytes = (size_t)vertices * layout->stride;
    if (!weights || layout->slot_by_attr[0] != 0) return NULL;
    eng_mesh_skin* const skin = (eng_mesh_skin*)malloc(sizeof *skin + index_bytes + weight_bytes + vertex_bytes);
    if (!skin) return NULL;
    skin->indices = (u32*)(void*)(skin + 1);
    skin->weights = (u8*)skin->indices + index_bytes;
    skin->vertices = skin->weights + weight_bytes;
    skin->normal_at = layout->slot_by_attr[2] > 0 ? (u32)layout->slot_by_attr[2] * 16u : 0;
    skin->tangent_at = layout->slot_by_attr[14] > 0 ? (u32)layout->slot_by_attr[14] * 16u : 0;
    memcpy(skin->indices, g.indices, index_bytes);
    memcpy(skin->weights, weights, weight_bytes);
    memcpy(skin->vertices, dc.verts, vertex_bytes);
    skin->bones = 1u;
    for (u32 i = 0; i < weight_bytes; i += 2u)
        if (skin->weights[i] && skin->weights[i + 1u] >= skin->bones) skin->bones = skin->weights[i + 1u] + 1u;
    return skin;
}

/* Writes a mesh's vertices where the bones have them. out may be memory that is slow to read. */
static void eng_mesh_skin_write(const eng_mesh_skin* skin, const rsx_be_mesh* mesh, const rsx_mesh_bone* bones, u8* out)
{
    const u32 stride = mesh->stride, slots = stride / 16u;
    const u32 normal = skin->normal_at / 16u, tangent = skin->tangent_at / 16u;
    const u8* in = skin->vertices;
    const u8* weights = skin->weights;
    const int rounding = fegetround();
    fesetround(FE_TOWARDZERO);   /* as the job's SPU does, see rsx_mesh_blend_bones */
    for (u32 v = 0; v < mesh->vertex_count; v++, in += stride, out += stride, weights += 8) {
        rsx_mesh_bone bone;
        rsx_mesh_blend_bones(bones, weights, &bone);
        for (u32 slot = 0; slot < slots; slot++) {
            float value[4];
            memcpy(value, in + slot * 16u, sizeof value);
            if (!slot) rsx_mesh_skin(&bone, value, 1.0f, value);
            else if (slot == normal || slot == tangent) rsx_mesh_skin(&bone, value, 0.0f, value);
            memcpy(out + slot * 16u, value, sizeof value);
        }
    }
    fesetround(rounding);
}

/* Writes the vertices of a mesh that moves to out, which may be memory that is slow to read. */
static void eng_mesh_move(const rsx_be_mesh* mesh, const eng_mesh_motion* motion, u8* out)
{
    if (motion->skin) eng_mesh_skin_write(motion->skin, mesh, motion->bones, out);
    else eng_mesh_mirror_write(motion->mirror, mesh, motion->level, out);
}

/* Records the draw of a mesh. 1: its vertices are still to be written, to space->vertices (eng_mesh_move). */
static int eng_mesh_record(const rsx_draw_backend* be, const rsx_be_mesh* mesh, const eng_mesh_motion* motion,
                           rsx_be_vertex_space* space)
{
    if (!motion->mirror && !motion->skin) {
        be->draw_mesh(be->user, mesh, NULL);
        return 0;
    }
    if (be->draw_mesh(be->user, mesh, space)) return space->vertices != NULL;
    /* not possible now: an ordinary draw, from memory of our own */
    u8* const own = (u8*)malloc((size_t)mesh->vertex_count * mesh->stride);
    if (!own) return 0;
    eng_mesh_move(mesh, motion, own);
    be->draw(be->user, RSX_TOPOLOGY_TRIANGLES, own, mesh->vertex_count, mesh->stride,
             motion->skin ? motion->skin->indices : motion->mirror->indices, mesh->index_count);
    free(own);
    return 0;
}

/* Empties the table. The draws handed over already may still read what is freed here. */
static void eng_mesh_forget(void)
{
    eng_guard_wait("mesh_forget");
    rsx_queue_drain();   /* their vertices are written behind the recording */
    for (u32 i = 0; i < ENG_MESH_TABLE; i++) {
        free(s_meshes[i].mirror);
        free(s_meshes[i].skin);
        free(s_meshes[i].dents);
    }
    memset(s_meshes, 0, ENG_MESH_TABLE * sizeof *s_meshes);
    s_mesh_count = 0;
}

/* Moves the vertices just read and unpacked into the dents RSX_DSP_MESH_DENTS describes. NULL: no memory,
 * or the table cannot be read. */
static eng_mesh_dents* eng_mesh_dents_make(const rsx_vertex_layout_plan* layout, u32 vertices)
{
    static u8 table[RSX_MESH_DENT_BYTES];   /* a copy: the guest's may change meanwhile */
    const u8* const from = eng_guest_ptr(NULL, RSX_LOCATION_MAIN, rsx_dsp_reg(&g.rsx, RSX_DSP_MESH_DENTS), sizeof table);
    if (!from) return NULL;
    memcpy(table, from, sizeof table);
    u32 words[5];   /* the offset, then the point and the strength */
    for (u32 i = 0; i < 5u; i++) words[i] = rsx_dsp_reg(&g.rsx, RSX_DSP_MESH_DENTS + 8u + i * 4u);
    rsx_mesh_dents dents = { .table = table, .strength = rsx_mesh_half(words[4] & 0xFFFFu) };
    memcpy(dents.offset, words, sizeof dents.offset);
    dents.toward[0] = rsx_mesh_half(words[3] >> 16);
    dents.toward[1] = rsx_mesh_half(words[3] & 0xFFFFu);
    dents.toward[2] = rsx_mesh_half(words[4] >> 16);

    /* the tangents turn the normals, also in a pass that has no other use for them */
    const u32 tangents = rsx_dsp_reg(&g.rsx, RSX_DSP_MESH_DENTS + 28u);
    const u32 apart = rsx_dsp_reg(&g.rsx, 0x1740u + 2u * 4u) >> 8 & 0xFFu;
    const u8* packed = NULL;
    u32 normal_at = 0;
    for (u32 slot = 0; slot < layout->count && tangents; slot++) {
        if (layout->attrs[slot] != 2u) continue;
        normal_at = slot * 16u;
        packed = eng_guest_ptr(NULL, RSX_LOCATION_MAIN, tangents, (vertices - 1u) * apart + 3u);
        if (!packed) return NULL;
    }
    eng_mesh_dents* const made = (eng_mesh_dents*)calloc(1, sizeof *made);
    if (!made) return NULL;
    if (rsx_mesh_dents_state(rsx_mesh_dents_hash(table), words, words + 3) == rsx_dsp_reg(&g.rsx, RSX_DSP_MESH_DENTS + 4u))
        made->state = rsx_dsp_reg(&g.rsx, RSX_DSP_MESH_DENTS + 4u);
    if (!layout->count || layout->attrs[0] != 0) return made;   /* a draw without positions */

    const int rounding = fegetround();
    fesetround(FE_TOWARDZERO);   /* as the job's SPU does, see rsx_mesh_dent */
    for (u32 v = 0; v < vertices; v++) {
        u8* const at = (u8*)dc.verts + (size_t)v * layout->stride;
        float position[4], normal[4], tangent[4];
        memcpy(position, at, sizeof position);
        if (packed) {
            memcpy(normal, at + normal_at, sizeof normal);
            for (u32 k = 0; k < 3u; k++) tangent[k] = (float)packed[(size_t)v * apart + k];
            rsx_mesh_unpack_unit(tangent, 1);
        }
        rsx_mesh_dent(&dents, position, packed ? normal : NULL, packed ? tangent : NULL);
        memcpy(at, position, sizeof position);
        if (packed) memcpy(at + normal_at, normal, sizeof normal);
    }
    fesetround(rounding);
    return made;
}

/* Makes the mesh being drawn: vertices as for any draw, all of them in order. Fills in made->at, and
 * made->mirror, made->skin and made->dents, the caller's to free, or NULL. old: what the table has for it, or NULL. */
static int eng_mesh_make(const rsx_vertex_layout_plan* layout, const u8* list, u32 list_bytes,
                         u32 vertices, u32 indices, const eng_mesh* old, eng_mesh* made)
{
    const rsx_draw_backend* const be = eng_backend();
    const int mirrored = rsx_dsp_reg(&g.rsx, RSX_DSP_MESH_MIRROR) != 0;
    const int skinned = rsx_dsp_reg(&g.rsx, RSX_DSP_MESH_SKIN) != 0;
    const u32 vertex_bytes = mirrored || skinned ? 0 : vertices * layout->stride, index_bytes = indices * (u32)sizeof(u32);
    const eng_mesh_dents* before = old ? old->dents : NULL;
    memset(made, 0, sizeof *made);
    if (!dc_reserve_refs(vertices) || !dc_reserve_verts(vertices * layout->stride) || !dc_reserve_indices(indices)) return 0;
    if (!eng_mesh_unpack(list, list_bytes, vertices, g.indices, indices)) return 0;
    const u32 base_index = rsx_dsp_vertex_data_base_index(&g.rsx);
    for (u32 v = 0; v < vertices; v++) {
        dc.refs[v].vertex_id = v;
        dc.refs[v].base_index = base_index;
    }
    rsx_vertex_fetch_plan_init(&dc.fetch_plan, &g.rsx, layout, eng_fetch_ptr, NULL);
    rsx_vertex_fetch_plan_prepare_run(&dc.fetch_plan, dc.refs, vertices);
    if (!rsx_vertex_fetch_many_run(&dc.fetch_plan, dc.refs, vertices, dc.verts)) return 0;
    if (rsx_dsp_reg(&g.rsx, RSX_DSP_MESH_PACKED)) eng_mesh_unpack_vertices(layout, vertices);

    /* before any room is taken, which stays taken */
    if (rsx_dsp_reg(&g.rsx, RSX_DSP_MESH_DENTS) && !(made->dents = eng_mesh_dents_make(layout, vertices))) return 0;
    if (mirrored && !(made->mirror = eng_mesh_mirror_make(layout, vertices, indices))) { free(made->dents); return 0; }
    if (skinned && !(made->skin = eng_mesh_skin_make(layout, vertices, indices))) { free(made->mirror); free(made->dents); return 0; }
    rsx_be_vertex_space space;
    if (before && before->at[1].vertex_count == vertices && before->at[1].index_count == indices &&
        before->at[1].stride == layout->stride && g.frames - before->spare_since >= ENG_MESH_SPARE_AFTER) {
        made->at = before->at[1];
        space = before->space[1];
    } else {
        if (!be->mesh_space(be->user, vertex_bytes, index_bytes, &made->at, &space)) {
            /* full: start over, with nothing left that names the old places */
            eng_mesh_forget();
            before = NULL;
            be->mesh_reset(be->user);
            s_mesh_stats.resets++;
            s_mesh_stats.bytes = 0;
            if (!be->mesh_space(be->user, vertex_bytes, index_bytes, &made->at, &space)) {
                free(made->mirror);
                free(made->skin);
                free(made->dents);
                return 0;
            }
        }
        s_mesh_stats.bytes += vertex_bytes + index_bytes;
    }
    if (vertex_bytes) memcpy(space.vertices, dc.verts, vertex_bytes);
    memcpy(space.indices, g.indices, index_bytes);
    made->at.vertex_count = vertices;
    made->at.index_count = indices;
    made->at.stride = layout->stride;
    if (made->dents) {
        made->dents->at[0] = made->at;
        made->dents->space[0] = space;
        if (before) {
            made->dents->at[1] = before->at[0];
            made->dents->space[1] = before->space[0];
            made->dents->spare_since = g.frames;
        }
    }
    s_mesh_stats.made++;
    return 1;
}

static void eng_mesh_stats(void)
{
    static int on = -1;
    static u32 last;
    if (on < 0) { const char* e = getenv("PS3RECOMP_ENG_MESH_STATS"); on = e && *e == '1'; }
    if (!on || g.frames - last < 300u) return;
    fprintf(stderr, "[rsx engine] meshes: %u draws in %u frames, %u made, %u changed, %u with new dents, %u with bones, %u too late for them, %u failed, %u kept (%llu MB), %u resets\n",
            s_mesh_stats.draws, g.frames - last, s_mesh_stats.made, s_mesh_stats.changed, s_mesh_stats.dented, s_mesh_stats.skinned, s_mesh_stats.late, s_mesh_stats.failed,
            s_mesh_count, (unsigned long long)(s_mesh_stats.bytes >> 20), s_mesh_stats.resets);
    s_mesh_stats.draws = s_mesh_stats.made = s_mesh_stats.changed = s_mesh_stats.dented = s_mesh_stats.failed = 0;
    s_mesh_stats.skinned = s_mesh_stats.late = 0;
    last = g.frames;
}

/* Finds or makes the mesh the registers describe, for s_mesh_draw. 0: it cannot be drawn. */
static int eng_mesh_find(const rsx_vertex_layout_plan* layout)
{
    const rsx_draw_backend* const be = eng_backend();
    const u32 offset = rsx_dsp_reg(&g.rsx, RSX_DSP_MESH_LIST), bytes = rsx_dsp_reg(&g.rsx, RSX_DSP_MESH_BYTES);
    const u32 vertices = rsx_dsp_reg(&g.rsx, RSX_DSP_MESH_VERTICES);
    const u32 indices = rsx_dsp_reg(&g.rsx, RSX_DSP_MESH_DRAW) / 3u * 3u;
    eng_mesh_stats();
    s_mesh_stats.draws++;
    if (!be->mesh_space || !be->draw_mesh || !be->mesh_reset || !layout->stride ||
        !vertices || vertices > ENG_MESH_MOST || !indices || indices > ENG_MESH_MOST) return 0;
    const u8* const list = eng_guest_ptr(NULL, RSX_LOCATION_MAIN, offset, bytes);
    if (!list) return 0;
    if (!s_meshes) s_meshes = (eng_mesh*)calloc(ENG_MESH_TABLE, sizeof *s_meshes);
    if (!s_meshes) return 0;

    u64 key = eng_mesh_mix(eng_mesh_mix(offset, (u64)bytes << 32 | vertices), (u64)indices << 32 | layout->mask);
    key = eng_mesh_mix(key, (u64)rsx_dsp_vertex_data_base_offset(&g.rsx) << 32 | rsx_dsp_vertex_data_base_index(&g.rsx));
    key = eng_mesh_mix(key, rsx_dsp_reg(&g.rsx, 0x1FC0u));   /* FREQUENCY_DIVIDER_OPERATION */
    const u32 packed = rsx_dsp_reg(&g.rsx, RSX_DSP_MESH_PACKED);
    if (packed) {
        key = eng_mesh_mix(key, (u64)packed << 32 | rsx_dsp_reg(&g.rsx, RSX_DSP_MESH_PACKED + 4u));
        key = eng_mesh_mix(key, (u64)rsx_dsp_reg(&g.rsx, RSX_DSP_MESH_PACKED + 8u) << 32 |
                                rsx_dsp_reg(&g.rsx, RSX_DSP_MESH_PACKED + 12u));
    }
    /* not the level a mesh is mirrored at: that is for each draw */
    if (rsx_dsp_reg(&g.rsx, RSX_DSP_MESH_MIRROR))
        key = eng_mesh_mix(key, 1ull << 32 | rsx_dsp_reg(&g.rsx, RSX_DSP_MESH_MIRROR + 8u));
    /* of the dents only which car's they are: with new ones it is the same mesh, made again */
    const u32 dents = rsx_dsp_reg(&g.rsx, RSX_DSP_MESH_DENTS);
    if (dents) key = eng_mesh_mix(key, 2ull << 32 | dents);
    /* and not the bones, which are for each draw */
    const u32 bone_count = rsx_dsp_reg(&g.rsx, RSX_DSP_MESH_SKIN);
    if (bone_count) key = eng_mesh_mix(key, 3ull << 32 | rsx_dsp_reg(&g.rsx, RSX_DSP_MESH_SKIN + 8u));
    for (u32 slot = 0; slot < layout->count; slot++) {
        const u32 attr = layout->attrs[slot], format = rsx_dsp_reg(&g.rsx, 0x1740u + attr * 4u);
        key = eng_mesh_mix(key, (u64)format << 32 | rsx_dsp_reg(&g.rsx, 0x1680u + attr * 4u));
        if (!(format >> 4 & 15u) || !(format >> 8 & 0xFFu)) {
            u64 constant[2];
            float value[4];
            rsx_vertex_fetch_default(&g.rsx, attr, value);
            memcpy(constant, value, sizeof constant);
            key = eng_mesh_mix(eng_mesh_mix(key, constant[0]), constant[1]);
        }
    }
    key |= 1u;

    if (s_mesh_count > ENG_MESH_TABLE / 4u * 3u)   /* too full to search: the room is lost until a reset */
        eng_mesh_forget();
    u32 at = (u32)(key >> 20) & (ENG_MESH_TABLE - 1u);
    while (s_meshes[at].key && s_meshes[at].key != key) at = (at + 1u) & (ENG_MESH_TABLE - 1u);
    eng_mesh* mesh = &s_meshes[at];
    /* one not drawn for a while is compared at once: much may have been loaded since */
    const int rests = g.frames - mesh->since > ENG_MESH_SETTLED && g.frames - mesh->looked < ENG_MESH_REST &&
        ((g.frames + at) & (ENG_MESH_REST - 1u)) != 0 && !g_rsx_mesh_rest_off;
    if (mesh->key && mesh->looked != g.frames && !rests) {
        const int all = ((g.frames + at) & (ENG_MESH_FULL_EVERY - 1u)) == 0;
        const u64 sample = eng_mesh_hash(layout, list, bytes, vertices, 0);
        if (sample != mesh->sample || (all && eng_mesh_hash(layout, list, bytes, vertices, 1) != mesh->content)) {
            s_mesh_stats.changed++;
            mesh->sample = 0;
        }
        mesh->looked = g.frames;
    }
    if (mesh->key && mesh->sample && dents && (!mesh->dents || mesh->dents->state != rsx_dsp_reg(&g.rsx, RSX_DSP_MESH_DENTS + 4u))) {
        s_mesh_stats.dented++;
        mesh->sample = 0;
    }
    if (!mesh->key || !mesh->sample) {
        eng_mesh made;
        const u32 resets = s_mesh_stats.resets;
        if (!eng_mesh_make(layout, list, bytes, vertices, indices, mesh->key ? mesh : NULL, &made)) { s_mesh_stats.failed++; return 0; }
        if (resets != s_mesh_stats.resets)   /* the table is empty now: its first place will do */
            mesh = &s_meshes[(u32)(key >> 20) & (ENG_MESH_TABLE - 1u)];
        if (!mesh->key) s_mesh_count++;
        if (mesh->mirror || mesh->skin) {
            rsx_queue_drain();   /* a draw handed over already may still read them */
            free(mesh->mirror);
            free(mesh->skin);
        }
        free(mesh->dents);   /* of this thread alone */
        mesh->mirror = made.mirror;
        mesh->skin = made.skin;
        mesh->dents = made.dents;
        mesh->key = key;
        mesh->sample = eng_mesh_hash(layout, list, bytes, vertices, 0);
        mesh->content = eng_mesh_hash(layout, list, bytes, vertices, 1);
        mesh->looked = mesh->since = g.frames;
        mesh->at = made.at;
    }
    s_mesh_draw = mesh->at;
    memset(&s_mesh_motion, 0, sizeof s_mesh_motion);
    s_mesh_motion.mirror = mesh->mirror;
    const u32 level = rsx_dsp_reg(&g.rsx, RSX_DSP_MESH_MIRROR + 4u);
    memcpy(&s_mesh_motion.level, &level, sizeof level);
    if (mesh->skin) {
        s_mesh_stats.skinned++;
        s_mesh_motion.skin = mesh->skin;
        s_mesh_motion.bones = mesh->skin->bones <= bone_count ? eng_bones(rsx_dsp_reg(&g.rsx, RSX_DSP_MESH_SKIN + 4u)) : NULL;
        if (!s_mesh_motion.bones) { s_mesh_stats.late++; return 0; }
    }
    return 1;
}

/* A queue slot for the mesh eng_mesh_find has just found, as eng_ready_prepare. */
static eng_later* eng_mesh_prepare(void)
{
    if (!eng_later_records()) return NULL;
    eng_later* job = (eng_later*)rsx_queue_slot();
    job->mesh = s_mesh_draw;
    job->motion = s_mesh_motion;
    job->is_mesh = 1;
    job->record = 1;
    job->ready = 1;
    job->clear_first = 0;
    return job;
}

static void sink_end(void* user, const rsx_dispatch* r);

/* RSX_DSP_MESH_DRAW: a draw like any other but for where its geometry comes from */
static void sink_mesh(void* user, const rsx_dispatch* r)
{
    if (!g.ready) return;
    const u32 primitive = g.rsx.current_primitive;
    dc_reset();
    dc.inline_dropped_at_begin = r->inline_dropped;
    dc.n_packets = 1;
    dc.mesh = 1;
    g.rsx.current_primitive = RSX_PRIMITIVE_TRIANGLES;
    sink_end(user, r);
    g.rsx.current_primitive = primitive;
    dc.mesh = 0;
}


static void sink_end(void* user, const rsx_dispatch* r)
{
#ifdef RSX_DRAW_ENGINE_TEXTURE_DECODE_TEST
    /* Reproduce the measured fork's existing within-draw-only memo as a
     * second baseline, without changing normal builds. */
    if (s_texture_decode_bypass == 2) g.decoded_textures_valid = 0;
#endif
    (void)user; (void)r;
    if (!g.ready) return;
    if (g_rsx_draw_slow) ps3_hold(g_rsx_draw_slow);
    s_draw_programs.valid = 0;       /* mnc: a new draw, its programs are looked up once */
    s_draw_programs.vp_facts = NULL;
    if (!dc.n_packets || !dc.fetch_ok) { eng_drop_note(ENG_DROP_NOPACKETS); return; }   /* mnc: drop stats */
    eng_arena_reset();
    /* Mixed geometry sources have no defined concatenation here. Reject the
     * whole group instead of drawing partial/misordered geometry. */
    if (dc.n_immediate && (dc.n_arr || dc.n_idx || dc.inl_bytes ||
                          r->inline_dropped != dc.inline_dropped_at_begin)) { eng_drop_note(ENG_DROP_MIXED); return; }

    const u32 prim = g.rsx.current_primitive;
    /* Everything that becomes triangles -- lists, strips, fans, quads, quad
     * strips and polygons -- is REBUILT into one triangle list through an
     * index buffer. A host strip topology cannot express a restart cut, which
     * is the whole reason the reference engine rebuilds them, and rebuilding
     * is also what lets repeated references share an uploaded vertex. Points
     * and lines pass through as the guest issued them, and anything left that
     * would need an expansion this engine does not have is dropped rather
     * than drawn as something else. */
    rsx_topology topology = RSX_TOPOLOGY_TRIANGLES;
    int scratch = 0;
    const int rebuild = eng_topology_rebuild(prim, 0, &scratch) != 0;
    if (!rebuild) {
        if (rsx_primitive_needs_expansion(prim)) { eng_drop_note(ENG_DROP_TOPOLOGY); return; }
        topology = rsx_primitive_topology(prim);
        if (topology == RSX_TOPOLOGY_UNSUPPORTED) { eng_drop_note(ENG_DROP_TOPOLOGY); return; }
    }

    u32 targets[RSX_BE_MAX_COLOR_TARGETS];
    const u32 n_targets = eng_current_target_set(targets);
    if (!n_targets) { eng_drop_note(ENG_DROP_NOTARGET); return; }
    const u32 target = targets[0];
    /* mnc: decoded with the draw before, when nothing of it changed since (eng_state_now) */
    const rsx_dsp_surface* const sf = &s_state.surface;

    /* An empty scissor (eng_scissor_rect: a written zero width or height, or
     * one wholly outside the target) draws nothing. The backend reads a zero
     * rectangle as "no scissor", so the draw is dropped here, before the
     * vertices are fetched or any texture is bound (a draw that samples its own
     * target would copy the whole target first). Not counted in guest_draws:
     * it drew nothing. */
    {
        u32 sc[4];
        eng_draw_scissor(sf, g.surfaces[target].w, g.surfaces[target].h, sc);   /* mnc: clip origin */
        if (!sc[2] || !sc[3]) { eng_drop_note(ENG_DROP_SCISSOR); return; }
    }

    const rsx_vertex_layout_plan* const layout = eng_vertex_layout();
    /* mnc: a draw that can be read later gets its place at the end, from the backend; any other
     * is read now, and its outcome looked at there */
    eng_later* later;
    if (dc.mesh) {
        if (!eng_mesh_find(layout)) { eng_drop_note(ENG_DROP_FETCH); return; }
        later = eng_mesh_prepare();
    } else if (!(later = eng_later_prepare(layout, prim, rebuild))) {
        eng_geometry_build(layout, prim, rebuild);
        later = eng_ready_prepare();
    }

    const rsx_be_render_state* const rs = &s_state.render;
    const rsx_dsp_viewport* const vp = &s_state.viewport;
    const u32 zslot = eng_current_zdepth();

    /* A guest program pair that will not translate has no fallback: the draw
     * is dropped, as the reference engine drops it. Substituting the built-in
     * program would draw the geometry in the wrong colours, which is harder to
     * see than a missing object and hides the translation failure. */
    int pipeline_is_fixed = 1;
    u32 tex_used = 0;
    u64 fp_hash = 0;
    const eng_pipeline* pipeline_entry = NULL;
    eng_depth_bounds_prepare(zslot, rs, targets, n_targets);
    const u32 pipeline = eng_pipeline_get(layout, rs,
                                          eng_surface_format(sf->color_format),
                                          n_targets, topology, &pipeline_is_fixed, &tex_used,
                                          &fp_hash, &pipeline_entry);
    if (!pipeline) { eng_drop_note(ENG_DROP_PIPELINE); return; }
    if (fp_hash && eng_debug_fp(fp_hash, pipeline)) { eng_drop_note(ENG_DROP_DEBUGFP); return; }

    /* Textures before any pipeline or target binding: a cache refresh can
     * replace a resource, and the backend is free to submit while doing it. */
    /* mnc: all the draw binds is put together in one place: the queue slot of a draw that is
     * recorded later, or here */
    const u32 nslots = g.fp_constants.count ? g.fp_constants.count : 1u;
    /* + fp_dbounds after fp_alpha for a depth-bounded draw. */
    const u32 fp_bytes = (nslots + (s_dbz.unit ? 2u : 1u)) * 16u;
    if (later && fp_bytes > sizeof later->fp) {
        if (later->ready) later = NULL;
        else later->record = 0;
    }
    const int record = later && later->record;
    static eng_draw_state s_now;
    eng_draw_state* const d = record ? &later->state : &s_now;
    u32* const textures = d->textures;
    rsx_be_sampler_desc* const samplers = d->samplers;
    u32* const vtextures = d->vtextures;
    rsx_be_sampler_desc* const vsamplers = d->vsamplers;
    memset(d->textures, 0, sizeof d->textures);
    memset(d->samplers, 0, sizeof d->samplers);
    memset(d->vtextures, 0, sizeof d->vtextures);
    memset(d->vsamplers, 0, sizeof d->vsamplers);
    /* The depth-bounds copy's unit is not the guest's: its texture state,
     * whatever an earlier draw left there, is not resolved. */
    const u32 dbz_bit = s_dbz.unit ? 1u << (s_dbz.unit - 1u) : 0u;
    u32 tex_mask = sink_bind_textures(targets, n_targets, zslot, tex_used & ~dbz_bit,
                                      textures, samplers);
    if (tex_mask == ENG_INVALID) { eng_drop_note(ENG_DROP_TEXTURE); return; }
    if (dbz_bit && (tex_used & dbz_bit)) {
        textures[s_dbz.unit - 1u] = s_dbz.copy;
        memset(&samplers[s_dbz.unit - 1u], 0, sizeof samplers[0]);
        tex_mask |= dbz_bit;
    }
    /* mnc: not those the program does not read: a title leaves units on for the draws after it */
    const eng_vp_memo* const vp_facts = s_draw_programs.vp_facts;
    const u32 vtex_mask = sink_bind_vertex_textures(eng_vtex_mask() & (vp_facts ? vp_facts->texture_units : ~0u),
                                                    vtextures, vsamplers);

    /* The transform constant block, then the viewport epilogue the vertex
     * program's tail multiplies by: RSX window coordinates mapped into the
     * host's clip space (rsx_live_draw.c:6143-6156). */
    const float W = sf->clip_w ? (float)sf->clip_w : (float)g.width;
    const float H = sf->clip_h ? (float)sf->clip_h : (float)g.height;
    /* The guest viewport is in pixels; an antialiased surface's clip is in
     * samples (aa_sx x aa_sy per pixel), so map NDC over the pixel extent. */
    const float Wv = W / (float)sf->aa_sx;
    const float Hv = H / (float)sf->aa_sy;
    float xf[8] = { 1, 1, 1, 0, 0, 0, 0, 0 };
    if (vp->scale[0] != 0.0f || vp->translate[0] != 0.0f) {
        xf[0] = vp->scale[0] / (Wv * 0.5f);
        xf[1] = -(vp->scale[1] / (Hv * 0.5f));
        xf[2] = vp->scale[2];
        xf[4] = (vp->translate[0] - Wv * 0.5f) / (Wv * 0.5f);
        xf[5] = -((vp->translate[1] - Hv * 0.5f) / (Hv * 0.5f));
        xf[6] = vp->translate[2];
    }
    /* mnc: only the rows the vertex program can read, when the backend takes a block
     * like that (bind_vs_constants_runs). The whole block is 8 KB; it was copied here, by
     * the backend into its own copy and again into the draw's slice of a mapped buffer,
     * for every draw: with Midnight Club LA's thousands of draws a frame that was a tenth
     * of the RSX thread's time. Its programs name 1 to 41 rows, at both ends of the block
     * (row 467 is in most of them); about one in twenty can reach any row. */
    const int vs_runs = g.be->bind_vs_constants_runs && !g_rsx_vs_constant_runs_off &&
        pipeline_entry && !(pipeline_entry->n_vp_runs == 1u &&
                            pipeline_entry->vp_runs[0].count == RSX_DSP_NUM_CONSTANTS);
    u8* const vp_cb = record ? later->vs : g.vp_cb;
    if (vs_runs) {
        for (u32 i = 0; i < pipeline_entry->n_vp_runs; i++) {
            const rsx_be_constant_run* run = &pipeline_entry->vp_runs[i];
            memcpy(vp_cb + run->first * 16u, g.rsx.constants[run->first], run->count * 16u);
        }
    } else {
        memcpy(vp_cb, g.rsx.constants, RSX_DSP_NUM_CONSTANTS * 16u);
    }
    memcpy(vp_cb + RSX_DSP_NUM_CONSTANTS * 16u, xf, sizeof xf);
    {
        float ps[RSX_VP_POINT_SIZE_ROW_FLOATS];
        eng_point_row(ps);
        memcpy(vp_cb + (RSX_DSP_NUM_CONSTANTS + 2) * 16u, ps, sizeof ps);
    }

    /* The buffered fragment constants, then fp_alpha: the layout
     * rsx_fp_decompile_buffered_ex compiled the shader against. */
    if (g.fp_cb_cap < fp_bytes) {
        u8* n = (u8*)realloc(g.fp_cb, fp_bytes);
        if (!n) return;
        g.fp_cb = n;
        g.fp_cb_cap = fp_bytes;
    }
    u8* const fp_cb = record ? later->fp : g.fp_cb;
    memset(fp_cb, 0, fp_bytes);
    if (g.fp_constants.count)
        memcpy(fp_cb, g.fp_constants.values, g.fp_constants.count * 16u);
    { float* alpha = (float*)(void*)(fp_cb + nslots * 16u);
      alpha[0] = rsx_fp_alpha_ref(rs->alpha_ref_raw, rs->alpha_ref_format);
      /* Window convention for WPOS (rsx_fp_decompiler.c, _rsx_wpos): SET_SHADER_WINDOW
       * height in bits 0-11, origin (1 = BOTTOM) in 12-15, pixel centers (1 = INTEGER)
       * in 16-19. */
      const u32 win = rsx_dsp_reg(&g.rsx, 0x1D88);
      alpha[1] = ((win >> 12) & 0xFu) ? (float)(win & 0xFFFu) : 0.0f;
      /* mnc: 8 less for INTEGER centers, plus the factor from left to right */
      alpha[2] = (((win >> 16) & 0xFu) ? -8.0f : 0.0f) + g.surfaces[targets[0]].wpos_factor[0];
      alpha[3] = g.surfaces[targets[0]].wpos_factor[1];
      if (s_dbz.unit) { alpha[4] = s_dbz.mn; alpha[5] = s_dbz.mx; alpha[6] = alpha[7] = 0.0f; } }

    pd_note(targets, n_targets, zslot, rs, pipeline, tex_mask);

    /* The depth attachment is cleared the first time it is bound, so a title
     * that never clears its shadow zeta still tests against something. */
    const u32 depth_handle = (zslot != ENG_INVALID) ? g.zdepths[zslot].handle : 0;
    if (zslot != ENG_INVALID && !g.zdepths[zslot].cleared) {
        const eng_clear first = { .kind = ENG_CLEAR_DEPTH, .target = depth_handle,
                                  .flags = RSX_BE_CLEAR_DEPTH | RSX_BE_CLEAR_STENCIL, .depth = 1.0f };
        if (record) {   /* mnc: with the draw: its slot is being filled, so no other can be taken */
            later->clear = first;
            later->clear_first = 1;
        } else {
            const rsx_draw_backend* now = eng_backend();
            if (s_backend) eng_guard_wait("clear");
            now->clear_depth_stencil(now->user, first.target, first.flags, first.depth, first.stencil);
        }
        g.zdepths[zslot].cleared = 1;
        g.zdepths[zslot].had_write = 0;
    }

    for (u32 i = 0; i < n_targets; i++) d->targets[i] = g.surfaces[targets[i]].handle;
    d->n_targets = n_targets;
    d->depth = depth_handle;
    d->pipeline = pipeline;
    d->topology = topology;
    d->vs = vp_cb;
    d->n_vs_runs = vs_runs ? pipeline_entry->n_vp_runs : ENG_VS_WHOLE;
    if (vs_runs) memcpy(d->vs_runs, pipeline_entry->vp_runs, pipeline_entry->n_vp_runs * sizeof d->vs_runs[0]);
    d->fp = fp_cb;
    d->fp_bytes = fp_bytes;
    d->tex_mask = tex_mask;
    d->vtex_mask = vtex_mask;
    /* mnc: placed at the surface clip origin (eng_clip_extent) */
    d->viewport[0] = (float)sf->clip_x;
    d->viewport[1] = (float)sf->clip_y;
    d->viewport[2] = W;
    d->viewport[3] = H;
    eng_draw_scissor(sf, g.surfaces[target].w, g.surfaces[target].h, d->scissor);
    /* Dynamic, and deliberately outside the pipeline key. */
    d->stencil_ref = rsx_dsp_reg(&g.rsx, M_STENCIL_FUNC_REF) & 0xFFu;
    /* The bounds too: a deferred renderer moves them between its light and
     * sky passes without changing anything else. Raw floats, as written. */
    if (g.be->set_depth_bounds) {
        const u32 lo = rsx_dsp_reg(&g.rsx, M_DEPTH_BOUNDS_MIN);
        const u32 hi = rsx_dsp_reg(&g.rsx, M_DEPTH_BOUNDS_MAX);
        memcpy(&d->depth_bounds[0], &lo, sizeof lo);
        memcpy(&d->depth_bounds[1], &hi, sizeof hi);
    }
    /* And the blend constant, which the CONSTANT_COLOR / CONSTANT_ALPHA
     * factors multiply by: A8R8G8B8 in SET_BLEND_COLOR, or on a half-float
     * target 16 bits a channel, R and G there and B and A in _COLOR2. A title
     * fades decals and weights its bloom passes with it. */
    if (g.be->set_blend_color) {
        const u32 c  = rsx_dsp_reg(&g.rsx, M_BLEND_COLOR);
        const u32 c2 = rsx_dsp_reg(&g.rsx, M_BLEND_COLOR2);
        float* const k = d->blend;
        if (rs->rt_fp16) {
            k[0] = (float)(c & 0xFFFFu) / 65535.0f;  k[1] = (float)(c >> 16) / 65535.0f;
            k[2] = (float)(c2 & 0xFFFFu) / 65535.0f; k[3] = (float)(c2 >> 16) / 65535.0f;
        } else {
            k[0] = (float)((c >> 16) & 0xFFu) / 255.0f; k[1] = (float)((c >> 8) & 0xFFu) / 255.0f;
            k[2] = (float)(c & 0xFFu) / 255.0f;         k[3] = (float)(c >> 24) / 255.0f;
        }
    }

    /* Polygon offset: dynamic state, like the stencil reference. The
     * enable that applies is the one for what the primitive rasterises as. */
    if (g.be->set_depth_bias) {
        float slope = 0.0f, units = 0.0f;
        const u32 en = topology == RSX_TOPOLOGY_POINTS ? M_POLY_OFFSET_POINT
                     : (topology == RSX_TOPOLOGY_LINES || topology == RSX_TOPOLOGY_LINE_STRIP)
                       ? M_POLY_OFFSET_LINE : M_POLY_OFFSET_FILL;
        if (eng_poly_offset_on() && (rsx_dsp_reg(&g.rsx, en) & 1u)) {
            const u32 f = rsx_dsp_reg(&g.rsx, M_POLY_OFFSET_FACTOR);
            const u32 b = rsx_dsp_reg(&g.rsx, M_POLY_OFFSET_BIAS);
            memcpy(&slope, &f, sizeof slope);
            memcpy(&units, &b, sizeof units);
            if (slope != slope) slope = 0.0f;   /* NaN */
            if (units != units) units = 0.0f;
            if (s_polygon_slope) slope = s_polygon_slope(slope, sf->clip_x, sf->clip_y, sf->clip_w, sf->clip_h);   /* mnc */
        }
        d->bias_slope = slope;
        d->bias_units = units;
        /* SURFACE_FORMAT depth: 1 Z16, 2 Z24S8 */
        d->bias_depth_bits = sf->depth_format == 1u ? 16u : 24u;
    }

    /* mnc: the vertices and indices: later, or read already; and the recording too, or now, once
     * the draws handed over before this one are recorded */
    const rsx_draw_backend* const be = eng_backend();
    if (!later && !dc.mesh && s_geometry.drop != ENG_DROP_COUNT) { eng_drop_note(s_geometry.drop); return; }
    if (!record) {
        if (s_backend) eng_guard_wait("draw");
        eng_draw_state_bind(be, d);
    }
    if (later && !record && !be->draw_later(be->user, topology, later->max_vertices, layout->stride,
                                             later->index_count, &later->space)) {
        eng_now(ENG_NOW_BACKEND);
        later = NULL;
        eng_geometry_build(layout, prim, rebuild);
    }
    if (later) {
        if (!later->ready) eng_now(ENG_NOW_LATER);
        if (record || later->space.vertices) rsx_queue_post(eng_later_run);
        if (record) rsx_queue_mark();
    } else if (dc.mesh) {
        rsx_be_vertex_space space;
        if (eng_mesh_record(be, &s_mesh_draw, &s_mesh_motion, &space)) eng_mesh_move(&s_mesh_draw, &s_mesh_motion, (u8*)space.vertices);
    } else {
        if (s_geometry.drop != ENG_DROP_COUNT) { eng_drop_note(s_geometry.drop); return; }
        be->draw(be->user, topology, s_geometry.vertices, s_geometry.vertex_count, layout->stride,
                   s_geometry.indices, s_geometry.index_count);
    }
    /* Counted only when the draw ran the guest's OWN programs, which is what
     * the test hook means: a draw through the built-in pair is a draw, not
     * evidence that the decompile-translate-compile path worked. */
    if (!pipeline_is_fixed) g.guest_draws++;
    eng_drop_note(ENG_DROP_DRAWN);   /* mnc: drop stats */

    if (rs->color_mask) eng_surfaces_wrote(targets, n_targets);
    if (zslot != ENG_INVALID && rs->depth_test && rs->depth_write) {
        g.zdepths[zslot].had_write = 1;
        eng_zdepth_wrote(zslot, sf);
    }
}

/* mnc: the colour a CLEAR_SURFACE writes, as host R,G,B,A. CLEAR_COLOR_VALUE is laid out as a
 * pixel of the colour target: the RSX stores the word as it stands, so a 16-bit R5G6B5 target
 * takes its low 16 bits, red in the top five. Read as A8R8G8B8 instead, 0x0000FFFF (white) came
 * out as red 0, green 1, blue 1.
 * Midnight Club LA makes its stand-in textures this way at start-up: 8x8 R5G6B5 targets cleared
 * once with 0xFFFF (white, at 0x03634000), 0x7BEF (mid grey, 0x03633000) and 0 (black). The
 * white one is bound as the road's shadow term whenever the sun casts no shadow (night), and
 * the road shader reads its red: the ground inside the shadow volume around the car turned
 * black, a hard-edged dark box.
 * The 32-bit layouts are decoded as before. */
#define ENG_SURFACE_FMT_R5G6B5 0x03u   /* CELL_GCM_SURFACE_R5G6B5 */
static void eng_clear_color_rgba(u32 color_format, u32 value, float rgba[4])
{
    if ((color_format & 0x1Fu) == ENG_SURFACE_FMT_R5G6B5) {
        rgba[0] = (float)((value >> 11) & 0x1Fu) / 31.0f;
        rgba[1] = (float)((value >>  5) & 0x3Fu) / 63.0f;
        rgba[2] = (float)( value        & 0x1Fu) / 31.0f;
        rgba[3] = 1.0f;   /* no alpha in the format: a texture read of it gives one */
        return;
    }
    rgba[0] = (float)((value >> 16) & 0xFF) / 255.0f;
    rgba[1] = (float)((value >>  8) & 0xFF) / 255.0f;
    rgba[2] = (float)( value        & 0xFF) / 255.0f;
    rgba[3] = (float)((value >> 24) & 0xFF) / 255.0f;
}

static void sink_clear(void* user, const rsx_dispatch* r, u32 mask)
{
    (void)user; (void)r;
    if (!g.ready) return;
    u32 targets[RSX_BE_MAX_COLOR_TARGETS];
    const u32 n_targets = eng_current_target_set(targets);
    if (!n_targets) return;
    eng_pass_note(targets, n_targets);
    if (pd_capturing()) {
        rsx_dsp_surface zs;
        rsx_dsp_get_surface(&g.rsx, &zs);
        pd_note(targets, n_targets,
                eng_zdepth_get(&zs),
                NULL, 0, 0);
    }

    rsx_dsp_surface sf;
    rsx_dsp_get_surface(&g.rsx, &sf);
    if (mask & (RSX_CLEAR_COLOR_R | RSX_CLEAR_COLOR_G |
                RSX_CLEAR_COLOR_B | RSX_CLEAR_COLOR_A)) {
        float rgba[4];
        eng_clear_color_rgba(sf.color_format, rsx_dsp_clear_color(&g.rsx), rgba);
        /* Every target the set names, not only A: a deferred pass clears its
         * whole G-buffer in one CLEAR_SURFACE, and B, C and D would otherwise
         * keep whatever the last frame left in them. Each only where the
         * clip and the scissor let the clear through (eng_clear_rect). */
        int wrote = 0;
        for (u32 i = 0; i < n_targets; i++) {
            const eng_surface* s = &g.surfaces[targets[i]];
            u32 rc[4];
            const int part = eng_clear_rect(&sf, s->w, s->h, rc);
            if (!part) continue;
            if (part == 2 && g.be->clear_color_rect) {
                eng_log_rect_clear("colour", rc, s->w, s->h);
                g.be->clear_color_rect(g.be->user, s->handle, rgba,
                                       rc[0], rc[1], rc[2], rc[3]);
            } else
                g.be->clear_color(g.be->user, s->handle, rgba);
            wrote = 1;
            g.surfaces[targets[i]].feedback_pass = 0;   /* its content was replaced */
        }
        if (wrote) eng_surfaces_wrote(targets, n_targets);
    }
    if (mask & (RSX_CLEAR_DEPTH | RSX_CLEAR_STENCIL)) {
        const u32 zslot = eng_zdepth_get(&sf);
        if (zslot == ENG_INVALID) return;
        /* A depth target is at least the canvas (eng_zdepth_get), so a
         * shadow map's clip is smaller than it all the same; a clear that
         * covers everything the zeta was ever bound with is a whole clear,
         * which the backend folds into the next pass. */
        const eng_zdepth* z = &g.zdepths[zslot];
        u32 rc[4];
        int part = eng_clear_rect(&sf, z->w, z->h, rc);
        if (!part) return;
        /* mnc: a target kept apart is an atlas whose tiles are cleared one by one: the clip is the
         * tile, and the tiles beside it stay (eng_clear_rect takes the first tile's for a whole clear) */
        if (part == 1 && z->apart && (sf.clip_w < z->ext_w || sf.clip_h < z->ext_h)) {
            rc[2] = sf.clip_w;
            rc[3] = sf.clip_h;
            part = 2;
        }
        const int partial = part == 2 && g.be->clear_depth_stencil_rect &&
                            !(rc[0] == 0 && rc[1] == 0 &&
                              rc[2] >= z->ext_w && rc[3] >= z->ext_h);
        u32 flags = 0;
        if (mask & RSX_CLEAR_DEPTH)   flags |= RSX_BE_CLEAR_DEPTH;
        if (mask & RSX_CLEAR_STENCIL) flags |= RSX_BE_CLEAR_STENCIL;
        /* ZSTENCIL_CLEAR_VALUE is laid out as the zeta is: depth24 << 8 |
         * stencil8 for Z24S8, a bare depth16 for Z16 (SURFACE_FORMAT depth
         * field 1). Read as Z24S8, a Z16 surface's 0xFFFF -- its far plane --
         * would clear it to 255/16777215, nearly the near plane, and every
         * LESS or LEQUAL draw into it would then fail. The nv40 reset
         * 0xFFFFFF00 seeded by rsx_dispatch_init clears to 1.0 / 0, and the
         * FIFO walker writes it again at every flip, as the RSX does. A 0 is
         * the near plane: a title that sets 0 and never writes the register
         * again gets the far plane back from the next flip, not from here. */
        const u32 zs = rsx_dsp_reg(&g.rsx, M_ZSTENCIL_CLEAR);
        const int z16 = sf.depth_format == 1u;
        const float depth = z16 ? (float)(zs & 0xFFFFu) / 65535.0f
                                : (float)(zs >> 8) / 16777215.0f;
        const u32 handle = g.zdepths[zslot].handle;
        if (partial) {
            eng_log_rect_clear("depth", rc, z->w, z->h);
            /* The rest of a target nothing initialised yet starts as the
             * first bind would leave it (sink_end). */
            if (!g.zdepths[zslot].cleared)
                g.be->clear_depth_stencil(g.be->user, handle,
                                          RSX_BE_CLEAR_DEPTH | RSX_BE_CLEAR_STENCIL,
                                          1.0f, 0);
            g.be->clear_depth_stencil_rect(g.be->user, handle, flags, depth,
                                           z16 ? 0 : (u8)(zs & 0xFFu),
                                           rc[0], rc[1], rc[2], rc[3]);
        } else {
            g.be->clear_depth_stencil(g.be->user, handle, flags,
                                      depth, z16 ? 0 : (u8)(zs & 0xFFu));
        }
        g.zdepths[zslot].cleared = 1;
        if (mask & RSX_CLEAR_DEPTH) {
            /* A clear invalidates the older published depth image; the next
             * texture consumer resolves the newly written pass exactly once.
             * Past a partial clear the rest still holds what was drawn. */
            if (!partial) g.zdepths[zslot].had_write = 0;
            g.zdepths[zslot].snapshot_valid = 0;
            eng_zdepth_wrote(zslot, &sf);
        }
    }
}

/* Resolve a flip's buffer id to a REGISTERED surface rather than whatever is
 * currently bound: the live target at that instant is often an offscreen
 * shadow or post-process surface, and copying it presents black despite the
 * scene's draws having executed (rsx_live_draw.c:7557-7570). */
static u32 eng_present_surface(u32 buffer_id)
{
    if (buffer_id < 8 && g.display_buffers[buffer_id].valid) {
        const eng_display_buffer* d = &g.display_buffers[buffer_id];
        for (u32 i = 0; i < g.n_surfaces; i++)
            if (g.surfaces[i].handle && g.surfaces[i].location == d->location &&
                g.surfaces[i].offset == d->offset)
                return i;
    }
    return eng_current_surface();
}

/* Per-frame bookkeeping, run from every present once per guest flip: the
 * FIFO flip method (sink_flip), a flip the GCM layer names
 * (rsx_draw_engine_note_flip, the path a title that flips through the host
 * frame clock takes) or a host present of a named buffer each advance
 * s_eng_flip_serial, and a second present of the same flip does not count.
 * With no flip ever noted, every present is a frame. */
static u32 s_eng_flip_serial, s_eng_hooked_serial;
static void eng_frame_hooks(void)
{
    if (s_eng_flip_serial && s_eng_flip_serial == s_eng_hooked_serial) return;
    s_eng_hooked_serial = s_eng_flip_serial;
    eng_dbz_stats_frame();
}

/* mnc: settings changed in a menu (rsx_draw_backend.take_settings). The targets that no longer fit stay
 * where they are, with what is in them, until the title draws into them again. */
static void eng_take_settings(void)
{
    if (!g.be->take_settings || !g.be->target_outdated || !g.be->take_settings(g.be->user)) return;
    for (u32 i = 0; i < g.n_surfaces; i++)
        g.surfaces[i].outdated = g.be->target_outdated(g.be->user, g.surfaces[i].handle);
    for (u32 i = 0; i < g.n_zdepths; i++)
        g.zdepths[i].outdated = g.be->target_outdated(g.be->user, g.zdepths[i].handle);
    s_state.valid = 0;   /* its targets may be among them */
}

static void eng_present(u32 buffer_id)
{
    if (!g.ready) return;
    const u32 target = eng_present_surface(buffer_id);
    if (target == ENG_INVALID) return;
    g.surfaces[target].last_use = g.frames;
    if (getenv("PS3RECOMP_METAL_FRAME_DUMP") && g.frames % 120 == 0) {
        u32 current = eng_current_surface();
        fprintf(stderr, "[rsx capture] frame=%u buffer=%u selected=%u current=%u draws=%u surfaces=%u\n",
                g.frames, buffer_id, target, current, g.guest_draws, g.n_surfaces);
        for (u32 i = 0; i < g.n_surfaces; ++i)
            fprintf(stderr, "[rsx capture] surface %u loc=%u offset=%08X size=%ux%u handle=%u\n",
                    i, g.surfaces[i].location, g.surfaces[i].offset,
                    g.surfaces[i].w, g.surfaces[i].h, g.surfaces[i].handle);
    }
    /* mnc: MNC_FLIP_LOG=<first frame> logs 600 presents from that frame on:
     * (MNC_FLIP_LOG_N to change the count) which display buffer the title flipped, which surface that resolved to,
     * and the draws since the last present. For chasing black frames. */
    {
        static long s_flip_log_from = -2, s_flip_log_count = 600;
        if (s_flip_log_from == -2) {
            const char* e = getenv("MNC_FLIP_LOG");
            const char* n = getenv("MNC_FLIP_LOG_N");   /* how many presents; default 600 */
            s_flip_log_from = e ? atol(e) : -1;
            if (n) s_flip_log_count = atol(n);
        }
        if (s_flip_log_from >= 0 && g.frames >= (u32)s_flip_log_from &&
            g.frames < (u32)(s_flip_log_from + s_flip_log_count)) {
            const int named = buffer_id < 8 && g.display_buffers[buffer_id].valid;
            fprintf(stderr, "[flip] frame=%u buffer=%u named=%d target=%u off=%08X %ux%u draws=%u current=%u\n",
                    g.frames, buffer_id, named, target, g.surfaces[target].offset,
                    g.surfaces[target].w, g.surfaces[target].h, g.guest_draws, eng_current_surface());
        }
    }
    pd_present(target);
    g.last_present_surface = target;
    g.be->present(g.be->user, g.surfaces[target].handle);
    eng_take_settings();   /* mnc */
    g.frames++;
    eng_texture_checks_post();   /* mnc */
    eng_texload_report();
    eng_pipelines_prepare();
    g.pass_serial++;    /* a frame ends every pass: no copy is shared into the next */
    s_dbz_pass_key = 0;   /* a present ends the pass (eng_dbz_pass_note) */
    eng_frame_hooks();
    g.last_guest_draws = g.guest_draws;
    g.guest_draws = 0;
}

/* PS3RECOMP_RSX_SINGLE_PRESENT=1 (opt-in): one present per flip. The engine
 * presents a flip when the FIFO reaches its flip method (sink_flip, the lowest
 * latency). A host frame clock that then calls rsx_draw_engine_present for the
 * same flip only blits and presents the same image again, and with a blocking
 * present holds its thread (often the FIFO thread) for an extra refresh. With
 * the switch, a host present that follows a flip-time present with no newer
 * flip in between is skipped and counted. Host presents with no flip-time
 * present before them still present. Unset, both presents happen as before. */
static int s_single_present = -1;
static int s_flip_presented;
static unsigned long long s_single_present_skipped;
static int eng_single_present(void)
{
    if (s_single_present < 0) {
        const char* e = getenv("PS3RECOMP_RSX_SINGLE_PRESENT");
        s_single_present = e && !strcmp(e, "1");
    }
    return s_single_present;
}

static void sink_flip(void* user, const rsx_dispatch* r, u32 arg)
{
    (void)user; (void)r;
    g.last_flip_buffer = arg & 7u;
    if (s_churn_on) { s_churn_flips++; eng_churn_report(0); }
    s_eng_flip_serial++;
    eng_present(g.last_flip_buffer);
    if (eng_single_present()) s_flip_presented = 1;
}

/* ---- public API ---------------------------------------------------------- */

void rsx_draw_engine_set_backend(const rsx_draw_backend* backend)
{
    rsx_queue_drain();   /* mnc: draws still on their way go to the old one */
    s_backend = NULL;    /* eng_later_on puts the guard table before the new one */
    g.be = backend;
}

void rsx_draw_engine_set_default(int on)
{
    g.default_on = on;
}

int rsx_draw_engine_enabled(void)
{
    static int cached = -1;
    static int env_seen = 0;
    static int env_on = 0;
    if (!env_seen) {
        const char* e = getenv("PS3RECOMP_RSX_ENGINE");
        env_seen = 1;
        if (e && *e) env_on = (strcmp(e, "dispatch") == 0) ? 1 : -1;
    }
    /* The environment is authoritative in both directions; without it the
     * backend's own default decides. Cached after the first backend has
     * registered, so the FIFO walker pays one compare. */
    const int on = env_on > 0 ? 1 : (env_on < 0 ? 0 : g.default_on);
    if (!g.be) return 0;
    if (cached < 0) cached = on;
    return cached;
}

int rsx_draw_engine_init(u32 width, u32 height)
{
    if (!g.be) return -1;
    g.width  = width  ? width  : 1280;
    g.height = height ? height : 720;
    { const char* e = getenv("PS3RECOMP_ENG_TEXHASH_FULL");
      s_texhash_full_always = e && *e && strcmp(e, "0") != 0; }
    { const char* e = getenv("PS3RECOMP_ENG_DEPTH_VIA_GUEST");
      s_depth_via_guest = e && *e && strcmp(e, "0") != 0; }
    { const char* e = getenv("PS3RECOMP_RSX_TARGET_CHURN");
      s_churn_on = e && !strcmp(e, "1");
      const char* texload = getenv("PS3RECOMP_TEXLOAD_LOG_MS");   /* mnc */
      s_texload.limit_ns = texload ? (unsigned long long)(atof(texload) * 1e6) : 0;
      eng_churn_reset(s_churn_on ? eng_churn_now_ns() : 0); }
    g.vp_cb = (u8*)calloc(1, ENG_VP_CB_BYTES);
    if (!g.vp_cb) return -1;
    if (g.be->init && g.be->init(g.be->user, g.width, g.height) != 0) {
        free(g.vp_cb); g.vp_cb = NULL;
        return -1;
    }
    rsx_dispatch_sink sink;
    memset(&sink, 0, sizeof sink);
    sink.clear            = sink_clear;
    sink.begin            = sink_begin;
    sink.end              = sink_end;
    sink.draw_arrays      = sink_draw_arrays;
    sink.draw_index_array = sink_draw_index;
    sink.inline_array     = sink_inline_array;
    sink.immediate_vertex = sink_immediate_vertex;
    sink.flip             = sink_flip;
    sink.mesh             = sink_mesh;   /* mnc */
    rsx_dispatch_init(&g.rsx, &sink);
    g.decoded_textures_valid = 0;
    g.ready = 1;
    eng_pipelines_open();   /* mnc */
    /* Display buffers the title registered before the backend came up. */
    cellGcm_replay_display_buffers_to_engine();
    fprintf(stderr, "[rsx engine] register-file draw engine up (%ux%u)\n",
            g.width, g.height);
    return 0;
}

void rsx_draw_engine_shutdown(void)
{
    if (!g.be) return;
    eng_churn_report(1);
    s_churn_on = 0;
    rsx_pstore_close();   /* mnc */
    if (g.ready && g.be->submit_and_wait)
        g.be->submit_and_wait(g.be->user, RSX_BE_FLUSH_SHUTDOWN);
    for (u32 i = 0; i < g.n_textures; i++)
        if (g.textures[i].handle) g.be->texture_release(g.be->user, g.textures[i].handle);
    for (u32 i = 0; i < g.n_pipelines; i++)
        if (g.pipelines[i].handle) g.be->pipeline_release(g.be->user, g.pipelines[i].handle);
    for (u32 i = 0; i < g.n_surfaces; i++) {
        if (g.surfaces[i].feedback) g.be->texture_release(g.be->user, g.surfaces[i].feedback);
        if (g.surfaces[i].corner) g.be->texture_release(g.be->user, g.surfaces[i].corner);   /* mnc */
        if (g.surfaces[i].handle) g.be->color_target_release(g.be->user, g.surfaces[i].handle);
    }
    for (u32 i = 0; i < g.n_zdepths; i++) {
        if (g.zdepths[i].conv) g.be->texture_release(g.be->user, g.zdepths[i].conv);
        if (g.zdepths[i].dbz_copy) g.be->texture_release(g.be->user, g.zdepths[i].dbz_copy);
        if (g.zdepths[i].handle) g.be->depth_target_release(g.be->user, g.zdepths[i].handle);
    }
    if (g.ready && g.be->shutdown) g.be->shutdown(g.be->user);

    rsx_draw_engine_set_guest_memory(NULL, NULL);
    free(dc.refs); free(dc.cuts); free(dc.verts); free(dc.immediate);
    rsx_vertex_remap_destroy(&dc.ref_remap);
    memset(&dc, 0, sizeof dc);
    free(g.tex_staging); free(g.vp_cb); free(g.fp_cb); free(g.indices);
    const rsx_draw_backend* be = g.be;
    memset(&g, 0, sizeof g);
    s_targets_serial++;   /* mnc: see eng_targets_at */
    memset(s_quick_pipelines, 0, sizeof s_quick_pipelines);   /* mnc */
    memset(s_known_units, 0, sizeof s_known_units);
    s_state.valid = 0;
    g.be = be;
}

/* mnc: a run of FIFO method words for the engine in one call, when it is a transform-constant
 * upload (rsx_dispatch_constant_run). `method` has its subchannel bits on, as for
 * rsx_draw_engine_method; only the subchannels that function strips (below 7) are taken. No
 * texture register lies in the constant window, so there is no decode to invalidate.
 * Returns 1 when the run was taken, 0 when the caller must hand the words over one by one. */
int rsx_draw_engine_constant_run(u32 method, const u8* words, u32 count)
{
    if (!g.ready || method >= 0xE000u) return 0;
    return rsx_dispatch_constant_run(&g.rsx, method & 0x1FFCu, words, count);
}

/* mnc: see rsx_draw_engine.h. No texture register lies in the program window. */
int rsx_draw_engine_program_run(u32 method, const u8* words, u32 count)
{
    return g.ready && rsx_dispatch_program_run(&g.rsx, method, words, count);
}

/* mnc: see rsx_draw_engine.h. Does for each word what rsx_draw_engine_method does: a texture
 * register about to change drops that unit's decoded state, then the register is set. The
 * tests come before the stores here. That gives the same answer: consecutive methods are
 * different registers, and for one register written several times a value differs from the
 * one before it in the run exactly when some value differs from the register's value at the
 * start. */
int rsx_draw_engine_plain_run(u32 method, const u8* words, u32 count, int incrementing)
{
    if (!g.ready || !rsx_dispatch_is_plain_run(method, count, incrementing)) return 0;
    const u32 last_method = incrementing ? method + (count - 1u) * 4u : method;
    /* the registers eng_texture_decode_invalidate watches: 0x1840..0x187C and 0x1A00..0x1BFC */
    if (last_method >= 0x1840u && method < 0x1C00u) {
        for (u32 i = 0; i < count; i++) {
            const u8* const p = words + (size_t)i * 4u;
            const u32 arg = ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
            eng_texture_decode_invalidate(incrementing ? method + i * 4u : method, arg);
        }
    }
    return rsx_dispatch_plain_run(&g.rsx, method, words, count, incrementing);
}

/* mnc: see rsx_draw_engine.h. Those it watches are eng_texture_decode_invalidate's. */
int rsx_draw_engine_method_is_quiet(u32 method)
{
    return rsx_dispatch_is_plain_run(method, 1u, 1) &&
           !((method >= 0x1A00u && method < 0x1C00u) || (method >= 0x1840u && method < 0x1880u));
}

/* mnc: see rsx_draw_engine.h */
struct rsx_dispatch* rsx_draw_engine_registers(void) { return g.ready ? &g.rsx : NULL; }

/* mnc: see rsx_draw_engine.h */
int rsx_draw_engine_inline_run(u32 method, const u8* words, u32 count, int incrementing)
{
    return g.ready && rsx_dispatch_inline_run(&g.rsx, method, words, count, incrementing);
}

void rsx_draw_engine_method(u32 method, u32 arg)
{
    if (!g.ready) return;
    /* The subchannel is a binding slot, not an engine selector, and a title
     * whose SPU-built command lists bind NV4097 elsewhere would otherwise
     * store its state in the wrong register bank.  Standard NV4097 methods
     * (< 0x2000) strip the subchannel with & 0x1FFC.  Driver methods
     * (0xE9xx, 0xEBxx) encode the subchannel bits as part of the address;
     * preserve them with the wider mask. */
    u32 m = (method >= 0xE000u) ? (method & 0xFFFCu) : (method & 0x1FFCu);
    eng_texture_decode_invalidate(m, arg);
    rsx_dispatch_method(&g.rsx, m, arg);
}

void rsx_draw_engine_set_display_buffer(u32 buffer_id, u32 location, u32 offset,
                                        u32 pitch, u32 width, u32 height)
{
    if (buffer_id >= 8) return;
    eng_display_buffer* d = &g.display_buffers[buffer_id];
    d->location = location;
    d->offset = offset;
    d->pitch = pitch;
    d->width = width;
    d->height = height;
    d->valid = width && height;
}

void rsx_draw_engine_flush(void)
{
    if (g.ready && g.be->submit_and_wait)
        g.be->submit_and_wait(g.be->user, RSX_BE_FLUSH_GUEST_REFERENCE);
}

void rsx_draw_engine_present(void)
{
    /* A host that drives the flip itself gets whichever buffer the guest's
     * own last flip named, and display buffer 0 before there has been one:
     * a runner that both consumes 0xE944 and calls here would otherwise
     * re-present a double-buffered title's OTHER scanout. Presenting twice is
     * harmless either way -- the engine never clears the surface, so a second
     * present just blits the same image again (PS3RECOMP_RSX_SINGLE_PRESENT
     * skips it). */
    if (eng_single_present() && s_flip_presented) {
        s_flip_presented = 0;
        if (++s_single_present_skipped % 600ull == 0)
            fprintf(stderr, "[rsx engine] single present: %llu host re-presents skipped\n",
                    s_single_present_skipped);
        return;
    }
    eng_present(g.last_flip_buffer);
}

void rsx_draw_engine_present_buffer(u32 buffer_id)
{
    g.last_flip_buffer = buffer_id & 7u;
    s_eng_flip_serial++;
    eng_present(g.last_flip_buffer);
}

void rsx_draw_engine_note_flip(u32 buffer_id)
{
    g.last_flip_buffer = buffer_id & 7u;
    s_eng_flip_serial++;
}

u32 rsx_draw_engine_guest_draws(void)
{
    return g.last_guest_draws;
}

u32 rsx_draw_engine_readback_center(void)
{
    if (!g.ready || !g.be->readback) return 0;
    const u32 slot = g.last_present_surface;
    if (slot >= g.n_surfaces) return 0;
    const eng_surface* s = &g.surfaces[slot];
    if (!s->handle || s->fmt != RSX_BE_FMT_R8G8B8A8 || !s->w || !s->h) return 0;
    u8 px[4] = { 0, 0, 0, 0 };
    g.be->readback(g.be->user, s->handle, s->w / 2u, s->h / 2u, 1, 1, px, 4);
    /* Decoded rows are R,G,B,A; the guest's own clear colour is A8R8G8B8, and
     * a host comparing the two wants them in the same order. */
    return ((u32)px[3] << 24) | ((u32)px[0] << 16) |
           ((u32)px[1] << 8)  |  (u32)px[2];
}
