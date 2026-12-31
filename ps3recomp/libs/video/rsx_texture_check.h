/*
 * mnc: rsx_texture_check.h: whether guest textures changed, found out ahead of the draws that use
 * them, for rsx_draw_engine.c (the only file that includes this).
 *
 * Nothing tells the engine when the guest writes to a texture, so it hashes the bytes of every
 * texture a frame uses: a few samples of each, all bytes of the small ones, and all bytes of the
 * others in turn. That was a seventh of the RSX thread's work in Midnight Club LA, and the answer
 * is "the same as before" nearly every time.
 *
 * A second thread does it now. When a frame ends, the engine hands over the textures the frame
 * used, in the order it used them: the next frame uses nearly the same ones. The thread hashes one
 * after the other. When the RSX thread gets to a texture, the answer is there; if not, or if the
 * bytes did change, it hashes that texture itself, as it always did. So this thread only ever
 * says "unchanged", and every upload still goes with a hash made where the texture is used.
 *
 * What is different: a texture written after this thread looked, and before the frame's first draw
 * with it, is noticed one frame later. The engine therefore keeps textures that changed a short
 * while ago out of this (a video, a map redrawn every frame), and a texture the last frame did not
 * use was never in it.
 *
 * Linux only, like rsx_draw_queue.h. Elsewhere rsx_texcheck_unchanged always says no.
 */
#ifndef RSX_TEXTURE_CHECK_H
#define RSX_TEXTURE_CHECK_H

#include "ps3emu/ps3types.h"
#include "rsx_draw_engine.h"   /* RSX_DRAW_ENGINE_TEXTURE_CACHE */
#include "rsx_draw_queue.h"    /* its futex call and system headers */
#include <string.h>
#if defined(__AVX2__)
#include <immintrin.h>
#endif

/* The cheap look at a texture: 64 bytes out of every 2 KB, plus the last 64. */
#define RSX_TEXCHECK_STRIDE 2048u

/* Four hashes side by side, fed 32 bytes a step and folded into one at the end. In one chain each step waits for the
 * multiply before it, so the loop ran at 8 bytes per multiply latency, several times slower than memory delivers.
 *
 * One 32 by 32 bit multiply a lane, which AVX2 has; a whole 64 bit one takes it three. Each word is also added to its
 * neighbour's lane as it is, so no change of one word can cancel out in the product.
 *
 * With AVX2 written out: compilers did the turn of each lane, which AVX2 has no instruction for, in four general
 * registers, and moved the lanes there and back for every 32 bytes. Both ways give the same hashes. */
static const u64 rsx_texcheck_seed[4] = { 1469598103934665603ull, 0x9E3779B97F4A7C15ull,
                                          0xC2B2AE3D27D4EB4Full, 0x165667B19E3779F9ull };
static const u64 rsx_texcheck_key[4] = { 0xBE4BA423396CFEB8ull, 0x1CAD21F72C81017Cull,
                                         0xDB979083E96DD4DEull, 0x1F67B3B7A4A44072ull };
#if defined(__AVX2__)
typedef __m256i rsx_texcheck_lanes;
static inline rsx_texcheck_lanes rsx_texcheck_begin(void)
{
    return _mm256_loadu_si256((const __m256i*)(const void*)rsx_texcheck_seed);
}
static inline rsx_texcheck_lanes rsx_texcheck_mix(rsx_texcheck_lanes lanes, const u8* src)
{
    const __m256i word = _mm256_loadu_si256((const __m256i*)(const void*)src);
    const __m256i mixed = _mm256_xor_si256(word, _mm256_loadu_si256((const __m256i*)(const void*)rsx_texcheck_key));
    const __m256i turned = _mm256_or_si256(_mm256_slli_epi64(lanes, 23), _mm256_srli_epi64(lanes, 41));
    const __m256i product = _mm256_mul_epu32(mixed, _mm256_srli_epi64(mixed, 32));
    const __m256i neighbour = _mm256_shuffle_epi32(word, 0x4E);
    return _mm256_add_epi64(turned, _mm256_add_epi64(neighbour, product));
}
#else
typedef struct { u64 at[4]; } rsx_texcheck_lanes;
static inline rsx_texcheck_lanes rsx_texcheck_begin(void)
{
    rsx_texcheck_lanes lanes;
    memcpy(lanes.at, rsx_texcheck_seed, sizeof(lanes.at));
    return lanes;
}
static inline rsx_texcheck_lanes rsx_texcheck_mix(rsx_texcheck_lanes lanes, const u8* src)
{
    u64 word[4];
    memcpy(word, src, sizeof(word));
    for (u32 k = 0; k < 4; k++) {
        const u64 mixed = word[k] ^ rsx_texcheck_key[k];
        lanes.at[k] = (lanes.at[k] << 23 | lanes.at[k] >> 41) + word[k ^ 1u] + (mixed & 0xFFFFFFFFu) * (mixed >> 32);
    }
    return lanes;
}
#endif

/* The lanes as one hash, with the `bytes` at `rest` that made no whole step. */
static u64 rsx_texcheck_fold(rsx_texcheck_lanes lanes, const u8* rest, u32 bytes)
{
    u64 lane[4];
    memcpy(lane, &lanes, sizeof(lane));
    u64 hash = 1469598103934665603ull;
    for (u32 k = 0; k < 4; k++) {
        hash = (hash ^ lane[k]) * 0x9E3779B97F4A7C15ull;
        hash ^= hash >> 32;
    }
    for (u32 i = 0; i < bytes; i++) { hash ^= rest[i]; hash *= 1099511628211ull; }
    return hash;
}

/* The hash of all `bytes` at src. */
static u64 rsx_texcheck_hash_all(const u8* src, u32 bytes)
{
    rsx_texcheck_lanes lanes = rsx_texcheck_begin();
    u32 i = 0;
    for (; i + 32 <= bytes; i += 32) lanes = rsx_texcheck_mix(lanes, src + i);
    return rsx_texcheck_fold(lanes, src + i, bytes - i);
}

/* The hash of the samples. A rewrite of the whole texture (a video frame, a UI redraw, a streamed
 * replacement) changes it at once; a small write between them is left to the hash of all bytes. */
static u64 rsx_texcheck_hash_samples(const u8* src, u32 bytes)
{
    rsx_texcheck_lanes lanes = rsx_texcheck_begin();
    for (u32 i = 0; i + 64 <= bytes; i += RSX_TEXCHECK_STRIDE) {
#if defined(__GNUC__)
        /* every sample is a cache miss of its own, and too far from the last for the CPU to see it
         * coming: ask for the one eight steps on (past the end is harmless) */
        __builtin_prefetch(src + i + 8u * RSX_TEXCHECK_STRIDE);
#endif
        lanes = rsx_texcheck_mix(rsx_texcheck_mix(lanes, src + i), src + i + 32);
    }
    const u32 last = bytes < 64 ? bytes : 64;
    if (last == 64) lanes = rsx_texcheck_mix(rsx_texcheck_mix(lanes, src + bytes - 64), src + bytes - 32);
    return rsx_texcheck_fold(lanes, src, last == 64 ? 0 : last);
}

#if defined(__linux__) && defined(__x86_64__)

/* What is known about one texture, and what the thread is to find out. The RSX thread fills it
 * while `state` says neither POSTED nor BUSY. */
enum { RSX_TEXCHECK_IDLE, RSX_TEXCHECK_POSTED, RSX_TEXCHECK_BUSY, RSX_TEXCHECK_SAME, RSX_TEXCHECK_CHANGED };
typedef struct rsx_texcheck {
    const u8* src;          /* the texture's bytes in guest memory */
    u32 bytes;
    u32 all;                /* nonzero: compare all of them, not only the samples */
    u64 samples, content;   /* the hashes to compare with */
    u32 frame;              /* the frame the answer is for; the RSX thread's own */
    _Atomic u32 state;
} rsx_texcheck;

static struct {
    int started;                                    /* 0 not tried, 1 running, -1 cannot */
    _Alignas(64) _Atomic u32 serial;                /* futex: lists handed over so far (wraps) */
    _Atomic u32 count;                              /* textures in the list */
    _Atomic u16 list[RSX_DRAW_ENGINE_TEXTURE_CACHE];   /* their places in checks[], in order of use */
    rsx_texcheck checks[RSX_DRAW_ENGINE_TEXTURE_CACHE];
} s_texcheck;

static void* rsx_texcheck_main(void* unused)
{
    (void)unused;
    prctl(PR_SET_NAME, "rsx textures");
    for (;;) {
        const u32 serial = atomic_load(&s_texcheck.serial);
        const u32 count = atomic_load(&s_texcheck.count);
        /* A new list may come while this one is gone through. Its entries are as good as the old
         * ones, and what is missed is found in the next round. */
        for (u32 i = 0; i < count; i++) {
            rsx_texcheck* c = &s_texcheck.checks[atomic_load_explicit(&s_texcheck.list[i], memory_order_relaxed)];
            u32 posted = RSX_TEXCHECK_POSTED;
            if (!atomic_compare_exchange_strong(&c->state, &posted, RSX_TEXCHECK_BUSY)) continue;
            const int same = rsx_texcheck_hash_samples(c->src, c->bytes) == c->samples &&
                             (!c->all || rsx_texcheck_hash_all(c->src, c->bytes) == c->content);
            atomic_store_explicit(&c->state, same ? RSX_TEXCHECK_SAME : RSX_TEXCHECK_CHANGED, memory_order_release);
        }
        if (atomic_load(&s_texcheck.serial) == serial) rsx_queue_futex(&s_texcheck.serial, FUTEX_WAIT, serial);
    }
    return NULL;
}

/* 1 when the thread runs. The first call starts it. It lives as long as the process. */
static int rsx_texcheck_start(void)
{
    if (!s_texcheck.started) {
        const char* e = getenv("PS3RECOMP_ENG_TEXTURE_HELPER");
        pthread_t thread;
        s_texcheck.started = (e && *e == '0') || pthread_create(&thread, NULL, rsx_texcheck_main, NULL) ? -1 : 1;
        if (s_texcheck.started > 0) pthread_detach(thread);
        fprintf(stderr, "[rsx engine] texture helper %s\n", s_texcheck.started > 0 ? "on" : "off");
    }
    return s_texcheck.started > 0;
}

/* Puts the texture at place `index` on the list for `frame`, as number `at` of it. Returns 0, and
 * nothing is posted, when the thread is still busy with that place. */
static int rsx_texcheck_post(u32 at, u32 index, u32 frame, const u8* src, u32 bytes, u64 samples, u64 content, int all)
{
    rsx_texcheck* c = &s_texcheck.checks[index];
    u32 state = atomic_load_explicit(&c->state, memory_order_acquire);
    /* posted for the last frame and never looked at: taken back, or the thread was faster */
    if (state == RSX_TEXCHECK_POSTED && !atomic_compare_exchange_strong(&c->state, &state, RSX_TEXCHECK_IDLE)) return 0;
    if (state == RSX_TEXCHECK_BUSY) return 0;
    c->src = src;
    c->bytes = bytes;
    c->all = all != 0;
    c->samples = samples;
    c->content = content;
    c->frame = frame;
    atomic_store_explicit(&s_texcheck.list[at], (u16)index, memory_order_relaxed);
    atomic_store_explicit(&c->state, RSX_TEXCHECK_POSTED, memory_order_release);
    return 1;
}

/* The list is complete: `count` textures. */
static void rsx_texcheck_go(u32 count)
{
    atomic_store(&s_texcheck.count, count);
    atomic_fetch_add(&s_texcheck.serial, 1u);
    rsx_queue_futex(&s_texcheck.serial, FUTEX_WAKE, 1u);
}

/* 1: the texture at place `index` was looked at for `frame` and has not changed; *all says whether
 * all of its bytes were compared. 0: nothing is known, the caller has to look. */
static int rsx_texcheck_unchanged(u32 index, u32 frame, int* all)
{
    rsx_texcheck* c = &s_texcheck.checks[index];
    if (c->frame != frame) return 0;
    c->frame = frame - 1u;   /* one answer, for one use */
    u32 state = atomic_load_explicit(&c->state, memory_order_acquire);
    if (state == RSX_TEXCHECK_POSTED) {   /* the thread is behind: it need not do this one any more */
        atomic_compare_exchange_strong(&c->state, &state, RSX_TEXCHECK_IDLE);
        return 0;
    }
    *all = (int)c->all;
    return state == RSX_TEXCHECK_SAME;
}

/* Another texture is at place `index` now. */
static void rsx_texcheck_forget(u32 index, u32 frame) { s_texcheck.checks[index].frame = frame - 1u; }

#else
static int  rsx_texcheck_start(void) { return 0; }
static int  rsx_texcheck_post(u32 at, u32 index, u32 frame, const u8* src, u32 bytes, u64 samples, u64 content, int all)
{
    (void)at; (void)index; (void)frame; (void)src; (void)bytes; (void)samples; (void)content; (void)all;
    return 0;
}
static void rsx_texcheck_go(u32 count) { (void)count; }
static int  rsx_texcheck_unchanged(u32 index, u32 frame, int* all)
{
    (void)index; (void)frame; (void)all;
    return 0;
}
static void rsx_texcheck_forget(u32 index, u32 frame) { (void)index; (void)frame; }
#endif

#endif /* RSX_TEXTURE_CHECK_H */
