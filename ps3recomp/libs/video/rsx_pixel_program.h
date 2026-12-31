/*
 * mnc: rsx_pixel_program.h: reads the blocks of rsx_pixel_values.h, for rsx_draw_engine.c (the only
 * file that includes this, besides its test).
 *
 * A block names a program of the title by its address. What a draw has to know about it (its size,
 * its structure, which rows of it are constants, and their values in the title's own copy) is kept
 * for each program and looked at again once a frame, not with every draw. The constants of a draw
 * are then those with the block's values put in.
 *
 * Not thread safe: for the one thread that executes RSX commands.
 */
#ifndef RSX_PIXEL_PROGRAM_H
#define RSX_PIXEL_PROGRAM_H

#include "ps3emu/ps3types.h"
#include "rsx_fp_decompiler.h"
#include "rsx_pixel_values.h"
#include <string.h>
#if defined(__SSE4_1__)
#include <smmintrin.h>
#endif

#define RSX_PIXEL_PROGRAM_ROWS  RSX_PIXEL_VALUES_ROWS
#define RSX_PIXEL_PROGRAM_BYTES (RSX_PIXEL_PROGRAM_ROWS * 16u)
#define RSX_PIXEL_PROGRAMS      1024u   /* a power of two */

typedef struct rsx_pixel_program {
    const u8* uc;           /* the title's program in guest memory; NULL: nothing kept here */
    u32 bytes;              /* its size as the title gives it */
    u32 looked;             /* the frame it was compared in last */
    rsx_fp_scan scan;       /* its constant_slots are not kept: constant_of has them */
    u16 constant_of[RSX_PIXEL_PROGRAM_ROWS];    /* a row's number among the constants, from 1; 0: an instruction */
    u32 own[RSX_PIXEL_PROGRAM_ROWS / 2u][4];    /* the constants in the title's copy, as rsx_fp_scan_constants gives them */
} rsx_pixel_program;

static u32 rsx_pixel_word(const u8* p)
{
    return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3];
}

/* The row that value i of a block replaces. rows: behind the values. */
static u32 rsx_pixel_row(const u8* rows, u32 i)
{
    return (u32)rows[i * 2u] << 8 | rows[i * 2u + 1u];
}

/* Is there a block at p, and no program? Reads 16 bytes. */
static int rsx_pixel_values_at(const u8* p)
{
    return !memcmp(p, RSX_PIXEL_VALUES_MARK, 16u);
}

/* What is known about the program at uc, for this frame. NULL when the scan cache does not keep it. */
static const rsx_pixel_program* rsx_pixel_program_get(const u8* uc, u32 bytes, u32 frame)
{
    static rsx_pixel_program s_kept[RSX_PIXEL_PROGRAMS];
    static rsx_fp_constant_block s_constants;
    rsx_pixel_program* p = &s_kept[(u32)(((uintptr_t)uc >> 4) * 0x9E3779B97F4A7C15ull >> 32) & (RSX_PIXEL_PROGRAMS - 1u)];
    if (p->uc == uc && p->bytes == bytes && p->looked == frame) return p;
    p->uc = NULL;
    if (!rsx_fp_scan_cached(uc, bytes, &p->scan) || p->scan.constants > RSX_PIXEL_PROGRAM_ROWS / 2u) return NULL;
    memset(p->constant_of, 0, sizeof p->constant_of);
    for (u32 i = 0; i < p->scan.constants; i++) p->constant_of[p->scan.constant_slots[i]] = (u16)(i + 1u);
    rsx_fp_scan_constants(&p->scan, uc, &s_constants);
    memcpy(p->own, s_constants.values, p->scan.constants * sizeof p->own[0]);
    p->scan.constant_slots = NULL;
    p->uc = uc;
    p->bytes = bytes;
    p->looked = frame;
    return p;
}

/* The program a block names. memory, memory_bytes: guest memory. The block must be readable in full.
 * Result: its microcode and *size, NULL when there is none. *kept is what is known about it. That is
 * NULL for a program the scan cache does not keep: then the result is a copy with the values in it,
 * good until the next call, to be treated like any other program. */
static const u8* rsx_pixel_program_of(const u8* block, u32 frame, const u8* memory, u64 memory_bytes,
                                      const rsx_pixel_program** kept, u32* size)
{
    static u8 s_copy[RSX_PIXEL_PROGRAM_BYTES];
    const u32 address = rsx_pixel_word(block + RSX_PIXEL_VALUES_PROGRAM);
    const u32 bytes = rsx_pixel_word(block + RSX_PIXEL_VALUES_BYTES);
    const u32 count = rsx_pixel_word(block + RSX_PIXEL_VALUES_COUNT);
    *kept = NULL;
    *size = 0;
    if (!memory || !address || bytes < 16u || bytes > RSX_PIXEL_PROGRAM_BYTES || count > RSX_PIXEL_VALUES_MOST ||
        (memory_bytes && (u64)address + bytes > memory_bytes)) return NULL;
    const u8* uc = memory + address;
    *kept = rsx_pixel_program_get(uc, bytes, frame);
    if (*kept) {
        *size = (*kept)->scan.size;
        return uc;
    }
    memcpy(s_copy, uc, bytes);
    const u8* value = block + RSX_PIXEL_VALUES_DATA;
    const u8* rows = value + count * 16u;
    for (u32 i = 0; i < count; i++, value += 16) {
        const u32 row = rsx_pixel_row(rows, i);
        if ((row + 1u) * 16u > bytes) continue;
        /* microcode has the halves of each word swapped */
        for (u32 b = 0; b < 16u; b++) s_copy[row * 16u + b] = value[b ^ 2u];
    }
    *size = rsx_fp_program_size(s_copy, bytes);
    return *size ? s_copy : NULL;
}

/* The constants of a draw: what rsx_fp_collect_constants would find in the program with the block's
 * values written into it. */
static void rsx_pixel_program_constants(const rsx_pixel_program* p, const u8* block, rsx_fp_constant_block* out)
{
    const u32 count = rsx_pixel_word(block + RSX_PIXEL_VALUES_COUNT);
    const u8* value = block + RSX_PIXEL_VALUES_DATA;
    const u8* rows = value + count * 16u;
    out->count = p->scan.constants;
    memcpy(out->values, p->own, p->scan.constants * sizeof p->own[0]);
    for (u32 i = 0; i < count; i++, value += 16) {
        const u32 row = rsx_pixel_row(rows, i);
        const u32 constant = row < RSX_PIXEL_PROGRAM_ROWS ? p->constant_of[row] : 0u;
        if (!constant) continue;   /* not a constant of this program: nothing would read it */
#if defined(__SSE4_1__)
        /* rsx_fp_sanitize_constant_word on all four at once, as in rsx_fp_scan_constants */
        const __m128i words = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)value),
            _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12));
        const __m128 absolute = _mm_castsi128_ps(_mm_and_si128(words, _mm_set1_epi32(0x7FFFFFFF)));
        const __m128 finite = _mm_cmple_ps(absolute, _mm_set1_ps(3.0e38f));   /* no for a NaN, too */
        const int all = _mm_movemask_ps(finite);
        if (all != 15) g_rsx_fp_nonfinite_constants += 4u - (u32)__builtin_popcount((unsigned)all);
        _mm_storeu_si128((__m128i*)out->values[constant - 1u], _mm_and_si128(words, _mm_castps_si128(finite)));
#else
        for (u32 c = 0; c < 4u; c++)
            out->values[constant - 1u][c] = rsx_fp_sanitize_constant_word(rsx_pixel_word(value + c * 4u));
#endif
    }
}

#endif /* RSX_PIXEL_PROGRAM_H */
