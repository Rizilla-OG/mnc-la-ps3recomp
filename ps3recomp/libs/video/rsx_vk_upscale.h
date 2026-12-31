/*
 * mnc: rsx_vk_upscale.h: draws a title's scene with fewer pixels than the screen has and puts the missing
 * ones in with FSR 3.1 (rsx_fsr3.h), for rsx_vulkan_backend.c (the only file that includes this).
 *
 * The title's port says what the scene is (rsx_vulkan_backend_set_scene): the size of its picture, and which
 * vertex constants hold the matrices from an object to the world and to the screen. From there on:
 *
 *   while the scene is drawn   its targets have a scale of their own (vk_up_scale_for). Every draw with a
 *                              camera is shifted by this frame's part of a pixel (vk_up_shift), and the
 *                              camera is worked out from the two matrices of one of them (vk_up_settle_camera).
 *   a draw that puts the       is the moment (vk_up_before_draw): a pass of ours makes depth and motion
 *   scene into the picture     for each pixel from the scene's depth buffer, this frame's camera and the
 *   on show                    last one's; the upscaler runs; and the draw reads its output instead.
 *
 * So the text and dials that a title draws later are never touched. A scene that reaches the screen in
 * another way is shown as it was drawn, without the shift.
 *
 * What moves on its own (cars and their wheels) is drawn once more, into the motion alone: a draw's matrix to
 * the world says where the object is, and the one of the frame before that had the same look nearby says where
 * it was (vk_up_match). The vertices are those of the draw: they stay in the rings of its batch until this one
 * is done too (vk_eb_still_there). Particles have the motion of the world behind them.
 *
 * RSX_VULKAN_UPSCALING_FAST is all of this with one pass of our own in FSR's place (rsx_vk_fast_upscale.h).
 *
 * All of it is recorded into the open batch, in command order, on the thread that records the draws.
 */
#ifndef RSX_VK_UPSCALE_H
#define RSX_VK_UPSCALE_H

#include "rsx_vk_fast_upscale.h"

/* Depth and motion of each pixel. t0 is the scene's depth. The matrix takes a place on the screen with its
 * depth (-1 to 1, 0 to 1) to where the same place of a world that stands still was in the frame before. */
static const char* const kVkUpMotionHLSL =
    "Texture2D<float> up_depth : register(t0);\n"
    "cbuffer PSConstants : register(b1)\n"
    "{\n"
    "    float4 up_before[4];\n"   /* the matrix's rows: the result is x * [0] + y * [1] + depth * [2] + [3] */
    "    float4 up_size;\n"        /* 1 / width, 1 / height, and the shift as a part of the picture */
    "};\n"
    "struct Output { float2 motion : SV_Target0; float depth : SV_Target1; };\n"
    "Output main(float4 pos : SV_Position)\n"
    "{\n"
    "    Output o;\n"
    "    o.depth = up_depth.Load(int3(int2(pos.xy), 0));\n"
    "    const float2 here = pos.xy * up_size.xy - up_size.zw;\n"
    "    const float2 clip = here * 2.0 - 1.0;\n"
    "    const float4 before = clip.x * up_before[0] + clip.y * up_before[1] + o.depth * up_before[2] + up_before[3];\n"
    "    o.motion = before.w > 0.0 ? (before.xy / before.w * 0.5 + 0.5) - here : float2(0.0, 0.0);\n"
    "    return o;\n"
    "}\n";

/* The second pass: an object that moved. In: its vertices, of which only the place is read. */
static const char* const kVkUpMovedVertexHLSL =
    "cbuffer Moved : register(b1)\n"
    "{\n"
    "    float4 mv_screen[4];\n"   /* object to screen, as the title has it */
    "    float4 mv_scale;\n"       /* and what its vertex programs do last */
    "    float4 mv_offset;\n"
    "    float4 mv_before[4];\n"   /* object to screen in the frame before, with that done and y down */
    "};\n"
    "[[vk::push_constant]] cbuffer Draw { float mv_lift; };\n"
    "struct Output { float4 pos : SV_Position; float4 now : TEXCOORD0; float4 before : TEXCOORD1; };\n"
    "Output main(float4 v : TEXCOORD0)\n"
    "{\n"
    "    Output o;\n"
    "    v.z += mv_lift;\n"
    "    const float4 p = v.x * mv_screen[0] + v.y * mv_screen[1] + v.z * mv_screen[2] + v.w * mv_screen[3];\n"
    "    o.pos = float4(p.xyz * mv_scale.xyz + p.w * mv_offset.xyz, p.w);\n"
    "    o.now = o.pos;\n"
    "    o.before = v.x * mv_before[0] + v.y * mv_before[1] + v.z * mv_before[2] + v.w * mv_before[3];\n"
    "    return o;\n"
    "}\n";
static const char* const kVkUpMovedFragmentHLSL =
    "struct Input { float4 pos : SV_Position; float4 now : TEXCOORD0; float4 before : TEXCOORD1; };\n"
    "float2 main(Input i) : SV_Target0\n"
    "{\n"
    "    if (i.before.w <= 0.0) discard;\n"
    "    return (i.before.xy / i.before.w - i.now.xy * float2(1.0, -1.0) / i.now.w) * 0.5;\n"   /* `now` has y up */
    "}\n";

#define VK_UP_FRAMES 8u              /* sets of constants: one for each frame that may be in flight */
#define VK_UP_FAST_PHASES 16u        /* shifts of the scene, one after the other, for the fast upscaler; it remembers
                                      * fewer frames than FSR, so they come round sooner */
enum { VK_UP_PICTURE_FSR, VK_UP_PICTURE_FAST, VK_UP_PICTURE_FAST_2, VK_UP_PICTURES };   /* the fast one makes its two in turn */
#define VK_UP_SLICE_BYTES 256u       /* the largest step a device may ask for */
#define VK_UP_MOVED 1023u            /* objects that can have a motion of their own in a frame */
#define VK_UP_FRAME_BYTES ((VK_UP_MOVED + 1u) * VK_UP_SLICE_BYTES)
#define VK_UP_OBJECTS 4096u          /* objects in a frame, a power of two; more have the world's motion */
#define VK_UP_DRAWS 8192u            /* and their draws */
#define VK_UP_MOVE_DISTANCE 6.0f     /* metres an object may go in a frame and still be the same one */
#define VK_UP_PART_DISTANCE 3.0f     /* metres from a part of a car to another one of it */
#define VK_UP_PART_MISS 0.3f         /* metres it may be off from where that one says it was */
#define VK_UP_CUT_DISTANCE 25.0      /* metres: a camera that went further in a frame was put there */
#define VK_UP_CUT_TURN 0.7           /* the same for the cosine of the angle it turned by */

typedef struct vk_up_view {
    double to_screen[4][4];          /* world to screen, y down; a row vector times this */
    double eye[3];                   /* the camera's place in the world */
    double ahead[3];                 /* its direction, length 1 */
    int    set;
} vk_up_view;

/* An object of the scene in one frame: all draws with the same matrix to the screen. */
typedef struct vk_up_object {
    float screen[4][4];              /* object to screen, as the title has it */
    float lens[2][4];                /* what its vertex programs do to that: scale and offset */
    float world[4][3];               /* object to world. Some programs have no use for it, and then the title
                                      * leaves there what another object had: see vk_up_place */
    u32   target;                    /* what it was drawn into */
    u32   draws;
    u32   look;                      /* the pipelines of its draws, added up: tells it from others in the next frame */
    u32   was;                       /* its number in the frame before + 1, or 0; see vk_up_match */
    int   placed;                    /* it was drawn with the frame's camera, and `world` is right */
    u32   found;                     /* in the later frame: it stands still; or its constants' slice; or 0 */
} vk_up_object;
#define VK_UP_STILL 0xFFFFFFFFu

typedef struct vk_up_objects {
    vk_up_object o[VK_UP_OBJECTS];
    u16          at[VK_UP_OBJECTS * 2u];         /* by the hash of the matrix to the screen: the object + 1 */
    u16          at_place[VK_UP_OBJECTS * 2u];   /* the placed ones by that of the matrix to the world */
    u32          n;
} vk_up_objects;

/* A draw of an object: what it was recorded with. */
typedef struct vk_up_draw {
    VkBuffer     vertices, indices;  /* no indices: the vertices in turn */
    VkDeviceSize first_vertex, first_index;   /* bytes */
    u32          count;
    u32          object, stride;
    u32          batch;              /* s_eb_batch then; 0 = it lies in the memory that stays (s_mesh) */
    float        depth_bias[2];      /* constant, slope */
    float        lift;               /* see vk_up_lift */
} vk_up_draw;

static struct {
    vk_up_objects frame[2];
    u32           now;               /* the one that is being filled; the other is the frame before */
    vk_up_draw    draw[VK_UP_DRAWS];
    u32           draws;
    u32           last;              /* the object of the last draw into the scene + 1 */
    u32           moved, lost;       /* in the last frame: with a motion of their own, and not found before */
    u32           gone;              /* and draws of the former whose vertices are not there any more */
    int           take;              /* the draw that is being recorded is one of the scene's, for vk_up_recorded */
} s_upo;

/* A camera of the frame. The title has more than one: lights have theirs, and a far backdrop too. */
#define VK_UP_CAMERAS 32u
typedef struct vk_up_camera {
    double     clip[4][4];           /* world to screen as the title has it */
    vk_up_view view;                 /* the same with what its vertex programs do last */
    u32        objects;              /* that go with it */
    u32        draws;                /* of those */
    int        exact;                /* taken from an object that lies in the world as it is */
} vk_up_camera;

static struct {
    int                   state;     /* 0 not tried yet, 1 ready, -1 cannot */
    int                   works;     /* the last frame's scene went through the upscaler: draws are shifted */
    VkRenderPass          rp;        /* motion and depth */
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout      pipe_layout;
    VkDescriptorPool      pool;
    VkDescriptorSet       set;
    VkPipeline            pipe;
    vk_buffer             constants; /* a slice for the motion pass and one for each moved object, for every frame */
    u32                   turn;      /* the frame's set of them */
    u32                   recorded[RSX_FSR3_FRAMES], runs;   /* the batches of the last frames, and how many there were */
    VkRenderPass          moved_rp;  /* motion alone, against the scene's depth */
    VkPipeline            moved_pipe[VK_GUEST_ATTRS + 1u];   /* by the vertices' size in attributes */
    VkFramebuffer         moved_fb;
    vk_image              motion, depth;
    VkFramebuffer         fb;
    VkImageView           depth_view;/* of the scene's depth buffer, depth alone */
    u32                   depth_view_of, depth_view_serial;
    u32                   w, h;      /* the scene's pixels that all of this was made for; 0 = nothing is */
    u32                   out_w, out_h;   /* and the pixels of the upscaler's picture */
    int                   made[2];   /* FSR is there for that size, and so is the fast upscaler */
    int                   fast;      /* the last frame went through the latter */
    u32                   picture[VK_UP_PICTURES];   /* engine objects: what the upscalers make */
    u32                   output;    /* the picture of the last frame */
    /* this frame */
    float                 rows[10][4];   /* of the bound vertex constants: object to world, to screen, and the
                                          * scale and offset the shaders apply to the latter */
    int                   rows_set;
    vk_up_camera          camera;    /* the one that most of the frame was drawn with */
    vk_up_view            view, before;  /* its view, and that of the frame before */
    u32                   scene;     /* the target the scene was drawn into last */
    u32                   scene_depth;
    u32                   last_depth;/* scene_depth in the frame before */
    u32                   copy;      /* the picture its samples were put together in */
    int                   done;      /* the upscaler has run */
    u32                   index, phases;
    float                 shift[2];  /* in the scene's pixels */
    double                at;        /* when the upscaler ran last */
    u32                   frames, cuts;
} s_up;

/* The last frame was upscaled: nothing else has to smooth it (rsx_vk_antialias.h). */
static int vk_up_works(void) { return s_up.works; }

static int vk_up_on(void) { return s_upscaling != RSX_VULKAN_UPSCALING_OFF && s_scene.width && s_up.state >= 0; }

/* Whether a target of w x h guest pixels is one that the scene is drawn into: the size of its picture, with
 * all of its samples or put together. */
static int vk_up_scene_size(u32 w, u32 h)
{
    return h == s_scene.height && (w == s_scene.width || w == s_scene.width * s_scene.samples_x);
}

/* The scene's own scale: below the screen's by as much as the mode asks for. A whole step less, or two, where
 * the screen has them. At the title's own resolution it has none, and the upscaler would cost time and save
 * nothing: there, and as far above it as that is less, it is a share of the screen's, 5/6 or 2/3. The latter leaves half the display's width for the
 * upscaler to make up, the most it shall (vk_up_samples_for), so it is rounded up. */
static u32 vk_up_scale(void)
{
    const int least = s_upscaling == RSX_VULKAN_UPSCALING_PERFORMANCE || s_upscaling == RSX_VULKAN_UPSCALING_FAST;
    const u32 less = (s_upscaling == RSX_VULKAN_UPSCALING_QUALITY ? 1u : least ? 2u : 0u) * VK_SCALE_ONE;
    const u32 stepped = s_res_scale > less + VK_SCALE_ONE ? s_res_scale - less : VK_SCALE_ONE;
    const u32 share = s_upscaling == RSX_VULKAN_UPSCALING_QUALITY ? (s_res_scale * 5u + 5u) / 6u
                    : least ? (s_res_scale * 2u + 2u) / 3u : s_res_scale;
    return stepped < share ? stepped : share;
}

/* The factor for a target of w x h guest pixels, 0 when it is none of the scene's (vk_res_scale_for). */
static u32 vk_up_scale_for(u32 w, u32 h) { return vk_up_on() && vk_up_scene_size(w, h) ? vk_up_scale() : 0u; }

/* How many samples side by side of such a target are drawn as one. The upscaler smooths the edges, so a
 * pixel's samples would only cost time; but it wants no more than twice the width made up. */
static u32 vk_up_samples_for(u32 w, u32 h)
{
    if (!vk_up_on() || w != s_scene.width * s_scene.samples_x || h != s_scene.height) return 1u;
    /* both widths before the picture's stretch (s_stretch), which is the same for them */
    return vk_px(s_vk.width, s_res_scale) <= 2u * vk_px(s_scene.width, vk_up_scale()) ? s_scene.samples_x : 1u;
}

/* ---- the camera ----------------------------------------------------------------------------------------- */

static int vk_up_invert(const double m[4][4], double out[4][4])
{
    double a[4][8];
    for (u32 r = 0; r < 4; r++)
        for (u32 c = 0; c < 4; c++) { a[r][c] = m[r][c]; a[r][c + 4] = r == c; }
    for (u32 c = 0; c < 4; c++) {
        u32 best = c;
        for (u32 r = c + 1; r < 4; r++) if (fabs(a[r][c]) > fabs(a[best][c])) best = r;
        if (fabs(a[best][c]) < 1e-30) return -1;
        for (u32 k = 0; k < 8; k++) { const double t = a[c][k]; a[c][k] = a[best][k]; a[best][k] = t; }
        const double by = 1.0 / a[c][c];
        for (u32 k = 0; k < 8; k++) a[c][k] *= by;
        for (u32 r = 0; r < 4; r++) {
            const double times = a[r][c];
            if (r == c || times == 0.0) continue;
            for (u32 k = 0; k < 8; k++) a[r][k] -= times * a[c][k];
        }
    }
    for (u32 r = 0; r < 4; r++) for (u32 c = 0; c < 4; c++) out[r][c] = a[r][c + 4];
    return 0;
}

static void vk_up_multiply(const double a[4][4], const double b[4][4], double out[4][4])
{
    for (u32 r = 0; r < 4; r++)
        for (u32 c = 0; c < 4; c++) out[r][c] = a[r][0] * b[0][c] + a[r][1] * b[1][c] + a[r][2] * b[2][c] + a[r][3] * b[3][c];
}

/* New vertex constants: keeps the rows that say where the object is. */
static void vk_up_take_constants(const void* data, u32 bytes)
{
    s_up.rows_set = 0;
    if (!vk_up_on() || bytes < VK_VPCONST_BYTES) return;
    const float (*c)[4] = (const float (*)[4])data;
    memcpy(s_up.rows[0], c[s_scene.world_register], 4u * sizeof c[0]);
    memcpy(s_up.rows[4], c[s_scene.screen_register], 4u * sizeof c[0]);
    memcpy(s_up.rows[8], c[RSX_MAX_VERTEX_CONSTANTS], 2u * sizeof c[0]);
    s_up.rows_set = 1;
}

/* The constant (+ 1) that a vertex program adds to z before all else, or 0: a number plate is held off the bumper
 * that way. */
static u32 vk_up_lift(const char* program)
{
    while ((program = strstr(program, "((vp_c[")) != NULL) {
        u32 constant = 0;
        int length = 0;
        if (sscanf(program, "((vp_c[%u]).xxxx)+((v[0]).zzzz)%n", &constant, &length) == 1 && length && constant < RSX_MAX_VERTEX_CONSTANTS)
            return constant + 1u;
        program++;
    }
    return 0;
}

/* Whether the bound matrix to the screen has a vanishing point: a flat one is a picture over the scene. */
static int vk_up_perspective(void)
{
    const float (*m)[4] = &s_up.rows[4];
    return s_up.rows_set && (m[0][3] != 0.0f || m[1][3] != 0.0f || m[2][3] != 0.0f);
}

/* Whether an object was drawn with this camera: its own place and then the camera give its matrix to the screen.
 * Two columns of that tell cameras apart: left to right, and the distance. */
static int vk_up_is_camera(const vk_up_camera* camera, const vk_up_object* o)
{
    for (u32 r = 0; r < 4; r++) {
        for (u32 c = 0; c < 4; c += 3) {
            const double x = o->world[r][0] * camera->clip[0][c], y = o->world[r][1] * camera->clip[1][c], z = o->world[r][2] * camera->clip[2][c];
            const double w = r == 3 ? camera->clip[3][c] : 0.0;
            if (fabs(x + y + z + w - (double)o->screen[r][c]) > 1e-3 * (fabs(x) + fabs(y) + fabs(z) + fabs(w)) + 1e-4) return 0;
        }
    }
    return 1;
}

/* Works out the camera that an object was drawn with: its matrix to the screen, less its own place. An object
 * that lies in the world as it is (`exact`) gives it without rounding. 0 = done. */
static int vk_up_make_camera(vk_up_camera* camera, const vk_up_object* o, int exact)
{
    double object[4][4], back[4][4], screen[4][4];
    for (u32 r = 0; r < 4; r++) {
        for (u32 c = 0; c < 3; c++) object[r][c] = o->world[r][c];
        object[r][3] = r == 3;
        for (u32 c = 0; c < 4; c++) screen[r][c] = o->screen[r][c];
    }
    vk_up_camera made = { .objects = camera->objects, .draws = camera->draws, .exact = exact };
    if (exact) memcpy(made.clip, screen, sizeof screen);
    else if (vk_up_invert((const double (*)[4])object, back)) return -1;
    else vk_up_multiply((const double (*)[4])back, (const double (*)[4])screen, made.clip);
    /* The last step of the vertex programs, and y turned over: the shaders' translation does that (setInvertY in
     * rsx_shader_spirv.cpp), so that -1 is the top of the picture. */
    vk_up_view* const v = &made.view;
    for (u32 r = 0; r < 4; r++) {
        for (u32 c = 0; c < 3; c++) v->to_screen[r][c] = made.clip[r][c] * (double)o->lens[0][c] + made.clip[r][3] * (double)o->lens[1][c];
        v->to_screen[r][1] = -v->to_screen[r][1];
        v->to_screen[r][3] = made.clip[r][3];
    }
    double from_screen[4][4], length = 0.0;
    if (vk_up_invert((const double (*)[4])v->to_screen, from_screen)) return -1;
    /* what is nowhere on the screen and has no depth either: the camera itself */
    if (fabs(from_screen[2][3]) < 1e-30) return -1;
    for (u32 i = 0; i < 3; i++) {
        v->eye[i] = from_screen[2][i] / from_screen[2][3];
        v->ahead[i] = v->to_screen[i][3];
        length += v->ahead[i] * v->ahead[i];
    }
    if (length <= 0.0) return -1;
    for (u32 i = 0; i < 3; i++) v->ahead[i] /= sqrt(length);
    v->set = 1;
    *camera = made;
    return 0;
}

/* Whether an object lies in the world as it is, by its matrix to the screen: that is the camera's then. */
static int vk_up_is_world(const vk_up_camera* camera, const vk_up_object* o)
{
    for (u32 r = 0; r < 4; r++)
        for (u32 c = 0; c < 4; c++) {
            const double is = o->screen[r][c], wanted = camera->clip[r][c];
            if (fabs(is - wanted) > 1e-4 * fabs(wanted) + 1e-4) return 0;
        }
    return 1;
}

/* How far a camera is from that of the frame before, as the sum of squares; the direction counts too, for one that
 * stays where it is. */
static double vk_up_from_before(const vk_up_camera* camera)
{
    double sum = 0.0;
    for (u32 i = 0; i < 3; i++) {
        const double way = camera->view.eye[i] - s_up.before.eye[i], turn = camera->view.ahead[i] - s_up.before.ahead[i];
        sum += way * way + turn * turn;
    }
    return sum;
}

/* Whether camera a is the scene's sooner than b. */
static int vk_up_sooner(const vk_up_camera* a, const vk_up_camera* b)
{
    if (a->objects != b->objects) return a->objects > b->objects;
    if (s_up.before.set) return vk_up_from_before(a) < vk_up_from_before(b);
    return a->draws > b->draws;
}

/* Settles the frame's camera: the one that most of the scene's objects go with. A program with no use for the matrix
 * to the world finds there what another object left, and that makes a camera that never was. The city is one object
 * with hundreds of such draws; so the draws say nothing, but no two objects make the same wrong camera. */
static void vk_up_settle_camera(void)
{
    static vk_up_camera camera[VK_UP_CAMERAS];
    const vk_up_objects* const all = &s_upo.frame[s_upo.now];
    u32 cameras = 0, best = 0, last = 0;
    for (u32 i = 0; i < all->n; i++) {
        const vk_up_object* const o = &all->o[i];
        if (o->target != s_up.scene) continue;
        int exact = 1;
        for (u32 r = 0; r < 4; r++) for (u32 c = 0; c < 3; c++) exact &= o->world[r][c] == (r == c ? 1.0f : 0.0f);
        u32 at = last;               /* most objects have the one of the object before */
        if (at >= cameras || !vk_up_is_camera(&camera[at], o))
            for (at = 0; at < cameras && !vk_up_is_camera(&camera[at], o); at++) {}
        if (at == cameras) {
            if (at == VK_UP_CAMERAS)   /* the one that is the least likely goes */
                for (u32 k = at = 0; k < VK_UP_CAMERAS; k++) if (vk_up_sooner(&camera[at], &camera[k])) at = k;
            camera[at].objects = camera[at].draws = 0;
            if (vk_up_make_camera(&camera[at], o, exact)) {
                if (at < cameras) camera[at] = camera[--cameras];
                continue;
            }
            if (at == cameras) cameras++;
        } else if (exact && !camera[at].exact) {
            (void)vk_up_make_camera(&camera[at], o, 1);
        }
        camera[at].objects++;
        camera[at].draws += o->draws;
        last = at;
    }
    if (!cameras) return;
    for (u32 i = 1; i < cameras; i++) if (vk_up_sooner(&camera[i], &camera[best])) best = i;
    /* without the rounding, if something lies in the world as it is, whatever its matrix to the world says */
    for (u32 i = 0; i < all->n && !camera[best].exact; i++)
        if (all->o[i].target == s_up.scene && vk_up_is_world(&camera[best], &all->o[i])) (void)vk_up_make_camera(&camera[best], &all->o[i], 1);
    s_up.camera = camera[best];
    s_up.view = camera[best].view;
}

/* Whether the camera was put somewhere else since the frame before, rather than moved. */
static int vk_up_cut(void)
{
    if (!s_up.before.set) return 1;
    double way = 0.0, turn = 0.0;
    for (u32 i = 0; i < 3; i++) {
        const double d = s_up.view.eye[i] - s_up.before.eye[i];
        way += d * d;
        turn += s_up.view.ahead[i] * s_up.before.ahead[i];
    }
    return sqrt(way) * (double)s_scene.metres > VK_UP_CUT_DISTANCE || turn < VK_UP_CUT_TURN;
}

/* ---- what is made for a size ---------------------------------------------------------------------------- */

static void vk_up_drop_depth_view(void)
{
    if (s_up.moved_fb) pvkDestroyFramebuffer(s_vk.device, s_up.moved_fb, NULL);
    s_up.moved_fb = VK_NULL_HANDLE;
    if (s_up.depth_view) pvkDestroyImageView(s_vk.device, s_up.depth_view, NULL);
    s_up.depth_view = VK_NULL_HANDLE;
    s_up.depth_view_of = s_up.depth_view_serial = 0;
}

static void vk_up_drop_size(void)
{
    if (!s_up.motion.img) return;    /* the first thing that is made */
    vk_rp_close();
    vk_eng_flush();
    rsx_fsr3_destroy();
    vk_fu_drop_size();
    vk_up_drop_depth_view();         /* a framebuffer there has the motion too */
    if (s_up.fb) pvkDestroyFramebuffer(s_vk.device, s_up.fb, NULL);
    s_up.fb = VK_NULL_HANDLE;
    vk_destroy_image(&s_up.motion);
    vk_destroy_image(&s_up.depth);
    for (u32 i = 0; i < VK_UP_PICTURES; i++) {
        if (!s_up.picture[i]) continue;
        /* not into the pool that such objects go to: its images are made for other uses */
        vk_image picture = s_eobj[s_up.picture[i]].im;
        memset(&s_eobj[s_up.picture[i]].im, 0, sizeof picture);
        vk_eng_release(NULL, s_up.picture[i]);
        vk_destroy_image(&picture);
        s_up.picture[i] = 0;
    }
    s_up.output = 0;
    s_up.w = s_up.h = s_up.out_w = s_up.out_h = 0;
    s_up.made[0] = s_up.made[1] = 0;
}

/* An engine object goes away (vk_eng_release). */
static void vk_up_forget(u32 handle)
{
    if (handle == s_up.scene) s_up.scene = 0;
    if (handle == s_up.copy) s_up.copy = 0;
    if (handle == s_up.scene_depth) s_up.scene_depth = 0;
    if (handle == s_up.depth_view_of && s_up.depth_view) {
        vk_rp_close();
        vk_eng_flush();
        vk_up_drop_depth_view();
    }
}

/* Engine shutdown. The device is idle. */
static void vk_up_shutdown(void)
{
    vk_up_drop_size();
    vk_up_drop_depth_view();
    if (s_up.pipe)        pvkDestroyPipeline(s_vk.device, s_up.pipe, NULL);
    if (s_up.pipe_layout) pvkDestroyPipelineLayout(s_vk.device, s_up.pipe_layout, NULL);
    if (s_up.pool)        pvkDestroyDescriptorPool(s_vk.device, s_up.pool, NULL);   /* and the set */
    if (s_up.set_layout)  pvkDestroyDescriptorSetLayout(s_vk.device, s_up.set_layout, NULL);
    if (s_up.rp)          pvkDestroyRenderPass(s_vk.device, s_up.rp, NULL);
    for (u32 i = 0; i <= VK_GUEST_ATTRS; i++)
        if (s_up.moved_pipe[i]) pvkDestroyPipeline(s_vk.device, s_up.moved_pipe[i], NULL);
    if (s_up.moved_rp)    pvkDestroyRenderPass(s_vk.device, s_up.moved_rp, NULL);
    vk_destroy_buffer(&s_up.constants);
    memset(&s_up, 0, sizeof s_up);
    vk_fu_shutdown();
}

/* The pass that makes motion and depth: everything that does not depend on a size, once. 0 = ready. */
static int vk_up_build(void)
{
    if (!s_vk.upscaler_ok || !vk_depth_sampled_ok()) return -1;
    VkAttachmentDescription attachments[2];
    for (u32 i = 0; i < 2; i++)
        attachments[i] = (VkAttachmentDescription){
            .format = i ? VK_FORMAT_R32_SFLOAT : VK_FORMAT_R16G16_SFLOAT, .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL };
    const VkAttachmentReference references[2] = { { 0, VK_IMAGE_LAYOUT_GENERAL }, { 1, VK_IMAGE_LAYOUT_GENERAL } };
    const VkSubpassDescription subpass = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                           .colorAttachmentCount = 2, .pColorAttachments = references };
    const VkRenderPassCreateInfo pass = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 2,
                                          .pAttachments = attachments, .subpassCount = 1, .pSubpasses = &subpass };
    if (pvkCreateRenderPass(s_vk.device, &pass, NULL, &s_up.rp) != VK_SUCCESS) return -1;

    /* the second one: what is there stays, and the depth is only looked at */
    attachments[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    attachments[1] = attachments[0];
    attachments[1].format = s_vk.depth_format;
    attachments[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    attachments[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
    const VkSubpassDescription moved = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1,
                                         .pColorAttachments = references, .pDepthStencilAttachment = &references[1] };
    const VkRenderPassCreateInfo moved_pass = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 2,
                                                .pAttachments = attachments, .subpassCount = 1, .pSubpasses = &moved };
    if (pvkCreateRenderPass(s_vk.device, &moved_pass, NULL, &s_up.moved_rp) != VK_SUCCESS) return -1;

    const VkDescriptorSetLayoutBinding bindings[2] = {
        { RSX_SPIRV_TEXTURE_BINDING, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { RSX_SPIRV_PSCONST_BINDING, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1,
          VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, NULL } };
    const VkDescriptorSetLayoutCreateInfo layout = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                                     .bindingCount = 2, .pBindings = bindings };
    if (pvkCreateDescriptorSetLayout(s_vk.device, &layout, NULL, &s_up.set_layout) != VK_SUCCESS) return -1;
    const VkPushConstantRange draw = { VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(float) };
    const VkPipelineLayoutCreateInfo pipe_layout = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                                     .setLayoutCount = 1, .pSetLayouts = &s_up.set_layout,
                                                     .pushConstantRangeCount = 1, .pPushConstantRanges = &draw };
    if (pvkCreatePipelineLayout(s_vk.device, &pipe_layout, NULL, &s_up.pipe_layout) != VK_SUCCESS) return -1;
    const VkDescriptorPoolSize sizes[2] = { { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1 }, { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1 } };
    const VkDescriptorPoolCreateInfo pool = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1,
                                              .poolSizeCount = 2, .pPoolSizes = sizes };
    if (pvkCreateDescriptorPool(s_vk.device, &pool, NULL, &s_up.pool) != VK_SUCCESS) return -1;
    const VkDescriptorSetAllocateInfo one = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = s_up.pool,
                                              .descriptorSetCount = 1, .pSetLayouts = &s_up.set_layout };
    if (pvkAllocateDescriptorSets(s_vk.device, &one, &s_up.set) != VK_SUCCESS) return -1;
    if (vk_create_host_buffer(&s_up.constants, VK_UP_FRAMES * VK_UP_FRAME_BYTES, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT)) return -1;
    s_up.pipe = vk_fullscreen_pipeline(kVkUpMotionHLSL, s_up.rp, s_up.pipe_layout, 2);
    return s_up.pipe ? 0 : -1;
}

/* A picture for an upscaler to make and for the title's draw to read. Returns the engine object, 0 = no memory. */
static u32 vk_up_make_picture(u32 w, u32 h, VkFormat format, VkImageUsageFlags usage)
{
    const u32 picture = vk_eng_alloc();
    if (!picture) return 0;
    vk_eng_obj* const o = &s_eobj[picture];
    if (vk_create_image(&o->im, format, w, h, usage | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) {
        vk_destroy_image(&o->im);
        memset(o, 0, sizeof *o);
        return 0;
    }
    o->kind = VK_ENG_COLOR; o->snapshot = VK_ENG_SNAPSHOT_COPY;   /* never a target of the title's */
    o->fmt = format; o->bpp = 4; o->w = w; o->h = h; o->scale = VK_SCALE_ONE;
    return picture;
}

/* The pictures of one of the upscalers, and FSR's own or the pass of the fast one, for the size that s_up has. 0 = ready. */
static int vk_up_make(int fast)
{
    const u32 first = fast ? VK_UP_PICTURE_FAST : VK_UP_PICTURE_FSR, end = first + (fast ? 2u : 1u);
    vk_rp_close();
    vk_eng_flush();
    for (u32 i = first; i < end; i++) {
        s_up.picture[i] = fast ? vk_up_make_picture(s_up.out_w, s_up.out_h, VK_FU_FORMAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)
                               : vk_up_make_picture(s_up.out_w, s_up.out_h, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT);
        if (!s_up.picture[i]) return -1;
    }
    if (vk_begin()) return -1;
    for (u32 i = first; i < end; i++)
        vk_barrier_image(s_eobj[s_up.picture[i]].im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    if (vk_submit_and_wait()) return -1;
    if (fast) {
        const VkImageView views[2] = { s_eobj[s_up.picture[first]].im.view, s_eobj[s_up.picture[first + 1u]].im.view };
        if (vk_fu_size(views, s_up.out_w, s_up.out_h)) return -1;
    } else {
#ifdef PS3RECOMP_FSR3
        if (s_gt.state > 0 && !s_gt.totals) rsx_fsr3_before_step = vk_gt_upscaler_step;
#endif
        if (rsx_fsr3_create(s_vk.instance, pvkGetInstanceProcAddr, s_vk.phys, s_vk.device, pvkGetDeviceProcAddr,
                            s_up.w, s_up.h, s_up.out_w, s_up.out_h)) return -1;
    }
    s_up.made[fast] = 1;
    VK_LOG("upscaling: %s, %ux%u to %ux%u\n", fast ? "fast" : "FSR 3.1", s_up.w, s_up.h, s_up.out_w, s_up.out_h);
    return 0;
}

/* The images and an upscaler, the fast one or FSR, for a scene of w x h pixels and an output of out_w x out_h. Going
 * from one upscaler to the other and back costs nothing: what both need stays. 0 = ready. */
static int vk_up_size(int fast, u32 w, u32 h, u32 out_w, u32 out_h)
{
    const int same = s_up.w == w && s_up.h == h && s_up.out_w == out_w && s_up.out_h == out_h;
    if (same && s_up.made[fast]) return 0;
    if (!same) {
        vk_up_drop_size();   /* waits for the GPU */
        const VkImageUsageFlags made = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        if (vk_create_image(&s_up.motion, VK_FORMAT_R16G16_SFLOAT, w, h, made, VK_IMAGE_ASPECT_COLOR_BIT) ||
            vk_create_image(&s_up.depth, VK_FORMAT_R32_SFLOAT, w, h, made, VK_IMAGE_ASPECT_COLOR_BIT)) {
            vk_up_drop_size();
            return -1;
        }
        const VkImageView views[2] = { s_up.motion.view, s_up.depth.view };
        const VkFramebufferCreateInfo info = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = s_up.rp,
                                               .attachmentCount = 2, .pAttachments = views, .width = w, .height = h, .layers = 1 };
        if (pvkCreateFramebuffer(s_vk.device, &info, NULL, &s_up.fb) != VK_SUCCESS || vk_begin()) {
            vk_up_drop_size();
            return -1;
        }
        vk_barrier_image(s_up.motion.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
        vk_barrier_image(s_up.depth.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
        if (vk_submit_and_wait()) {
            vk_up_drop_size();
            return -1;
        }
        s_up.w = w; s_up.h = h; s_up.out_w = out_w; s_up.out_h = out_h;
        s_up.before.set = 0;
        /* the scene's samplers were made for another size */
        vk_sets_forget_samplers();
        vk_eng_drop_samplers();
        s_scene_lod_bias = (float)(0.5 * (log2((double)w / out_w) + log2((double)h / out_h)));
    }
    if (vk_up_make(fast)) {
        vk_up_drop_size();
        return -1;
    }
    return 0;
}

/* The motion pass reads the scene's depth buffer: its set names that one. 0 = it does. */
static int vk_up_bind_depth(u32 depth)
{
    const vk_eng_obj* const z = vk_eng_get(depth, VK_ENG_DEPTH);
    if (!z) return -1;
    if (s_up.depth_view && s_up.depth_view_of == depth && s_up.depth_view_serial == z->im.serial) return 0;
    vk_rp_close();
    vk_eng_flush();
    vk_up_drop_depth_view();
    const VkImageViewCreateInfo view = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = z->im.img,
                                         .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = s_vk.depth_format,
                                         .subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 } };
    if (pvkCreateImageView(s_vk.device, &view, NULL, &s_up.depth_view) != VK_SUCCESS) {
        s_up.depth_view = VK_NULL_HANDLE;
        return -1;
    }
    const VkImageView views[2] = { s_up.motion.view, z->im.view };
    const VkFramebufferCreateInfo moved = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = s_up.moved_rp,
                                            .attachmentCount = 2, .pAttachments = views, .width = s_up.w, .height = s_up.h, .layers = 1 };
    if (pvkCreateFramebuffer(s_vk.device, &moved, NULL, &s_up.moved_fb) != VK_SUCCESS) {
        s_up.moved_fb = VK_NULL_HANDLE;
        vk_up_drop_depth_view();
        return -1;
    }
    s_up.depth_view_of = depth;
    s_up.depth_view_serial = z->im.serial;
    const VkDescriptorImageInfo image = { VK_NULL_HANDLE, s_up.depth_view, VK_IMAGE_LAYOUT_GENERAL };
    const VkDescriptorBufferInfo buffer = { s_up.constants.buf, 0, VK_UP_SLICE_BYTES };
    const VkWriteDescriptorSet writes[2] = {
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s_up.set, .dstBinding = RSX_SPIRV_TEXTURE_BINDING,
          .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &image },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s_up.set, .dstBinding = RSX_SPIRV_PSCONST_BINDING,
          .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, .pBufferInfo = &buffer } };
    pvkUpdateDescriptorSets(s_vk.device, 2, writes, 0, NULL);
    return 0;
}

/* ---- a frame -------------------------------------------------------------------------------------------- */

/* A slice of this frame's constants: 0 for the motion pass, the others for the objects that moved. */
static float (*vk_up_slice(u32 slice))[4]
{
    return (float (*)[4])(void*)((u8*)s_up.constants.ptr + s_up.turn * VK_UP_FRAME_BYTES + slice * VK_UP_SLICE_BYTES);
}

/* Records the motion pass. */
static void vk_up_motion(int cut)
{
    double back[4][4], before[4][4];
    if (cut || vk_up_invert(s_up.view.to_screen, back)) {
        memset(before, 0, sizeof before);
        for (u32 i = 0; i < 4; i++) before[i][i] = 1.0;
    } else {
        vk_up_multiply(back, s_up.before.to_screen, before);
    }
    s_up.turn = (s_up.turn + 1u) % VK_UP_FRAMES;
    float (*rows)[4] = vk_up_slice(0);
    for (u32 r = 0; r < 4; r++) for (u32 c = 0; c < 4; c++) rows[r][c] = (float)before[r][c];
    rows[4][0] = 1.0f / (float)s_up.w;
    rows[4][1] = 1.0f / (float)s_up.h;
    rows[4][2] = s_up.shift[0] / (float)s_up.w;
    rows[4][3] = s_up.shift[1] / (float)s_up.h;

    const u32 offset = s_up.turn * VK_UP_FRAME_BYTES;
    const VkRect2D area = { { 0, 0 }, { s_up.w, s_up.h } };
    const VkViewport viewport = { 0.0f, 0.0f, (float)s_up.w, (float)s_up.h, 0.0f, 1.0f };
    const VkRenderPassBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = s_up.rp,
                                          .framebuffer = s_up.fb, .renderArea = area };
    pvkCmdBeginRenderPass(s_vk.cmd, &begin, VK_SUBPASS_CONTENTS_INLINE);
    pvkCmdBindPipeline(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_up.pipe);
    pvkCmdSetViewport(s_vk.cmd, 0, 1, &viewport);
    pvkCmdSetScissor(s_vk.cmd, 0, 1, &area);
    pvkCmdBindDescriptorSets(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_up.pipe_layout, 0, 1, &s_up.set, 1, &offset);
    pvkCmdDraw(s_vk.cmd, 3, 1, 0, 0);
    pvkCmdEndRenderPass(s_vk.cmd);
}

/* ---- what moves on its own ------------------------------------------------------------------------------ */

static u32 vk_up_hash(const void* words, u32 n)
{
    const u32* const w = (const u32*)words;
    u32 hash = 2166136261u;
    for (u32 i = 0; i < n; i++) hash = (hash ^ w[i]) * 16777619u;
    return (hash ^ hash >> 15) & (VK_UP_OBJECTS * 2u - 1u);
}

/* The place in the table for a matrix to the world: where it is, or the free one it would get. */
static u32 vk_up_place_slot(const vk_up_objects* all, const float world[4][3])
{
    u32 slot = vk_up_hash(world, 12u);
    while (all->at_place[slot] && memcmp(all->o[all->at_place[slot] - 1u].world, world, 12u * sizeof(float)))
        slot = (slot + 1u) & (VK_UP_OBJECTS * 2u - 1u);
    return slot;
}

/* Finds the object of the bound constants, or makes it. 0 = there is no room for it. Else 1 more than its number. */
static u32 vk_up_object_of_draw(u32 target)
{
    vk_up_objects* const all = &s_upo.frame[s_upo.now];
    const float (*const screen)[4] = (const float (*)[4])s_up.rows[4];
    if (s_upo.last) {                /* mostly that of the draw before */
        vk_up_object* const o = &all->o[s_upo.last - 1u];
        if (o->target == target && !memcmp(o->screen, screen, sizeof o->screen)) { o->draws++; return s_upo.last; }
    }
    u32 slot = vk_up_hash(screen, 16u);
    while (all->at[slot] && (all->o[all->at[slot] - 1u].target != target || memcmp(all->o[all->at[slot] - 1u].screen, screen, sizeof all->o[0].screen)))
        slot = (slot + 1u) & (VK_UP_OBJECTS * 2u - 1u);
    if (!all->at[slot]) {
        if (all->n == VK_UP_OBJECTS) return s_upo.last = 0;
        vk_up_object* const o = &all->o[all->n++];
        memcpy(o->screen, screen, sizeof o->screen);
        memcpy(o->lens, s_up.rows[8], sizeof o->lens);
        for (u32 r = 0; r < 4; r++) memcpy(o->world[r], s_up.rows[r], sizeof o->world[r]);   /* the title keeps other things in the fourth */
        o->target = target;
        o->draws = 0;
        o->look = o->was = 0;
        o->placed = 0;
        o->found = 0;
        all->at[slot] = (u16)all->n;
    }
    s_upo.last = all->at[slot];
    all->o[s_upo.last - 1u].draws++;
    return s_upo.last;
}

/* A draw was recorded into the open batch, with these buffers and this depth bias (constant, slope). One of the
 * scene's is remembered, with the object it belongs to. `kept`: its vertices stay in memory, the others are made
 * for this frame. An object is told by its pipelines, not by a mesh or its size: a car's body gets another mesh with
 * every new dent, and the title's jobs leave out other triangles in each frame. */
static void vk_up_recorded(rsx_topology topology, u32 stride, int kept, VkBuffer vertices, VkDeviceSize first_vertex, u32 vertex_count,
                           VkBuffer indices, VkDeviceSize first_index, u32 index_count, const float depth_bias[2])
{
    if (!s_upo.take || topology != RSX_TOPOLOGY_TRIANGLES || s_upo.draws == VK_UP_DRAWS) return;
    s_upo.take = 0;
    const u32 object = s_upo.last;
    vk_up_object* const o = &s_upo.frame[s_upo.now].o[object - 1u];
    o->look += s_e2.pipeline * 2654435761u;
    const u32 lift = s_epipe[s_e2.pipeline - 1u].lift;
    s_upo.draw[s_upo.draws++] = (vk_up_draw){ .vertices = vertices, .indices = indices, .first_vertex = first_vertex, .first_index = first_index,
                                              .count = indices ? index_count : vertex_count, .object = object - 1u, .stride = stride,
                                              .batch = kept ? 0u : s_eb_batch, .depth_bias = { depth_bias[0], depth_bias[1] },
                                              .lift = lift ? ((const float (*)[4])(const void*)s_e2.ucpu)[lift - 1u][0] : 0.0f };
}

/* Says where the objects are that were drawn with the frame's camera. A matrix to the world that does not go
 * with the camera is some other object's: then the one to the screen, less the camera, is the place. */
static void vk_up_place(vk_up_objects* all)
{
    double back[4][4];
    memset(all->at_place, 0, sizeof all->at_place);
    if (vk_up_invert((const double (*)[4])s_up.camera.clip, back)) return;
    for (u32 i = 0; i < all->n; i++) {
        vk_up_object* const o = &all->o[i];
        if (o->target != s_up.scene) continue;
        if (!vk_up_is_camera(&s_up.camera, o)) {
            double screen[4][4], place[4][4];
            for (u32 r = 0; r < 4; r++) for (u32 c = 0; c < 4; c++) screen[r][c] = o->screen[r][c];
            vk_up_multiply((const double (*)[4])screen, (const double (*)[4])back, place);
            /* no place in the world: another camera's */
            if (fabs(place[0][3]) + fabs(place[1][3]) + fabs(place[2][3]) + fabs(place[3][3] - 1.0) > 1e-2) continue;
            for (u32 r = 0; r < 4; r++) for (u32 c = 0; c < 3; c++) o->world[r][c] = (float)place[r][c];
        }
        o->placed = 1;
        const u32 slot = vk_up_place_slot(all, (const float (*)[3])o->world);
        if (!all->at_place[slot]) all->at_place[slot] = (u16)(i + 1u);
    }
}

static float vk_up_apart(const vk_up_object* a, const vk_up_object* b, const float moved[3])
{
    float sum = 0.0f;
    for (u32 c = 0; c < 3; c++) {
        const float d = a->world[3][c] - b->world[3][c] - (moved ? moved[c] : 0.0f);
        sum += d * d;
    }
    return sum;
}

/* An object of this frame is that one of the frame before: writes its constants. */
static void vk_up_found(vk_up_object* o, const vk_up_object* was, u32 number)
{
    o->was = number;
    o->found = ++s_upo.moved;
    float (*rows)[4] = vk_up_slice(o->found);
    memcpy(rows[0], o->screen, sizeof o->screen);
    memcpy(rows[4], o->lens, sizeof o->lens);
    for (u32 r = 0; r < 4; r++) {
        for (u32 c = 0; c < 3; c++) rows[6 + r][c] = was->screen[r][c] * was->lens[0][c] + was->screen[r][3] * was->lens[1][c];
        rows[6 + r][1] = -rows[6 + r][1];   /* see vk_up_make_camera */
        rows[6 + r][3] = was->screen[r][3];
    }
}

/* Whether another object with this one's look is near it. */
static int vk_up_ambiguous(const vk_up_objects* all, const vk_up_object* o, const u16* list, u32 n, float within)
{
    for (u32 i = 0, seen = 0; i < n; i++)
        if (all->o[list[i]].look == o->look && vk_up_apart(o, &all->o[list[i]], NULL) <= within && ++seen > 1u) return 1;
    return 0;
}

/* Of the objects in the list, the nearest to where this one was if it moved so far (NULL: to its own place); n if
 * none is near enough. `alike`: only one with the same look will do. */
static u32 vk_up_nearest(const vk_up_objects* all, const vk_up_object* o, const u16* list, u32 n, const float moved[3], float within, int alike)
{
    u32 at = n;
    for (u32 i = 0; i < n; i++) {
        const vk_up_object* const b = &all->o[list[i]];
        if (b->was || (alike && b->look != o->look)) continue;
        const float d = vk_up_apart(o, b, moved);
        if (d <= within) { within = d; at = i; }
    }
    return at;
}

/* Finds each object of this frame in the one before. Those that moved get their constants.
 * The parts of a car have a matrix each, and some look the same. So first come those with a look that nothing
 * else nearby has. The others are looked for where they were if they moved as the nearest of those did, whatever
 * they look like: brake lights go on, and of some parts no triangle was in sight. What has no such neighbour is
 * taken for the nearest one with its look. */
static void vk_up_match(void)
{
    static u16 left[VK_UP_OBJECTS], came[VK_UP_OBJECTS];   /* what is not at its place any more, and what is at a new one */
    vk_up_objects* const now = &s_upo.frame[s_upo.now];
    vk_up_objects* const before = &s_upo.frame[s_upo.now ^ 1u];
    const float metre = 1.0f / (s_scene.metres > 0.0f ? s_scene.metres : 1.0f);
    const float far_off = VK_UP_MOVE_DISTANCE * metre * VK_UP_MOVE_DISTANCE * metre;
    const float part = VK_UP_PART_DISTANCE * metre * VK_UP_PART_DISTANCE * metre, miss = VK_UP_PART_MISS * metre * VK_UP_PART_MISS * metre;
    u32 lefts = 0, cames = 0;
    for (u32 i = 0; i < before->n; i++) {
        vk_up_object* const b = &before->o[i];
        b->was = 0;                  /* from here on: 1 = found again */
        if (b->placed && b->look && !now->at_place[vk_up_place_slot(now, (const float (*)[3])b->world)]) left[lefts++] = (u16)i;
    }
    for (u32 i = 0; i < now->n; i++) {
        vk_up_object* const o = &now->o[i];
        o->found = VK_UP_STILL;
        if (o->placed && o->look && !before->at_place[vk_up_place_slot(before, (const float (*)[3])o->world)]) came[cames++] = (u16)i;
    }
    s_upo.moved = s_upo.lost = 0;
    u32 sure = 0;
    for (u32 pass = 0; pass < 3u; pass++) {
        for (u32 i = 0; i < cames; i++) {
            vk_up_object* const o = &now->o[came[i]];
            if (o->was) continue;
            u32 at = lefts;
            if (pass != 1u) {
                if (pass || (!vk_up_ambiguous(before, o, left, lefts, far_off) && !vk_up_ambiguous(now, o, came, cames, far_off)))
                    at = vk_up_nearest(before, o, left, lefts, NULL, far_off, 1);
            } else {
                const vk_up_object* beside = NULL;
                float nearest = part;
                for (u32 k = 0; k < cames; k++) {
                    const vk_up_object* const n = &now->o[came[k]];
                    if (!n->was || n->found > sure) continue;
                    const float d = vk_up_apart(o, n, NULL);
                    if (d <= nearest) { nearest = d; beside = n; }
                }
                if (!beside) continue;
                float moved[3];
                for (u32 c = 0; c < 3; c++) moved[c] = beside->world[3][c] - before->o[beside->was - 1u].world[3][c];
                at = vk_up_nearest(before, o, left, lefts, moved, miss, 1);
                if (at == lefts) at = vk_up_nearest(before, o, left, lefts, moved, miss, 0);
            }
            if (at == lefts || s_upo.moved == VK_UP_MOVED) continue;
            vk_up_found(o, &before->o[left[at]], left[at] + 1u);
            before->o[left[at]].was = 1u;
        }
        if (!pass) sure = s_upo.moved;
    }
    for (u32 i = 0; i < cames; i++) {
        vk_up_object* const o = &now->o[came[i]];
        if (!o->was) { o->found = 0; s_upo.lost++; }
    }
}

/* The pipeline for vertices of so many attributes; the place is the first of them. */
static VkPipeline vk_up_moved_pipeline(u32 attributes)
{
    if (!attributes || attributes > VK_GUEST_ATTRS) return VK_NULL_HANDLE;
    if (s_up.moved_pipe[attributes]) return s_up.moved_pipe[attributes];
    VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
    if (vk_eng_translate(kVkUpMovedVertexHLSL, RSX_SHADER_STAGE_VERTEX, &vs)) return VK_NULL_HANDLE;
    if (vk_eng_translate(kVkUpMovedFragmentHLSL, RSX_SHADER_STAGE_FRAGMENT, &fs)) {
        pvkDestroyShaderModule(s_vk.device, vs, NULL);
        return VK_NULL_HANDLE;
    }
    const VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main" } };
    const VkVertexInputBindingDescription vertex = { 0, attributes * 16u, VK_VERTEX_INPUT_RATE_VERTEX };
    const VkVertexInputAttributeDescription place = { 0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0 };
    const VkPipelineVertexInputStateCreateInfo inputs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, .vertexBindingDescriptionCount = 1,
        .pVertexBindingDescriptions = &vertex, .vertexAttributeDescriptionCount = 1, .pVertexAttributeDescriptions = &place };
    const VkPipelineInputAssemblyStateCreateInfo assembly = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    const VkPipelineViewportStateCreateInfo viewport = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1 };
    const VkPipelineRasterizationStateCreateInfo raster = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = VK_CULL_MODE_NONE, .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
        .depthBiasEnable = VK_TRUE, .lineWidth = 1.0f };   /* the values: vk_up_moved */
    const VkPipelineMultisampleStateCreateInfo samples = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    const VkPipelineDepthStencilStateCreateInfo depth = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, .depthTestEnable = VK_TRUE,
        .depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL };
    const VkPipelineColorBlendAttachmentState both = { .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT };
    const VkPipelineColorBlendStateCreateInfo blend = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &both };
    const VkDynamicState dynamic[3] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS };
    const VkPipelineDynamicStateCreateInfo dynamics = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 3, .pDynamicStates = dynamic };
    const VkGraphicsPipelineCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2, .pStages = stages,
        .pVertexInputState = &inputs, .pInputAssemblyState = &assembly, .pViewportState = &viewport,
        .pRasterizationState = &raster, .pMultisampleState = &samples, .pDepthStencilState = &depth, .pColorBlendState = &blend,
        .pDynamicState = &dynamics, .layout = s_up.pipe_layout, .renderPass = s_up.moved_rp };
    if (pvkCreateGraphicsPipelines(s_vk.device, VK_NULL_HANDLE, 1, &info, NULL, &s_up.moved_pipe[attributes]) != VK_SUCCESS)
        s_up.moved_pipe[attributes] = VK_NULL_HANDLE;
    pvkDestroyShaderModule(s_vk.device, vs, NULL);
    pvkDestroyShaderModule(s_vk.device, fs, NULL);
    return s_up.moved_pipe[attributes];
}

/* Records the second pass: the objects that moved, over the world's motion. */
static void vk_up_moved(void)
{
    if (!s_upo.moved) return;
    const VkRect2D area = { { 0, 0 }, { s_up.w, s_up.h } };
    /* shifted as the scene was, so that both cover the same pixels */
    const VkViewport viewport = { s_up.shift[0], s_up.shift[1], (float)s_up.w, (float)s_up.h, 0.0f, 1.0f };
    const VkRenderPassBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = s_up.moved_rp,
                                          .framebuffer = s_up.moved_fb, .renderArea = area };
    vk_cmd_after_everything(s_vk.cmd);
    pvkCmdBeginRenderPass(s_vk.cmd, &begin, VK_SUBPASS_CONTENTS_INLINE);
    pvkCmdSetViewport(s_vk.cmd, 0, 1, &viewport);
    pvkCmdSetScissor(s_vk.cmd, 0, 1, &area);
    pvkCmdSetDepthBias(s_vk.cmd, -32.0f, 0.0f, -1.0f);
    u32 slice = 0;
    s_upo.gone = 0;
    VkPipeline bound = VK_NULL_HANDLE;
    float bias[2] = { 0.0f, 0.0f }, lift = 0.0f;
    pvkCmdPushConstants(s_vk.cmd, s_up.pipe_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof lift, &lift);
    const vk_up_object* const objects = s_upo.frame[s_upo.now].o;
    for (u32 i = 0; i < s_upo.draws; i++) {
        const vk_up_draw* const d = &s_upo.draw[i];
        const u32 found = objects[d->object].found;
        if (!found || found == VK_UP_STILL) continue;
        if (d->batch && !vk_eb_still_there(d->batch)) { s_upo.gone++; continue; }
        const VkPipeline pipe = vk_up_moved_pipeline(d->stride / 16u);
        if (!pipe) continue;
        if (pipe != bound) pvkCmdBindPipeline(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        bound = pipe;
        if (found != slice) {
            slice = found;
            const u32 offset = s_up.turn * VK_UP_FRAME_BYTES + slice * VK_UP_SLICE_BYTES;
            pvkCmdBindDescriptorSets(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_up.pipe_layout, 0, 1, &s_up.set, 1, &offset);
        }
        /* Its own bias, and a little nearer: the same place, reckoned by another program, can come out a rounding
         * behind. */
        if (memcmp(bias, d->depth_bias, sizeof bias)) {
            memcpy(bias, d->depth_bias, sizeof bias);
            pvkCmdSetDepthBias(s_vk.cmd, bias[0] - 32.0f, 0.0f, bias[1] - 1.0f);
        }
        if (d->lift != lift) {
            lift = d->lift;
            pvkCmdPushConstants(s_vk.cmd, s_up.pipe_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof lift, &lift);
        }
        pvkCmdBindVertexBuffers(s_vk.cmd, 0, 1, &d->vertices, &d->first_vertex);
        if (d->indices) {
            pvkCmdBindIndexBuffer(s_vk.cmd, d->indices, d->first_index, VK_INDEX_TYPE_UINT32);
            pvkCmdDrawIndexed(s_vk.cmd, d->count, 1, 0, 0, 0);
        } else {
            pvkCmdDraw(s_vk.cmd, d->count, 1, 0, 0);
        }
    }
    pvkCmdEndRenderPass(s_vk.cmd);
}

/* What the upscaler wants to know about the lens, from the matrix to the screen. */
static void vk_up_lens(rsx_fsr3_frame* frame)
{
    const double (*m)[4] = (const double (*)[4])s_up.view.to_screen;
    double w2 = 0.0, y2 = 0.0, zw = 0.0;
    for (u32 i = 0; i < 3; i++) { w2 += m[i][3] * m[i][3]; y2 += m[i][1] * m[i][1]; zw += m[i][2] * m[i][3]; }
    /* depth on the screen = a + b / distance */
    const double a = zw / w2, b = m[3][2] - a * m[3][3];
    const double near_plane = a != 0.0 ? -b / a : 0.1, far_plane = a != 1.0 ? b / (1.0 - a) : 1e6;
    frame->near_plane = (float)(near_plane > 0.0 ? near_plane : 0.1);
    frame->far_plane = (float)(far_plane > near_plane ? far_plane : 1e6);
    frame->fov_y = (float)(2.0 * atan(sqrt(w2 / y2)));
}

/* Upscales the scene for the target on show. 0 = s_up.output has it. */
static int vk_up_run(const vk_eng_obj* shown)
{
    const vk_eng_obj* const o = vk_eng_get(s_up.scene, VK_ENG_COLOR);
    vk_up_settle_camera();
    if (!o || o->fmt != VK_FORMAT_R8G8B8A8_UNORM || !s_up.view.set) return -1;
    if (!s_up.state) {
        s_up.state = vk_up_build() ? -1 : 1;
        if (s_up.state < 0) VK_LOG("upscaling: this device cannot do it, it stays off\n");
    }
    if (s_up.state < 0) return -1;
    const u32 w = vk_px_w(o, o->w), h = vk_px_h(o, o->h);
    const int fast = s_upscaling == RSX_VULKAN_UPSCALING_FAST;
    if (vk_up_size(fast, w, h, vk_px_w(shown, shown->w), vk_px_h(shown, shown->h)) || vk_up_bind_depth(s_up.scene_depth)) {
        VK_LOG("upscaling: %ux%u did not work, it stays off\n", w, h);
        s_up.state = -1;
        return -1;
    }
    const double now = vk_now_seconds();
    const int cut = !s_up.works || s_up.fast != fast || vk_up_cut();
    /* the fast one reads the last picture while it makes the next */
    const u32 into = !fast ? VK_UP_PICTURE_FSR : s_up.output == s_up.picture[VK_UP_PICTURE_FAST] ? VK_UP_PICTURE_FAST_2 : VK_UP_PICTURE_FAST;
    const u32 before = into == VK_UP_PICTURE_FAST ? VK_UP_PICTURE_FAST_2 : VK_UP_PICTURE_FAST;
    s_up.output = s_up.picture[into];
    s_up.phases = fast ? VK_UP_FAST_PHASES : rsx_fsr3_jitter_phases(w, s_up.out_w);
    s_up.fast = fast;
    rsx_fsr3_frame frame = {
        .colour = { o->im.img, o->fmt, VK_IMAGE_USAGE_SAMPLED_BIT, w, h },
        .depth  = { s_up.depth.img, VK_FORMAT_R32_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT, w, h },
        .motion = { s_up.motion.img, VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT, w, h },
        .output = { s_eobj[s_up.output].im.img, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                    s_eobj[s_up.output].w, s_eobj[s_up.output].h },
        .jitter_x = s_up.shift[0], .jitter_y = s_up.shift[1],
        .frame_ms = (float)((now - s_up.at) * 1000.0), .metres = s_scene.metres, .reset = cut };
    static int s_show = -1;
    if (s_show < 0) { const char* const asked = getenv("PS3RECOMP_UPSCALING_SHOW"); s_show = asked && atoi(asked); }
    frame.show_workings = s_show;
    if (frame.frame_ms < 1.0f) frame.frame_ms = 1.0f;
    if (frame.frame_ms > 100.0f) frame.frame_ms = 100.0f;
    vk_up_lens(&frame);
    s_up.at = now;

    const int batch = vk_eb_active();
    /* The upscaler uses again what it made for this one; in a race it is long done. */
    const u32 reused = s_up.recorded[(s_up.runs + 1u) % RSX_FSR3_FRAMES];
    if (reused && reused == s_eb_batch) vk_eng_flush_async();
    if (reused) vk_eb_wait_batch(reused);
    if (!(batch && s_eb_pending) && vk_begin()) return -1;
    s_up.recorded[s_up.runs++ % RSX_FSR3_FRAMES] = batch ? s_eb_batch : 0;
    vk_cmd_after_everything(s_vk.cmd);
    vk_gt_mark("upscaler: motion", s_up.w, s_up.h);
    vk_up_motion(cut);
    vk_gt_mark("upscaler: what moved", s_up.w, s_up.h);
    vk_up_place(&s_upo.frame[s_upo.now]);
    if (!cut) {
        vk_up_match();
        vk_up_moved();
    }
    vk_cmd_after_everything(s_vk.cmd);
    int failed = 0;
    if (fast) {
        const VkImageView textures[VK_FU_TEXTURES] = { o->im.view, s_up.depth.view, s_up.motion.view, s_eobj[s_up.picture[before]].im.view };
        vk_gt_mark("upscaler: fast", frame.output.w, frame.output.h);
        vk_fu_record(textures, into - VK_UP_PICTURE_FAST, w, h, frame.output.w, frame.output.h, s_up.shift, cut);
    } else {
        vk_gt_mark("upscaler: FSR", s_up.w, s_up.h);
        failed = rsx_fsr3_record(s_vk.cmd, &frame);
    }
    vk_cmd_after_everything(s_vk.cmd);
    if (batch) vk_eb_recorded();
    else vk_submit_and_wait();
    if (failed) {
        VK_LOG("upscaling: the upscaler refused a frame, it stays off\n");
        s_up.state = -1;
        return -1;
    }
    s_up.frames++;
    s_up.cuts += (u32)cut;
    if (s_up.frames == 100u || s_up.frames % 5000u == 0u)
        VK_LOG("upscaling: %u frames, %u cuts, camera %s at %.1f %.1f %.1f, near %.2f far %.0f, %.0f degrees; %u objects, %u moved, %u new, %u draws gone\n", s_up.frames, s_up.cuts,
               s_up.camera.exact ? "exact" : "worked out", s_up.view.eye[0], s_up.view.eye[1], s_up.view.eye[2],
               (double)frame.near_plane, (double)frame.far_plane, (double)frame.fov_y * 57.29578, s_upo.frame[s_upo.now].n, s_upo.moved, s_upo.lost, s_upo.gone);
    return 0;
}

/* Before a draw with pipeline P into the bound targets. Returns the texture unit + 1 that reads the
 * upscaler's picture for this draw, in place of the texture left in *was; 0 = nothing was changed. */
static u32 vk_up_before_draw(const vk_eng_pipe* P, u32* was)
{
    s_scene_samplers = 0;
    s_upo.take = 0;
    if (!vk_up_on()) return 0;
    const u32 target = s_eng_bound.rt[0];
    const vk_eng_obj* const t = vk_eng_get(target, VK_ENG_COLOR);
    if (!t) return 0;
    if (P->camera && vk_up_scene_size(t->w, t->h) && vk_up_perspective()) {
        if (!P->rs.color_mask) return 0;   /* depth alone: of the scene, or for a light's shadows */
        s_up.scene = target;
        s_up.scene_depth = s_eng_bound.depth;
        s_upo.take = vk_up_object_of_draw(target) && P->rs.depth_test && P->rs.depth_write;
        s_scene_samplers = s_up.works != 0;
        return 0;
    }
    if (!s_up.scene) return 0;
    const int picture = t->w == s_scene.width && t->h == s_scene.height && target != s_up.scene;
    if (!picture && !t->shown) return 0;
    for (u32 u = 0; u < RSX_BE_MAX_TEXTURES; u++) {
        if (!((s_e2.tex_mask >> u) & 1u) || !s_e2.tex[u] || s_eobj[s_e2.tex[u]].kind != VK_ENG_VIEW) continue;
        const vk_eng_obj* const view = &s_eobj[s_e2.tex[u]];
        if (picture && view->surface == s_up.scene) { s_up.copy = target; return 0; }
        if (!t->shown || !view->surface || (view->surface != s_up.copy && view->surface != s_up.scene)) continue;
        const u32 remap = view->remap, format = view->rsx_fmt;
        if (!s_up.done && vk_up_run(t)) return 0;
        s_up.done = 1;
        const u32 output = vk_eng_surface_view(NULL, s_up.output, remap, format);
        if (!output) return 0;
        *was = s_e2.tex[u];
        s_e2.tex[u] = output;
        return u + 1u;
    }
    return 0;
}

/* The shift of a draw with pipeline P into target t, in that target's pixels. Everything that shows the
 * scene's camera moves by the same part of the picture, the smaller pictures for effects too. */
static void vk_up_shift(const vk_eng_pipe* P, const vk_eng_obj* t, float* x, float* y)
{
    if (!s_up.works || !P->camera || !vk_up_on() || !vk_up_perspective()) return;
    const int half = t->w * 2u == s_scene.width && t->h * 2u == s_scene.height;
    if (!half && !vk_up_scene_size(t->w, t->h)) return;
    if (!P->rs.color_mask && s_eng_bound.depth != s_up.last_depth) return;   /* a light's */
    *x += s_up.shift[0] * (float)vk_px_w(t, t->w) / (float)s_up.w;
    *y += s_up.shift[1] * (float)vk_px_h(t, t->h) / (float)s_up.h;
}

/* At a present: the next frame starts. */
static void vk_up_presented(void)
{
    if (!vk_up_on()) { s_up.works = 0; return; }
    s_up.works = s_up.done;
    s_up.done = 0;
    if (s_up.view.set) s_up.before = s_up.view;
    s_up.view.set = 0;
    s_up.last_depth = s_up.scene_depth;
    s_up.scene = s_up.copy = s_up.scene_depth = 0;
    s_upo.now ^= 1u;
    s_upo.frame[s_upo.now].n = s_upo.draws = s_upo.last = 0;
    memset(s_upo.frame[s_upo.now].at, 0, sizeof s_upo.frame[0].at);
    s_up.shift[0] = s_up.shift[1] = 0.0f;
    if (s_up.works) rsx_fsr3_jitter(s_up.index++, s_up.phases, &s_up.shift[0], &s_up.shift[1]);
}

#endif /* RSX_VK_UPSCALE_H */
