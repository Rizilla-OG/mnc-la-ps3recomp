/*
 * mnc: rsx_mesh_packed.h -- what an Edge geometry job does to vertices, for meshes drawn without it
 *
 * An Edge geometry job unpacks positions and unit vectors on an SPU and hands the RSX the result.
 * A mesh the engine draws without that job (RSX_DSP_MESH_PACKED, rsx_dispatch.h) has its attributes
 * read in their packed form by the ordinary vertex fetch, as integers; the first two functions then
 * turn them into what the job would have written. The others do three more things the job does: move a
 * mesh by its bones (RSX_DSP_MESH_SKIN) and, for Midnight Club LA, mirror one (RSX_DSP_MESH_MIRROR) and
 * dent a car (RSX_DSP_MESH_DENTS). Header only, so that a test and the title's port can use the same code.
 */
#ifndef PS3RECOMP_RSX_MESH_PACKED_H
#define PS3RECOMP_RSX_MESH_PACKED_H

#include "rsx_dispatch.h"

#include <math.h>
#include <string.h>

/* A position: three unsigned 16-bit integers, to which the mesh adds an offset, in steps of 1/4096.
 * v holds them as the fetch reads them, signed. Every step here is exact. */
static inline void rsx_mesh_unpack_position(float v[4], const s32 offset[3])
{
    for (u32 k = 0; k < 3u; k++)
        v[k] = (v[k] + (v[k] < 0.0f ? 65536.0f : 0.0f) + (float)offset[k]) * (1.0f / 4096.0f);
}

/* A unit vector: 24 bits, the first byte on top. 10 bits each for the two smaller parts in the order
 * x, y, z, 2 bits for the axis of the largest one, a bit that is set when the fourth part is 1 and
 * not -1, a bit that is set when the largest one is positive. v holds the three bytes. keep_sign: 0
 * makes the fourth part 1.
 * mnc: guess, the two ends of the 10-bit range are fitted to the job's output (100,000 vectors, none
 * further off than the output's own steps). */
static inline void rsx_mesh_unpack_unit(float v[4], int keep_sign)
{
    const float lowest = -0.70703125f, step = (0.707068f + 0.70703125f) / 1023.0f;
    const u32 word = (u32)v[0] << 16 | (u32)v[1] << 8 | (u32)v[2];
    const float a = (float)(word >> 14) * step + lowest;
    const float b = (float)(word >> 4 & 1023u) * step + lowest;
    const float rest = 1.0f - a * a - b * b;
    const float largest = (word & 1u ? 1.0f : -1.0f) * sqrtf(rest > 0.0f ? rest : 0.0f);
    const u32 axis = word >> 2 & 3u;
    v[0] = axis == 0u ? largest : a;
    v[1] = axis == 0u ? a : axis == 1u ? largest : b;
    v[2] = axis >= 2u ? largest : b;
    v[3] = !keep_sign || (word & 2u) ? 1.0f : -1.0f;
}

/* 1 / x, x not negative, as the SPU estimates it (its frest instruction alone): up to 3% off. The job
 * divides with it, and a mirrored mesh is up to a metre and a half off without the same error. */
static inline float rsx_mesh_spu_reciprocal(float x)
{
    static const u32 fraction[32] = {
        0x7FFBE0, 0x7F87A6, 0x70EF72, 0x708B40, 0x638B12, 0x633AEA, 0x5792C4, 0x574AA0,
        0x4CCA7E, 0x4C9262, 0x430A44, 0x42D62A, 0x3A2E12, 0x39FDFA, 0x3215E4, 0x31F1D2,
        0x2AA9BE, 0x2A85AC, 0x23D59A, 0x23BD8E, 0x1D8576, 0x1D8576, 0x17AD5A, 0x17AD5A,
        0x124543, 0x124543, 0x0D392D, 0x0D392D, 0x08851A, 0x08851A, 0x041D07, 0x041D07
    };
    u32 bits;
    memcpy(&bits, &x, sizeof bits);
    const u32 exponent = bits >> 23 & 0xFFu;
    if (exponent == 0 || exponent > 252u) return exponent ? 0.0f : 3.0e38f;
    bits = (253u - exponent) << 23 | fraction[bits >> 18 & 31u];
    memcpy(&x, &bits, sizeof x);
    return x;
}

/* A mirrored mesh (RSX_DSP_MESH_MIRROR): the level its vertices are mirrored at has limits of their
 * own for every vertex, four bytes: the lowest level in whole units and 255ths of one, from -29 up,
 * then the distances to a middle and to the highest one in 32/255ths. */
typedef struct rsx_mesh_mirror_limit {
    float low, middle, high;
    float per_low, per_high;         /* one over the distance below and above the middle, estimated */
} rsx_mesh_mirror_limit;

static inline rsx_mesh_mirror_limit rsx_mesh_mirror_limits(const u8 p[4])
{
    rsx_mesh_mirror_limit limit;
    limit.low = (float)p[0] + (float)p[1] * (1.0f / 255.0f) - 29.0f;
    limit.middle = limit.low + (float)p[2] * (32.0f / 255.0f);
    limit.high = limit.middle + (float)p[3] * (32.0f / 255.0f);
    limit.per_low = rsx_mesh_spu_reciprocal(limit.middle - limit.low);
    limit.per_high = rsx_mesh_spu_reciprocal(limit.high - limit.middle);
    return limit;
}

/* The height of a mirrored vertex: as far below the level as it was above it. What was below the
 * level already ends up on it. */
static inline float rsx_mesh_mirror(float height, const rsx_mesh_mirror_limit* limit, float level)
{
    float at = limit->high;
    if (level <= limit->high) {
        const int upper = level > limit->middle;
        const float from = upper ? limit->middle : limit->low, to = upper ? limit->high : limit->middle;
        float part = (level - from) * (upper ? limit->per_high : limit->per_low);
        part = part > 1.0f ? 1.0f : part > 0.0f ? part : 0.0f;
        at = from + (to - from) * part;
    }
    return height > at ? at - (height - at) : at;
}

/* 1 / sqrt(x), x not negative, as the SPU makes it with frsqest and fi: 12 bits or so are right. */
static inline float rsx_mesh_spu_reciprocal_root(float x)
{
    /* the estimate's fraction, for the top bits of x: 13 bits of value, 10 bits of slope */
    static const u32 fraction[64] = {
        0x350160, 0x34E954, 0x2F993D, 0x2F993D, 0x2AA523, 0x2AA523, 0x26190D, 0x26190D,
        0x21E4F9, 0x21E4F9, 0x1E00E9, 0x1E00E9, 0x1A5CD9, 0x1A5CD9, 0x16F8CB, 0x16F8CB,
        0x13CCC0, 0x13CCC0, 0x10CCB3, 0x10CCB3, 0x0E00AA, 0x0E00AA, 0x0B58A1, 0x0B58A1,
        0x08D498, 0x08D498, 0x067491, 0x067491, 0x043089, 0x043089, 0x020C83, 0x020C83,
        0x7FFDF4, 0x7FD1DE, 0x7859C8, 0x783DBA, 0x71559C, 0x71559C, 0x6AE57C, 0x6AE57C,
        0x64F561, 0x64F561, 0x5F7149, 0x5F7149, 0x5A4D33, 0x5A4D33, 0x55811F, 0x55811F,
        0x51050F, 0x51050F, 0x4CC8FE, 0x4CC8FE, 0x48D0F0, 0x48D0F0, 0x4510E4, 0x4510E4,
        0x4180D7, 0x4180D7, 0x3E24CC, 0x3E24CC, 0x3AF4C3, 0x3AF4C3, 0x37E8BA, 0x37E8BA
    };
    u32 bits;
    memcpy(&bits, &x, sizeof bits);
    u32 exponent = bits >> 23 & 0xFFu;
    if (exponent == 0) return 0.0f;
    exponent = 190u - (exponent + 1u) / 2u;
    const u32 estimate = fraction[bits >> 18 & 63u];
    /* the line through the estimate, in 1/2^32: between 7/8 and 2 */
    u64 value = ((u64)(0x2000u | estimate >> 10) << 19) - (u64)(estimate & 0x3FFu) * (bits & 0x7FFFFu);
    if (value < 1ull << 32) { value <<= 1; exponent--; }
    bits = exponent << 23 | ((u32)(value >> 9) & 0x7FFFFFu);
    memcpy(&x, &bits, sizeof x);
    return x;
}

/* Makes v one long. The job adds the squares up in another order for y than for x and z. */
static inline void rsx_mesh_spu_normalize(float v[3])
{
    const float x = v[0] * v[0], y = v[1] * v[1], z = v[2] * v[2];
    const float xz_scale = rsx_mesh_spu_reciprocal_root(x + y + z);
    const float y_scale = rsx_mesh_spu_reciprocal_root(y + z + x);
    v[0] *= xz_scale;
    v[1] *= y_scale;
    v[2] *= xz_scale;
}

/* The dents of a car (RSX_DSP_MESH_DENTS), as they act on one part of it. */
#define RSX_MESH_DENT_BYTES (64u * 64u * 4u)
typedef struct rsx_mesh_dents {
    const u8* table;    /* 64 rows of 64 texels, looked up by the direction from the car's middle: x along a
                         * row, z from row to row. A dent is as deep as the product of bytes 2 and 3. */
    float offset[3];    /* from the part to the car */
    float toward[3];    /* the point in the car that dents go towards */
    float strength;     /* how far the deepest one goes */
} rsx_mesh_dents;

/* A half float, as toward and strength come. */
static inline float rsx_mesh_half(u32 half)
{
    const u32 exponent = half >> 10 & 31u, fraction = half & 1023u;
    const float value = exponent ? ldexpf(1.0f + (float)fraction / 1024.0f, (int)exponent - 15) : ldexpf((float)fraction, -24);
    return half & 0x8000u ? -value : value;
}

/* A number for what is in a table of dents, 0 when nothing is. The job only ever looks at every fourth
 * texel of a row, so the others do not count. */
static inline u32 rsx_mesh_dents_hash(const u8* table)
{
    u32 lanes[8] = { 1, 2, 3, 4, 5, 6, 7, 8 }, any = 0;
    for (u32 i = 0; i < RSX_MESH_DENT_BYTES / 16u; i += 8u)
        for (u32 k = 0; k < 8u; k++) {
            const u8* const texel = table + (i + k) * 16u;
            const u32 dent = texel[2] && texel[3] ? (u32)texel[2] << 8 | texel[3] : 0;
            any |= dent;
            lanes[k] = (lanes[k] ^ dent) * 0x9E3779B1u;
            lanes[k] ^= lanes[k] >> 15;
        }
    u32 hash = 0;
    for (u32 k = 0; k < 8u; k++) hash = (hash ^ lanes[k]) * 0x85EBCA77u ^ hash >> 13;
    return any ? hash | 1u : 0;
}

/* A number for a table of dents together with how it acts on a part: its hash, the offset's three floats,
 * then the point and the strength in two words, as RSX_DSP_MESH_DENTS has them. Never 0. */
static inline u32 rsx_mesh_dents_state(u32 hash, const u32 offset[3], const u32 toward[2])
{
    const u32 words[5] = { offset[0], offset[1], offset[2], toward[0], toward[1] };
    for (u32 i = 0; i < 5u; i++) {
        hash = (hash ^ words[i]) * 0x9E3779B1u;
        hash ^= hash >> 15;
    }
    return hash | 1u;
}

/* How deep the dent of a texel is, 0 to 1. Of every four texels in a row only the first is used: the job
 * loads 16 bytes, which the SPU does from a multiple of 16. */
static inline float rsx_mesh_dent_depth(const u8* table, u32 column, u32 row)
{
    const u8* const texel = table + (row * 64u + (column & ~3u)) * 4u;
    const float part = 0x1.0101p-8f;   /* 1/255, rounded down as the job's constant is */
    return (float)texel[3] * part * ((float)texel[2] * part);
}

/* A place in a table, from 0 on, to a column or row. */
static inline u32 rsx_mesh_dent_index(float at)
{
    return at < 0.0f ? 0 : at < 63.0f ? (u32)at : 63u;
}

/* Moves a vertex into its dent. normal and tangent: both, for a part that has both; the normal then turns
 * with the slope of the dent. With the CPU rounding towards zero, as the SPU does, the position comes out
 * bit for bit as the job has it, so that a depth pass by the job and a color pass without it still match. */
static inline void rsx_mesh_dent(const rsx_mesh_dents* dents, float position[4], float normal[4], const float tangent[4])
{
    float from_middle[3], inwards[3];
    for (u32 k = 0; k < 3u; k++) {
        const float at = position[k] + dents->offset[k];
        from_middle[k] = at;
        inwards[k] = dents->toward[k] - at;
    }
    rsx_mesh_spu_normalize(from_middle);
    rsx_mesh_spu_normalize(inwards);
    const float x = 63.0f * fmaf(from_middle[0], 0.5f, 0.5f), z = 63.0f * fmaf(from_middle[2], 0.5f, 0.5f);
    const u32 column = rsx_mesh_dent_index(x), row = rsx_mesh_dent_index(z);
    const float depth = rsx_mesh_dent_depth(dents->table, column, row);
    const float distance = depth * dents->strength;
    for (u32 k = 0; k < 3u; k++) position[k] = fmaf(inwards[k], distance, position[k]);
    if (!normal || !tangent) return;

    const float along_x = rsx_mesh_dent_depth(dents->table, rsx_mesh_dent_index(x + 1.0f), row) - depth;
    const float along_z = rsx_mesh_dent_depth(dents->table, column, rsx_mesh_dent_index(z + 1.0f)) - depth;
    float turned[3];
    for (u32 k = 0; k < 3u; k++) {
        const u32 next = (k + 1u) % 3u, last = (k + 2u) % 3u;
        const float bitangent = (tangent[next] * normal[last] - tangent[last] * normal[next]) * tangent[3];
        turned[k] = normal[k] - tangent[k] * along_x - bitangent * along_z;
    }
    rsx_mesh_spu_normalize(turned);
    memcpy(normal, turned, sizeof turned);
}

/* A bone: a matrix from the mesh to where the bone has it, kept by diagonals, as the job uses it: what
 * x, y, z add to x, y, z, then what y, z, x add to them, then z, x, y, then the offset. */
typedef struct rsx_mesh_bone {
    float diagonal[4][4];
} rsx_mesh_bone;

/* A bone as the job gets it: three rows of four big-endian floats. */
static inline void rsx_mesh_read_bone(rsx_mesh_bone* bone, const u8 rows[48])
{
    for (u32 row = 0; row < 3u; row++)
        for (u32 k = 0; k < 4u; k++) {
            const u8* const p = rows + (row * 4u + k) * 4u;
            const u32 bits = (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3];
            memcpy(&bone->diagonal[k == 3u ? 3u : (k + 3u - row) % 3u][row], &bits, sizeof bits);
        }
    for (u32 k = 0; k < 4u; k++) bone->diagonal[k][3] = 0.0f;
}

/* The matrix that moves a vertex. weights: up to four pairs, a weight in 255ths and the number of its bone. The
 * weights of a vertex add up to 255.
 * This and rsx_mesh_skin give the job's result to the last bit if the caller rounds toward zero, as an SPU
 * does. It matters: a game may draw a mesh in one pass through the job and in another without it, and
 * compare the depths. So a vertex with one bone gets it times 255 * (1/255), a little less than 1, too. */
static inline void rsx_mesh_blend_bones(const rsx_mesh_bone* bones, const u8 weights[8], rsx_mesh_bone* blend)
{
    const float part = 0x1.0101p-8f;   /* 1/255, rounded down as the job's constant is */
    const rsx_mesh_bone* bone = &bones[weights[1]];
    float weight = (float)weights[0] * part;
    for (u32 d = 0; d < 4u; d++)
        for (u32 k = 0; k < 4u; k++) blend->diagonal[d][k] = bone->diagonal[d][k] * weight;
    if (weights[0] == 255u) return;
    for (u32 i = 1; i < 4u; i++) {
        if (!weights[i * 2u]) continue;
        weight = (float)weights[i * 2u] * part;
        bone = &bones[weights[i * 2u + 1u]];
        for (u32 d = 0; d < 4u; d++)
            for (u32 k = 0; k < 4u; k++) blend->diagonal[d][k] = fmaf(bone->diagonal[d][k], weight, blend->diagonal[d][k]);
    }
}

/* Moves a position (offset 1) or turns a direction (offset 0) and puts it at out. The fourth part stays, and a
 * direction may end up a little shorter than one, as the job has it. */
static inline void rsx_mesh_skin(const rsx_mesh_bone* bone, const float v[4], float offset, float out[4])
{
    const float first[4] = { v[0], v[1], v[2], 0.0f };
    const float second[4] = { v[1], v[2], v[0], 0.0f };
    const float third[4] = { v[2], v[0], v[1], 0.0f };
    float moved[4];
    for (u32 k = 0; k < 4u; k++) moved[k] = fmaf(bone->diagonal[0][k], first[k], bone->diagonal[3][k] * offset);
    for (u32 k = 0; k < 4u; k++) moved[k] = fmaf(bone->diagonal[1][k], second[k], moved[k]);
    for (u32 k = 0; k < 4u; k++) moved[k] = fmaf(bone->diagonal[2][k], third[k], moved[k]);
    moved[3] = v[3];
    memcpy(out, moved, sizeof moved);
}

#endif
