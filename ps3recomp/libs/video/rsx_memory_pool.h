/*
 * mnc: hands out ranges of one large block of GPU memory.
 *
 * A texture that gets memory of its own costs a call into the driver and the kernel when it is made and another
 * when it goes. Those calls take from some microseconds to tens of milliseconds, and a street that streams in brings
 * dozens of textures in one frame. The Vulkan backend allocates a few large blocks instead and places the textures in
 * them. This is the bookkeeping: which parts of a block are free. It knows nothing about Vulkan.
 *
 * The free ranges are kept sorted by offset and never touch each other. Not thread safe: the caller locks.
 */
#ifndef RSX_MEMORY_POOL_H
#define RSX_MEMORY_POOL_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct rsx_pool_range {
    uint64_t from;   /* offset in the block, bytes */
    uint64_t size;   /* bytes, never 0 */
} rsx_pool_range;

typedef struct rsx_pool_block {
    uint64_t        size;       /* of the whole block, bytes */
    uint64_t        free_bytes; /* sum of the free ranges */
    rsx_pool_range* free;       /* the free ranges by offset, malloc'ed */
    uint32_t        count;      /* how many there are */
    uint32_t        capacity;   /* how many `free` has room for */
} rsx_pool_block;

/* Makes the whole block free. Returns 0, or -1 without memory for the list. */
static inline int rsx_pool_init(rsx_pool_block* block, uint64_t size)
{
    memset(block, 0, sizeof *block);
    block->free = (rsx_pool_range*)malloc(64 * sizeof *block->free);
    if (!block->free) return -1;
    block->capacity = 64;
    block->size = block->free_bytes = size;
    block->free[0].from = 0;
    block->free[0].size = size;
    block->count = 1;
    return 0;
}

static inline void rsx_pool_release(rsx_pool_block* block)
{
    free(block->free);
    memset(block, 0, sizeof *block);
}

/* Room for one more range in the list. Returns 0, or -1 without memory. */
static inline int rsx_pool_reserve(rsx_pool_block* block)
{
    if (block->count < block->capacity) return 0;
    rsx_pool_range* const more = (rsx_pool_range*)realloc(block->free, 2 * (size_t)block->capacity * sizeof *more);
    if (!more) return -1;
    block->free = more;
    block->capacity *= 2;
    return 0;
}

/* Takes `size` bytes at a multiple of `alignment` (a power of two) out of the smallest free range that has
 * them. Returns 0 and the offset, or -1 when no range is large enough. */
static inline int rsx_pool_take(rsx_pool_block* block, uint64_t size, uint64_t alignment, uint64_t* offset)
{
    if (!size || size > block->free_bytes || rsx_pool_reserve(block)) return -1;
    uint32_t best = block->count;
    for (uint32_t i = 0; i < block->count; i++) {
        const uint64_t skipped = (alignment - block->free[i].from % alignment) % alignment;
        if (block->free[i].size < skipped || block->free[i].size - skipped < size) continue;
        if (best == block->count || block->free[i].size < block->free[best].size) best = i;
    }
    if (best == block->count) return -1;

    rsx_pool_range* const range = &block->free[best];
    const uint64_t end = range->from + range->size;
    const uint64_t at = (range->from + alignment - 1) & ~(alignment - 1);
    const uint64_t before = at - range->from;
    const uint64_t after = end - (at + size);
    if (before && after) {
        memmove(range + 2, range + 1, (block->count - best - 1) * sizeof *range);
        range[1].from = at + size;
        range[1].size = after;
        range->size = before;
        block->count++;
    } else if (before) {
        range->size = before;
    } else if (after) {
        range->from = at + size;
        range->size = after;
    } else {
        memmove(range, range + 1, (block->count - best - 1) * sizeof *range);
        block->count--;
    }
    block->free_bytes -= size;
    *offset = at;
    return 0;
}

/* Gives back a range that rsx_pool_take handed out. It joins the free ranges next to it. Returns 0, or -1
 * without memory for a longer list: the range is lost then. */
static inline int rsx_pool_give(rsx_pool_block* block, uint64_t from, uint64_t size)
{
    if (rsx_pool_reserve(block)) return -1;
    uint32_t low = 0, high = block->count;   /* the first free range behind the one given back */
    while (low < high) {
        const uint32_t middle = (low + high) / 2;
        if (block->free[middle].from < from) low = middle + 1;
        else high = middle;
    }
    rsx_pool_range* const next = &block->free[low];
    const int joins_before = low > 0 && next[-1].from + next[-1].size == from;
    const int joins_after = low < block->count && from + size == next->from;
    if (joins_before && joins_after) {
        next[-1].size += size + next->size;
        memmove(next, next + 1, (block->count - low - 1) * sizeof *next);
        block->count--;
    } else if (joins_before) {
        next[-1].size += size;
    } else if (joins_after) {
        next->from = from;
        next->size += size;
    } else {
        memmove(next + 1, next, (block->count - low) * sizeof *next);
        next->from = from;
        next->size = size;
        block->count++;
    }
    block->free_bytes += size;
    return 0;
}

#endif
