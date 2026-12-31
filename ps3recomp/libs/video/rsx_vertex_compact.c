#include "rsx_vertex_compact.h"
#include "rsx_commands.h"
#include "rsx_vertex_formats.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* mnc: RSX_VERTEX_STATS=1 prints every two seconds what the vertex path was asked to do, to
 * tell which shortcut would pay: how many index references a draw has against the vertices
 * it uses and the range they span, which source types are decoded, and how much of the
 * source data is byte for byte what the same range held the last time it was drawn (data a
 * cache of decoded vertices would not decode again). Off, it costs one test per draw. */
#define RSX_VSTATS_SLOTS 65536u
typedef struct rsx_vstats_source {
    const u8* base;       /* first source byte of the range, as mapped on the host */
    u32 bytes;
    u64 hash;
} rsx_vstats_source;
static struct {
    u64 draws, refs, unique, span, sparse;          /* rsx_vertex_remap_build */
    u64 runs, run_verts, run_attrs, gather_attrs;   /* draws taken as a run; attributes decoded each way */
    u64 fetches, verts, range_verts, inline_draws;  /* rsx_vertex_fetch_many */
    u64 attr_verts[8];                              /* by RSX_VTX_TYPE_* */
    u64 same, changed, fresh;                       /* source ranges against their last draw */
    u64 same_bytes, changed_bytes, fresh_bytes;
    u64 last_ns;
} s_vstats;
static rsx_vstats_source* s_vstats_sources;
static int s_vstats_on = -1;

static int rsx_vstats_enabled(void)
{
    if (s_vstats_on < 0) {
        s_vstats_on = getenv("RSX_VERTEX_STATS") != NULL;
        if (s_vstats_on)
            s_vstats_sources = (rsx_vstats_source*)calloc(RSX_VSTATS_SLOTS, sizeof(rsx_vstats_source));
    }
    return s_vstats_on;
}

static void rsx_vstats_print(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    const u64 ns = (u64)now.tv_sec * 1000000000ull + (u64)now.tv_nsec;
    if (!s_vstats.last_ns) s_vstats.last_ns = ns;
    if (ns - s_vstats.last_ns < 2000000000ull)
        return;
    fprintf(stderr,
        "[vstats] draws=%llu refs=%llu unique=%llu span=%llu sparse=%llu runs=%llu run_verts=%llu "
        "run_attrs=%llu gather_attrs=%llu | fetches=%llu verts=%llu "
        "range=%llu inline=%llu | s16n=%llu f32=%llu f16=%llu u8n=%llu s16=%llu cmp=%llu u8=%llu | "
        "src same=%llu (%llu KB) changed=%llu (%llu KB) new=%llu (%llu KB)\n",
        (unsigned long long)s_vstats.draws, (unsigned long long)s_vstats.refs,
        (unsigned long long)s_vstats.unique, (unsigned long long)s_vstats.span,
        (unsigned long long)s_vstats.sparse, (unsigned long long)s_vstats.runs,
        (unsigned long long)s_vstats.run_verts, (unsigned long long)s_vstats.run_attrs,
        (unsigned long long)s_vstats.gather_attrs, (unsigned long long)s_vstats.fetches,
        (unsigned long long)s_vstats.verts, (unsigned long long)s_vstats.range_verts,
        (unsigned long long)s_vstats.inline_draws,
        (unsigned long long)s_vstats.attr_verts[1], (unsigned long long)s_vstats.attr_verts[2],
        (unsigned long long)s_vstats.attr_verts[3], (unsigned long long)s_vstats.attr_verts[4],
        (unsigned long long)s_vstats.attr_verts[5], (unsigned long long)s_vstats.attr_verts[6],
        (unsigned long long)s_vstats.attr_verts[7],
        (unsigned long long)s_vstats.same, (unsigned long long)(s_vstats.same_bytes >> 10),
        (unsigned long long)s_vstats.changed, (unsigned long long)(s_vstats.changed_bytes >> 10),
        (unsigned long long)s_vstats.fresh, (unsigned long long)(s_vstats.fresh_bytes >> 10));
    memset(&s_vstats, 0, sizeof(s_vstats));
    s_vstats.last_ns = ns;
}

/* One fetch: counts its vertices by source type, and compares the bytes of the first
 * attribute's source range with what that range held when it was last drawn. */
static void rsx_vstats_fetch(const rsx_vertex_fetch_plan* plan, u32 count)
{
    s_vstats.fetches++;
    s_vstats.verts += count;
    if (plan->inline_data) s_vstats.inline_draws++;
    for (u32 slot = 0; slot < plan->layout.count; slot++) {
        const rsx_vertex_fetch_attr* fetch = &plan->attr[plan->layout.attrs[slot]];
        s_vstats.attr_verts[fetch->desc.type & 7u] += count;
    }
    if (plan->layout.count && s_vstats_sources) {
        const rsx_vertex_fetch_attr* fetch = &plan->attr[plan->layout.attrs[0]];
        if (fetch->stable_base && fetch->stable_last >= fetch->stable_first) {
            const u32 bytes = (fetch->stable_last - fetch->stable_first) * fetch->stride + fetch->elem_size;
            u64 hash = 0x9E3779B97F4A7C15ull;
            u32 at = 0;
            for (; at + 8u <= bytes; at += 8u) {
                u64 word;
                memcpy(&word, fetch->stable_base + at, 8);
                hash = (hash ^ word) * 0xff51afd7ed558ccdull;
                hash ^= hash >> 29;
            }
            for (; at < bytes; at++)
                hash = (hash ^ fetch->stable_base[at]) * 0x100000001B3ull;
            s_vstats.range_verts += (u64)(fetch->stable_last - fetch->stable_first) + 1u;
            const u64 key = ((u64)(uintptr_t)fetch->stable_base * 0x9E3779B97F4A7C15ull) >> 48;
            rsx_vstats_source* source = &s_vstats_sources[key & (RSX_VSTATS_SLOTS - 1u)];
            if (source->base != fetch->stable_base || source->bytes != bytes) {
                s_vstats.fresh++;
                s_vstats.fresh_bytes += bytes;
            } else if (source->hash == hash) {
                s_vstats.same++;
                s_vstats.same_bytes += bytes;
            } else {
                s_vstats.changed++;
                s_vstats.changed_bytes += bytes;
            }
            source->base = fetch->stable_base;
            source->bytes = bytes;
            source->hash = hash;
        }
    }
    rsx_vstats_print();
}

static float rsx_compact_be_f32(const u8* p)
{
    const u32 w = ((u32)p[0] << 24) | ((u32)p[1] << 16) |
                  ((u32)p[2] << 8) | (u32)p[3];
    float f;
    memcpy(&f, &w, sizeof(f));
    return f;
}

static float rsx_compact_be_f16(const u8* p)
{
    const u16 h = (u16)((p[0] << 8) | p[1]);
    const u32 sign = (u32)(h >> 15) << 31;
    const u32 exp = (h >> 10) & 0x1F;
    const u32 man = h & 0x3FF;
    u32 out;
    if (exp == 0)
        out = sign;
    else if (exp == 31)
        out = sign | 0x7F800000u | (man << 13);
    else
        out = sign | ((exp + 112) << 23) | (man << 13);
    float f;
    memcpy(&f, &out, sizeof(f));
    return f;
}

int rsx_vertex_decode_element(
    u32 type, u32 size, const u8* source, float out[4])
{
    if (!source || !out)
        return 0;
    out[0] = out[1] = out[2] = 0.0f;
    out[3] = 1.0f;
    for (u32 component = 0; component < size && component < 4;
         component++) {
        switch (type) {
        case RSX_VTX_TYPE_FLOAT:
            out[component] = rsx_compact_be_f32(source + component * 4);
            break;
        case RSX_VTX_TYPE_HALF:
            out[component] = rsx_compact_be_f16(source + component * 2);
            break;
        case RSX_VTX_TYPE_UNORM8:
            out[component] = source[component] / 255.0f;
            break;
        case RSX_VTX_TYPE_UINT8:
            out[component] = (float)source[component];
            break;
        case RSX_VTX_TYPE_SNORM16: {
            const s16 value = (s16)(
                (source[component * 2] << 8) | source[component * 2 + 1]);
            out[component] = value / 32767.0f;
            break;
        }
        case RSX_VTX_TYPE_SINT16: {
            const s16 value = (s16)(
                (source[component * 2] << 8) | source[component * 2 + 1]);
            out[component] = (float)value;
            break;
        }
        case RSX_VTX_TYPE_CMP32: {
            const u32 word =
                ((u32)source[0] << 24) | ((u32)source[1] << 16) |
                ((u32)source[2] << 8) | (u32)source[3];
            s32 x = (s32)(word & 0x7FF);
            s32 y = (s32)((word >> 11) & 0x7FF);
            s32 z = (s32)((word >> 22) & 0x3FF);
            if (x & 0x400) x -= 0x800;
            if (y & 0x400) y -= 0x800;
            if (z & 0x200) z -= 0x400;
            out[0] = (float)x / 1023.0f;
            out[1] = (float)y / 1023.0f;
            out[2] = (float)z / 511.0f;
            out[3] = 1.0f;
            return 1;
        }
        default:
            return 0;
        }
    }
    return 1;
}

void rsx_vertex_layout_plan_init(
    rsx_vertex_layout_plan* plan, u32 input_mask)
{
    if (!plan)
        return;
    memset(plan, 0, sizeof(*plan));
    plan->mask = input_mask & 0xFFFFu;
    for (u32 attr = 0; attr < RSX_DSP_NUM_VERTEX_ATTR; attr++)
        plan->slot_by_attr[attr] = -1;
    for (u32 attr = 0; attr < RSX_DSP_NUM_VERTEX_ATTR; attr++) {
        if (!(plan->mask & (1u << attr)))
            continue;
        const u32 slot = plan->count++;
        plan->attrs[slot] = (u8)attr;
        plan->slot_by_attr[attr] = (s8)slot;
    }
    plan->stride = (u32)plan->count * 16u;
}

void rsx_vertex_fetch_default(const rsx_dispatch* rsx, u32 attr, float out[4])
{
    rsx_dsp_vertex_default(rsx, attr, out);
    if (attr != 3)
        return;
    const u32 base = (0x1C00u + attr * 0x10u) >> 2;
    const u32 written = rsx->seen[base] | rsx->seen[base + 1] |
        rsx->seen[base + 2] | rsx->seen[base + 3];
    /* Preserve the legacy white color fallback only for an unwritten
     * attribute. An explicit (0,0,0,1) is shader input, even when it equals
     * the hardware default; a shader may swizzle x into output alpha. */
    if (!written && out[0] == 0.0f && out[1] == 0.0f &&
        out[2] == 0.0f && out[3] == 1.0f)
        out[0] = out[1] = out[2] = 1.0f;
}

void rsx_vertex_fetch_plan_init(
    rsx_vertex_fetch_plan* plan, const rsx_dispatch* rsx,
    const rsx_vertex_layout_plan* layout,
    rsx_vertex_guest_ptr_fn guest_ptr, void* guest_user)
{
    if (!plan || !rsx || !layout)
        return;
    memset(plan, 0, sizeof(*plan));
    plan->layout = *layout;
    plan->base_offset = rsx_dsp_vertex_data_base_offset(rsx);
    plan->divider_mask = rsx_dsp_reg(rsx, 0x1FC0);
    plan->guest_ptr = guest_ptr;
    plan->guest_user = guest_user;
    for (u32 attr = 0; attr < RSX_DSP_NUM_VERTEX_ATTR; attr++) {
        rsx_vertex_fetch_attr* fetch = &plan->attr[attr];
        rsx_dsp_get_vertex_attr(rsx, attr, &fetch->desc);
        fetch->elem_size =
            rsx_vertex_attrib_size(fetch->desc.type, fetch->desc.size);
        fetch->stride =
            fetch->desc.stride ? fetch->desc.stride : fetch->elem_size;
        rsx_vertex_fetch_default(rsx, attr, fetch->default_value);
    }
}

u32 rsx_vertex_inline_layout(
    const rsx_dispatch* rsx, u32 offsets[RSX_DSP_NUM_VERTEX_ATTR])
{
    u32 packed = 0, declared = 0;
    for (u32 attr = 0; attr < RSX_DSP_NUM_VERTEX_ATTR; attr++) {
        rsx_dsp_vertex_attr desc;
        rsx_dsp_get_vertex_attr(rsx, attr, &desc);
        if (offsets)
            offsets[attr] = packed;
        if (!desc.type || !desc.size)
            continue;
        packed += rsx_vertex_attrib_size(desc.type, desc.size);
        if (desc.stride > declared)
            declared = desc.stride;
    }
    return declared ? declared : packed;
}

void rsx_vertex_fetch_plan_set_inline(
    rsx_vertex_fetch_plan* plan, const rsx_dispatch* rsx,
    const u8* data, u32 bytes)
{
    if (!plan)
        return;
    plan->inline_data = NULL;
    plan->inline_bytes = 0;
    if (!data || !bytes || !rsx)
        return;
    plan->inline_stride = rsx_vertex_inline_layout(rsx, plan->inline_off);
    plan->inline_data = data;
    plan->inline_bytes = bytes;
}

/* mnc: the two below; `run` is the caller's word that refs is one run of consecutive ascending
 * vertex ids under one base index */
static void rsx_vertex_fetch_plan_prepare_impl(
    rsx_vertex_fetch_plan* plan, const rsx_vertex_ref* refs, u32 count, int run)
{
    if (!plan)
        return;
    /* Ordinary per-vertex attributes (rsx_vertex_freq_plain) all span the same
     * elements: find them once for the draw instead of once per attribute.
     * The per-attribute walk was 2.2 ms of the RSX thread a frame in
     * inFAMOUS 2's New Marais. */
    int plain_known = 0;
    u32 plain_first = UINT_MAX, plain_last = 0;
    /* mnc: of a run the ends are known without looking, unless the 20-bit element index wraps
     * inside it */
    if (run && refs && count) {
        const u32 lead = (refs[0].vertex_id + refs[0].base_index) & 0x000FFFFFu;
        if (count - 1u <= 0x000FFFFFu - lead) {
            plain_known = 1;
            plain_first = lead;
            plain_last = lead + (count - 1u);
        }
    }
    for (u32 slot = 0; slot < plan->layout.count; slot++) {
        const u32 attr = plan->layout.attrs[slot];
        rsx_vertex_fetch_attr* fetch = &plan->attr[attr];
        fetch->stable_base = NULL;
        fetch->stable_first = 0;
        fetch->stable_last = 0;
        if (!refs || !count ||
            !fetch->desc.type || !fetch->desc.size || !fetch->elem_size)
            continue;

        /* INLINE_ARRAY: the stream is already one contiguous, correctly
         * strided array per attribute, which is exactly what stable_base
         * describes -- so it needs no resolver and no bounds fallback, only
         * the right base. */
        if (plan->inline_data) {
            const u32 stride =
                plan->inline_stride ? plan->inline_stride : fetch->stride;
            const u32 off = plan->inline_off[attr];
            if (!stride || off + fetch->elem_size > stride)
                continue;
            const u32 verts = plan->inline_bytes / stride;
            if (!verts)
                continue;
            fetch->stride = stride;
            fetch->stable_base = plan->inline_data + off;
            fetch->stable_first = 0;
            fetch->stable_last = verts - 1;
            continue;
        }

        if (!plan->guest_ptr)
            continue;

        u32 first = UINT_MAX;
        u32 last = 0;
        if (rsx_vertex_freq_plain(fetch->desc.frequency,
                                  (plan->divider_mask >> attr) & 1u)) {
            if (!plain_known) {
                plain_known = 1;
                for (u32 i = 0; i < count; i++) {
                    const u32 element = rsx_vertex_element_index(
                        refs[i].vertex_id, refs[i].base_index, 0, 0);
                    if (element < plain_first) plain_first = element;
                    if (element > plain_last) plain_last = element;
                }
            }
            first = plain_first;
            last = plain_last;
        } else if (run && count - 1u <= UINT_MAX - refs[0].vertex_id) {
            /* mnc: the ends of a run again, for an instanced attribute. A modulo run that goes round
             * its elements once, or passes their end, has the first and the last of them. */
            const u32 every = fetch->desc.frequency;
            const u32 from = refs[0].vertex_id, to = from + (count - 1u);
            if (!((plan->divider_mask >> attr) & 1u)) {
                first = from / every;
                last = to / every;
            } else if (count >= every || from % every > to % every) {
                first = 0;
                last = every - 1u;
            } else {
                first = from % every;
                last = to % every;
            }
        } else for (u32 i = 0; i < count; i++) {
            const u32 element = rsx_vertex_element_index(
                refs[i].vertex_id, refs[i].base_index,
                fetch->desc.frequency,
                (plan->divider_mask >> attr) & 1u);
            if (element < first) first = element;
            if (element > last) last = element;
        }

        const u64 prefix = rsx_dsp_resolve_vertex_offset(
            plan->base_offset, fetch->desc.offset);
        const u64 start = prefix + (u64)first * fetch->stride;
        const u64 end =
            prefix + (u64)last * fetch->stride + fetch->elem_size;
        if (start > UINT_MAX || end > 0x100000000ull || end <= start ||
            end - start > UINT_MAX)
            continue;

        const u8* base = plan->guest_ptr(
            plan->guest_user, fetch->desc.location, (u32)start,
            (u32)(end - start));
        if (!base)
            continue;
        fetch->stable_base = base;
        fetch->stable_first = first;
        fetch->stable_last = last;
    }
}

void rsx_vertex_fetch_plan_prepare(
    rsx_vertex_fetch_plan* plan, const rsx_vertex_ref* refs, u32 count)
{
    rsx_vertex_fetch_plan_prepare_impl(plan, refs, count, 0);
}

void rsx_vertex_fetch_plan_prepare_run(
    rsx_vertex_fetch_plan* plan, const rsx_vertex_ref* refs, u32 count)
{
    rsx_vertex_fetch_plan_prepare_impl(plan, refs, count, 1);
}

/* One attribute of one vertex, exactly as rsx_vertex_fetch_one does it. */
static int rsx_vertex_fetch_attr_value(
    const rsx_vertex_fetch_plan* plan, u32 attr,
    const rsx_vertex_ref* ref, float* value)
{
    const rsx_vertex_fetch_attr* fetch = &plan->attr[attr];
    if (!fetch->desc.type || !fetch->desc.size) {
        memcpy(value, fetch->default_value, 16);
        return 1;
    }

    const u32 element = rsx_vertex_element_index(
        ref->vertex_id, ref->base_index, fetch->desc.frequency,
        (plan->divider_mask >> attr) & 1u);
    const u8* source = NULL;
    if (fetch->stable_base &&
        element >= fetch->stable_first && element <= fetch->stable_last) {
        source = fetch->stable_base +
            (u64)(element - fetch->stable_first) * fetch->stride;
    } else if (plan->inline_data) {
        /* An inline draw has no vertex array to fall back to: the array
         * offsets still hold whatever the last ordinary draw bound, and
         * reading them would feed this draw another mesh's vertices.
         * An attribute the stream does not supply gets its default,
         * which is what the hardware feeds. */
        source = NULL;
    } else if (plan->guest_ptr) {
        const u32 offset =
            rsx_dsp_resolve_vertex_offset(plan->base_offset,
                                          fetch->desc.offset) +
            element * fetch->stride;
        source = plan->guest_ptr(
            plan->guest_user, fetch->desc.location, offset,
            fetch->elem_size);
    }

    if (source && rsx_vertex_decode_element(
            fetch->desc.type, fetch->desc.size, source, value))
        return 1;
    if (attr == 0)
        return 0;
    memcpy(value, fetch->default_value, 16);
    return 1;
}

int rsx_vertex_fetch_one(
    const rsx_vertex_fetch_plan* plan, const rsx_vertex_ref* ref, u8* out)
{
    if (!plan || !ref || (!out && plan->layout.stride))
        return 0;
    for (u32 slot = 0; slot < plan->layout.count; slot++)
        if (!rsx_vertex_fetch_attr_value(plan, plan->layout.attrs[slot], ref,
                                   (float*)(out + slot * 16u)))
            return 0;
    return 1;
}

/* mnc: the values rsx_vertex_fetch_many's loops used to divide for, worked out once with the
 * same divisions: a byte over 255, and the signed 11-bit and 10-bit fields of a packed
 * 11:11:10 word over 1023 and 511. A float division for every component cost more than the
 * rest of its decode. The tables are indexed by the raw field, so the sign is in them, and
 * they hold the same values bit for bit. With the loops written out per component count
 * (RSX_FETCH_LOOP) this raised Midnight Club LA's free roam frame rate by 1.7%. The first
 * fetch fills the tables, or rsx_vertex_fetch_prepare_tables before a second thread fetches. */
static float s_unorm8_value[256];
static float s_cmp11_value[2048];
static float s_cmp10_value[1024];
static int s_fetch_tables_ready;

static void rsx_fetch_tables_init(void);
void rsx_vertex_fetch_prepare_tables(void)
{
    if (!s_fetch_tables_ready) rsx_fetch_tables_init();
}

static void rsx_fetch_tables_init(void)
{
    for (s32 i = 0; i < 256; i++)
        s_unorm8_value[i] = (float)i / 255.0f;
    for (s32 i = 0; i < 2048; i++)
        s_cmp11_value[i] = (float)((i & 0x400) ? i - 0x800 : i) / 1023.0f;
    for (s32 i = 0; i < 1024; i++)
        s_cmp10_value[i] = (float)((i & 0x200) ? i - 0x400 : i) / 511.0f;
    s_fetch_tables_ready = 1;
}

/* The stable-range loop for one attribute and one vertex type: `decode`
 * reads `src` into `v` (pre-set to 0,0,0,1) for components c < n. Elements
 * outside the stable range take the one-vertex path. */
#define RSX_FETCH_LOOP_OF(components, decode)                                   \
    for (u32 i = 0; i < count; i++) {                                           \
        float* v = (float*)(out + (size_t)i * stride + slot * 16u);             \
        const u32 element = plain                                               \
            ? ((refs[i].vertex_id + refs[i].base_index) & 0x000FFFFFu)          \
            : rsx_vertex_element_index(refs[i].vertex_id, refs[i].base_index,   \
                                       fetch->desc.frequency, modulo);          \
        if (element - first > span) {                                          \
            if (!rsx_vertex_fetch_attr_value(plan, attr, &refs[i], v)) return 0;      \
            continue;                                                           \
        }                                                                       \
        const u8* src = base + (u64)(element - first) * fstride;                \
        v[0] = v[1] = v[2] = 0.0f; v[3] = 1.0f;                                 \
        for (u32 c = 0; c < (components); c++) { decode; }                      \
    }
/* mnc: one copy of the loop for each component count (n is 1 to 4 here), so the count is a
 * constant inside the copy and the compiler writes the components out without a loop. */
#define RSX_FETCH_LOOP(decode)                                                  \
    switch (n) {                                                                \
    case 1u: RSX_FETCH_LOOP_OF(1u, decode) break;                               \
    case 2u: RSX_FETCH_LOOP_OF(2u, decode) break;                               \
    case 3u: RSX_FETCH_LOOP_OF(3u, decode) break;                               \
    default: RSX_FETCH_LOOP_OF(4u, decode) break;                               \
    }

#if defined(__SSE4_1__)
#include <smmintrin.h>

/* mnc: one element of each source type as four floats, for rsx_fetch_run_attr. Each gives,
 * bit for bit, what rsx_vertex_decode_element gives for a four-component element; the
 * caller replaces the lanes past the component count. The divisions are the ones the
 * one-component code makes, so the quotients round the same way. */
static inline __m128 rsx_run4_f32(const u8* src)       /* reads 16 bytes */
{
    return _mm_castsi128_ps(_mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)src),
        _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12)));
}
static inline __m128 rsx_run4_f16(const u8* src)       /* reads 8 bytes */
{
    /* rsx_compact_be_f16 on four lanes: a zero exponent gives a signed zero (denormal
     * halves are dropped there too), exponent 31 an infinity or a NaN that keeps its bits */
    const __m128i w = _mm_shuffle_epi8(_mm_loadl_epi64((const __m128i*)src),
        _mm_setr_epi8(1, 0, -1, -1, 3, 2, -1, -1, 5, 4, -1, -1, 7, 6, -1, -1));
    const __m128i sign = _mm_slli_epi32(_mm_srli_epi32(w, 15), 31);
    const __m128i exp = _mm_and_si128(_mm_srli_epi32(w, 10), _mm_set1_epi32(0x1F));
    const __m128i man = _mm_slli_epi32(_mm_and_si128(w, _mm_set1_epi32(0x3FF)), 13);
    const __m128i wide = _mm_blendv_epi8(_mm_add_epi32(exp, _mm_set1_epi32(112)), _mm_set1_epi32(255),
                                         _mm_cmpeq_epi32(exp, _mm_set1_epi32(31)));
    const __m128i value = _mm_or_si128(_mm_or_si128(sign, _mm_slli_epi32(wide, 23)), man);
    return _mm_castsi128_ps(_mm_blendv_epi8(value, sign, _mm_cmpeq_epi32(exp, _mm_setzero_si128())));
}
static inline __m128i rsx_run4_bytes(const u8* src)    /* reads 4 bytes */
{
    u32 word;
    memcpy(&word, src, 4);
    return _mm_cvtepu8_epi32(_mm_cvtsi32_si128((int)word));
}
static inline __m128 rsx_run4_unorm8(const u8* src)
{
    return _mm_div_ps(_mm_cvtepi32_ps(rsx_run4_bytes(src)), _mm_set1_ps(255.0f));
}
static inline __m128 rsx_run4_uint8(const u8* src)
{
    return _mm_cvtepi32_ps(rsx_run4_bytes(src));
}
static inline __m128i rsx_run4_shorts(const u8* src)   /* reads 8 bytes */
{
    return _mm_cvtepi16_epi32(_mm_shuffle_epi8(_mm_loadl_epi64((const __m128i*)src),
        _mm_setr_epi8(1, 0, 3, 2, 5, 4, 7, 6, -1, -1, -1, -1, -1, -1, -1, -1)));
}
static inline __m128 rsx_run4_snorm16(const u8* src)
{
    return _mm_div_ps(_mm_cvtepi32_ps(rsx_run4_shorts(src)), _mm_set1_ps(32767.0f));
}
static inline __m128 rsx_run4_sint16(const u8* src)
{
    return _mm_cvtepi32_ps(rsx_run4_shorts(src));
}
static inline __m128 rsx_run4_cmp32(const u8* src)     /* reads 4 bytes; x, y, z, 0 */
{
    u32 raw;
    memcpy(&raw, src, 4);
    /* the big-endian word in three lanes; each lane's field (11, 11 and 10 bits) moved to
     * the top of the lane, a multiply being a shift that differs by lane, then shifted
     * back down with its sign */
    const __m128i word = _mm_shuffle_epi8(_mm_cvtsi32_si128((int)raw),
        _mm_setr_epi8(3, 2, 1, 0, 3, 2, 1, 0, 3, 2, 1, 0, -1, -1, -1, -1));
    const __m128i top = _mm_mullo_epi32(word, _mm_setr_epi32(1 << 21, 1 << 10, 1, 0));
    const __m128i fields = _mm_blend_epi16(_mm_srai_epi32(top, 21), _mm_srai_epi32(top, 22), 0x30);
    return _mm_div_ps(_mm_cvtepi32_ps(fields), _mm_setr_ps(1023.0f, 1023.0f, 511.0f, 1.0f));
}

#if defined(__AVX2__) && defined(__FMA__) && defined(__F16C__)
#include <immintrin.h>
#define RSX_RUN8 1

/* mnc: two elements at once, `a` in the low half and `b` in the high one, for the types whose
 * decode is more than a byte swap. The same values as the four-lane functions above.
 *
 * x / d without the divider, which is the slowest thing in those: the quotient from the
 * rounded reciprocal, then one correction by its exact remainder. For the small whole numbers
 * divided here that gives the correctly rounded quotient, so the same bits as a division:
 * checked for every value of each field (libs/video/tests/test_draw_direct_geometry.c). */
static inline __m256 rsx_run8_divide(__m256 x, __m256 d, __m256 reciprocal)
{
    const __m256 q = _mm256_mul_ps(x, reciprocal);
    return _mm256_fmadd_ps(_mm256_fnmadd_ps(q, d, x), reciprocal, q);
}
static inline __m256 rsx_run8_f16(const u8* a, const u8* b)
{
    const __m128i raw = _mm_unpacklo_epi64(_mm_loadl_epi64((const __m128i*)a),
                                           _mm_loadl_epi64((const __m128i*)b));
    const __m128i w = _mm_shuffle_epi8(raw,
        _mm_setr_epi8(1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14));
    /* a zero exponent means a signed zero here, where the instruction would keep a denormal */
    const __m128i no_exponent = _mm_cmpeq_epi16(_mm_and_si128(w, _mm_set1_epi16(0x7C00)),
                                                _mm_setzero_si128());
    return _mm256_cvtph_ps(_mm_blendv_epi8(w, _mm_and_si128(w, _mm_set1_epi16((short)0x8000)),
                                           no_exponent));
}
static inline __m256 rsx_run8_unorm8(const u8* a, const u8* b)
{
    u32 low, high;
    memcpy(&low, a, 4);
    memcpy(&high, b, 4);
    const __m128i bytes = _mm_insert_epi32(_mm_cvtsi32_si128((int)low), (int)high, 1);
    return rsx_run8_divide(_mm256_cvtepi32_ps(_mm256_cvtepu8_epi32(bytes)),
                           _mm256_set1_ps(255.0f), _mm256_set1_ps(1.0f / 255.0f));
}
static inline __m256 rsx_run8_cmp32(const u8* a, const u8* b)
{
    u32 low, high;
    memcpy(&low, a, 4);
    memcpy(&high, b, 4);
    const __m256i raw = _mm256_inserti128_si256(
        _mm256_castsi128_si256(_mm_set1_epi32((int)__builtin_bswap32(low))),
        _mm_set1_epi32((int)__builtin_bswap32(high)), 1);
    /* each lane's field moved to the top of the lane, then down again with its sign; the
     * fourth lane is shifted out whole and stays 0 */
    const __m256i top = _mm256_sllv_epi32(raw, _mm256_setr_epi32(21, 10, 0, 32, 21, 10, 0, 32));
    const __m256i fields = _mm256_srav_epi32(top, _mm256_setr_epi32(21, 21, 22, 22, 21, 21, 22, 22));
    return rsx_run8_divide(_mm256_cvtepi32_ps(fields),
        _mm256_setr_ps(1023.0f, 1023.0f, 511.0f, 1.0f, 1023.0f, 1023.0f, 511.0f, 1.0f),
        _mm256_setr_ps(1.0f / 1023.0f, 1.0f / 1023.0f, 1.0f / 511.0f, 1.0f,
                       1.0f / 1023.0f, 1.0f / 1023.0f, 1.0f / 511.0f, 1.0f));
}
#endif

/* mnc: bytes one wide read of a source type takes; 0 for a type with no wide decoder */
static inline u32 rsx_run4_bytes_read(u32 type)
{
    switch (type) {
    case RSX_VTX_TYPE_FLOAT:   return 16u;
    case RSX_VTX_TYPE_HALF:
    case RSX_VTX_TYPE_SNORM16:
    case RSX_VTX_TYPE_SINT16:  return 8u;
    case RSX_VTX_TYPE_UNORM8:
    case RSX_VTX_TYPE_UINT8:
    case RSX_VTX_TYPE_CMP32:   return 4u;
    default:                   return 0;
    }
}

/* mnc: all ones in the lanes that keep the default 0, 0, 0, 1: those at and past the
 * component count, and the fourth of a packed normal, which has three */
static inline __m128 rsx_run4_past(u32 type, u32 size)
{
    static const u32 k_past[5][4] = {
        { ~0u, ~0u, ~0u, ~0u }, { 0, ~0u, ~0u, ~0u }, { 0, 0, ~0u, ~0u }, { 0, 0, 0, ~0u }, { 0, 0, 0, 0 }
    };
    const u32 n = type == RSX_VTX_TYPE_CMP32 ? 3u : (size < 4u ? size : 4u);
    return _mm_castsi128_ps(_mm_loadu_si128((const __m128i*)k_past[n]));
}

/* mnc: one attribute of a run of vertices: `count` elements `fstride` bytes apart from
 * `src`, of which `avail` bytes are known readable, into float4 slots `dstride` apart from
 * `dst`. Four components at a time while a whole wide read stays inside `avail`; the
 * elements after that (the last one or two of a range) one component at a time.
 * Returns 0, with nothing written, for a type that has no loop here. */
static int rsx_fetch_run_attr(u32 type, u32 size, const u8* src, u32 fstride, u64 avail,
                              u32 count, u8* dst, u32 dstride)
{
    const u32 need = rsx_run4_bytes_read(type);
    if (!need)
        return 0;
    u32 wide = 0;
    if (avail >= need) {
        const u64 fit = fstride ? (avail - need) / fstride + 1u : (u64)count;
        wide = fit < count ? (u32)fit : count;
    }
    const __m128 past = rsx_run4_past(type, size);
    const __m128 defaults = _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f);
    u32 done = 0;
#ifdef RSX_RUN8
    /* mnc: two elements a step, see rsx_run8_divide */
    const __m256 past8 = _mm256_set_m128(past, past);
    const __m256 defaults8 = _mm256_set_m128(defaults, defaults);
#define RSX_RUN8_LOOP(decode8)                                                  \
    for (; done + 2u <= wide; done += 2u) {                                     \
        const u8* a = src + (u64)done * fstride;                                \
        const __m256 v = _mm256_blendv_ps(decode8(a, a + fstride), defaults8, past8); \
        float* to = (float*)(dst + (size_t)done * dstride);                     \
        _mm_storeu_ps(to, _mm256_castps256_ps128(v));                           \
        _mm_storeu_ps((float*)((u8*)to + dstride), _mm256_extractf128_ps(v, 1)); \
    }
    switch (type) {
    case RSX_VTX_TYPE_HALF:    RSX_RUN8_LOOP(rsx_run8_f16) break;
    case RSX_VTX_TYPE_UNORM8:  RSX_RUN8_LOOP(rsx_run8_unorm8) break;
    case RSX_VTX_TYPE_CMP32:   RSX_RUN8_LOOP(rsx_run8_cmp32) break;
    default:                   break;
    }
#undef RSX_RUN8_LOOP
#endif
#define RSX_RUN_LOOP(decode4)                                                   \
    for (u32 i = done; i < wide; i++)                                           \
        _mm_storeu_ps((float*)(dst + (size_t)i * dstride),                      \
            _mm_blendv_ps(decode4(src + (u64)i * fstride), defaults, past));
    switch (type) {
    case RSX_VTX_TYPE_FLOAT:   RSX_RUN_LOOP(rsx_run4_f32) break;
    case RSX_VTX_TYPE_HALF:    RSX_RUN_LOOP(rsx_run4_f16) break;
    case RSX_VTX_TYPE_UNORM8:  RSX_RUN_LOOP(rsx_run4_unorm8) break;
    case RSX_VTX_TYPE_UINT8:   RSX_RUN_LOOP(rsx_run4_uint8) break;
    case RSX_VTX_TYPE_SNORM16: RSX_RUN_LOOP(rsx_run4_snorm16) break;
    case RSX_VTX_TYPE_SINT16:  RSX_RUN_LOOP(rsx_run4_sint16) break;
    default:                   RSX_RUN_LOOP(rsx_run4_cmp32) break;
    }
#undef RSX_RUN_LOOP
    for (u32 i = wide; i < count; i++)
        rsx_vertex_decode_element(type, size, src + (u64)i * fstride,
                                  (float*)(dst + (size_t)i * dstride));
    return 1;
}
#endif

/* mnc: rsx_vertex_fetch_many and rsx_vertex_fetch_many_run; `run` is the caller's word that
 * refs is one run of consecutive ascending vertex ids under one base index. */
static int rsx_vertex_fetch_impl(
    const rsx_vertex_fetch_plan* plan, const rsx_vertex_ref* refs, u32 count,
    u8* out, int run)
{
    if (!plan || (!refs && count) || (!out && plan->layout.stride && count))
        return 0;
    if (!s_fetch_tables_ready) rsx_fetch_tables_init();
    if (rsx_vstats_enabled()) rsx_vstats_fetch(plan, count);   /* mnc: diagnostic, off by default */
    const u32 stride = plan->layout.stride;
    for (u32 slot = 0; slot < plan->layout.count; slot++) {
        const u32 attr = plan->layout.attrs[slot];
        const rsx_vertex_fetch_attr* fetch = &plan->attr[attr];
        const u8* base = fetch->stable_base;
        const u32 type = fetch->desc.type;
        if (!type || !fetch->desc.size || !base ||
            type < RSX_VTX_TYPE_SNORM16 || type > RSX_VTX_TYPE_UINT8) {
            for (u32 i = 0; i < count; i++)
                if (!rsx_vertex_fetch_attr_value(plan, attr, &refs[i],
                        (float*)(out + (size_t)i * stride + slot * 16u)))
                    return 0;
            continue;
        }
        const u32 first = fetch->stable_first;
        const u32 span = fetch->stable_last - first;
        const u32 fstride = fetch->stride;
        const u32 modulo = (plan->divider_mask >> attr) & 1u;
        const int plain = rsx_vertex_freq_plain(fetch->desc.frequency, modulo);
        const u32 n = fetch->desc.size < 4 ? fetch->desc.size : 4;
#if defined(__SSE4_1__)
        /* mnc: a run whose elements all lie in the stable range is consecutive in the
         * source too (the range ends at or below the 20-bit element limit, so the index
         * does not wrap inside it) */
        if (run && plain && count) {
            const u32 lead = ((refs[0].vertex_id + refs[0].base_index) & 0x000FFFFFu) - first;
            if (lead <= span && count - 1u <= span - lead &&
                rsx_fetch_run_attr(type, fetch->desc.size, base + (u64)lead * fstride, fstride,
                                   (u64)(span - lead) * fstride + fetch->elem_size, count,
                                   out + slot * 16u, stride)) {
                if (s_vstats_on > 0) s_vstats.run_attrs += count;
                continue;
            }
        }
        /* mnc: gathered elements with the same four-component decoders. An element too near
         * the end of the stable range for a wide read, like one outside the range, takes
         * the one-vertex path. */
        {
            const u32 need = rsx_run4_bytes_read(type);
            const u64 range_bytes = (u64)span * fstride + fetch->elem_size;
            if (need && range_bytes >= need) {
                const u64 fit = fstride ? (range_bytes - need) / fstride : (u64)span;
                const u32 wide_span = fit < span ? (u32)fit : span;
                const __m128 past = rsx_run4_past(type, fetch->desc.size);
                const __m128 defaults = _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f);
                /* mnc: the elements of a run of an instanced attribute follow from the first by
                 * counting; a division for each vertex was a tenth of all the work here */
                const u32 every = fetch->desc.frequency;
                const int counted = run && !plain && count && count - 1u <= UINT_MAX - refs[0].vertex_id;
                u32 next = 0, left = 0;     /* the next vertex's element; how many until it moves on or starts again */
                if (counted) {
                    next = modulo ? refs[0].vertex_id % every : refs[0].vertex_id / every;
                    left = every - refs[0].vertex_id % every;
                }
#define RSX_GATHER_LOOP(decode4)                                                \
    for (u32 i = 0; i < count; i++) {                                           \
        float* v = (float*)(out + (size_t)i * stride + slot * 16u);             \
        const u32 element = plain                                               \
            ? ((refs[i].vertex_id + refs[i].base_index) & 0x000FFFFFu)          \
            : counted ? next                                                    \
            : rsx_vertex_element_index(refs[i].vertex_id, refs[i].base_index,   \
                                       every, modulo);                          \
        if (counted) {                                                          \
            const int over = --left == 0;                                       \
            if (over) left = every;                                             \
            next = modulo ? (over ? 0u : next + 1u) : next + (u32)over;         \
        }                                                                       \
        if (element - first > wide_span) {                                      \
            if (!rsx_vertex_fetch_attr_value(plan, attr, &refs[i], v)) return 0; \
            continue;                                                           \
        }                                                                       \
        _mm_storeu_ps(v, _mm_blendv_ps(                                         \
            decode4(base + (u64)(element - first) * fstride), defaults, past)); \
    }
                switch (type) {
                case RSX_VTX_TYPE_FLOAT:   RSX_GATHER_LOOP(rsx_run4_f32) break;
                case RSX_VTX_TYPE_HALF:    RSX_GATHER_LOOP(rsx_run4_f16) break;
                case RSX_VTX_TYPE_UNORM8:  RSX_GATHER_LOOP(rsx_run4_unorm8) break;
                case RSX_VTX_TYPE_UINT8:   RSX_GATHER_LOOP(rsx_run4_uint8) break;
                case RSX_VTX_TYPE_SNORM16: RSX_GATHER_LOOP(rsx_run4_snorm16) break;
                case RSX_VTX_TYPE_SINT16:  RSX_GATHER_LOOP(rsx_run4_sint16) break;
                default:                   RSX_GATHER_LOOP(rsx_run4_cmp32) break;
                }
#undef RSX_GATHER_LOOP
                if (s_vstats_on > 0) s_vstats.gather_attrs += count;
                continue;
            }
        }
#endif
        if (s_vstats_on > 0) s_vstats.gather_attrs += count;
        switch (type) {
        case RSX_VTX_TYPE_FLOAT:
            RSX_FETCH_LOOP(v[c] = rsx_compact_be_f32(src + c * 4))
            break;
        case RSX_VTX_TYPE_HALF:
            RSX_FETCH_LOOP(v[c] = rsx_compact_be_f16(src + c * 2))
            break;
        case RSX_VTX_TYPE_UNORM8:
            RSX_FETCH_LOOP(v[c] = s_unorm8_value[src[c]])
            break;
        case RSX_VTX_TYPE_UINT8:
            RSX_FETCH_LOOP(v[c] = (float)src[c])
            break;
        case RSX_VTX_TYPE_SNORM16:
            RSX_FETCH_LOOP(v[c] = (s16)((src[c * 2] << 8) | src[c * 2 + 1]) / 32767.0f)
            break;
        case RSX_VTX_TYPE_SINT16:
            RSX_FETCH_LOOP(v[c] = (float)(s16)((src[c * 2] << 8) | src[c * 2 + 1]))
            break;
        case RSX_VTX_TYPE_CMP32:
            /* mnc: the packed 11:11:10 word decoded here, in the stable-range loop like the
             * other types, with the arithmetic of rsx_vertex_decode_element. It used to take
             * the one-vertex path for every vertex, and games pack normals and tangents this
             * way. Elements outside the stable range still take that path. */
            for (u32 i = 0; i < count; i++) {
                float* v = (float*)(out + (size_t)i * stride + slot * 16u);
                const u32 element = plain
                    ? ((refs[i].vertex_id + refs[i].base_index) & 0x000FFFFFu)
                    : rsx_vertex_element_index(refs[i].vertex_id, refs[i].base_index,
                                               fetch->desc.frequency, modulo);
                if (element - first > span) {
                    if (!rsx_vertex_fetch_attr_value(plan, attr, &refs[i], v)) return 0;
                    continue;
                }
                const u8* src = base + (u64)(element - first) * fstride;
                const u32 word = ((u32)src[0] << 24) | ((u32)src[1] << 16) | ((u32)src[2] << 8) | (u32)src[3];
                v[0] = s_cmp11_value[word & 0x7FFu];
                v[1] = s_cmp11_value[(word >> 11) & 0x7FFu];
                v[2] = s_cmp10_value[(word >> 22) & 0x3FFu];
                v[3] = 1.0f;
            }
            break;
        default:   /* any other type: the one-vertex path */
            for (u32 i = 0; i < count; i++)
                if (!rsx_vertex_fetch_attr_value(plan, attr, &refs[i],
                        (float*)(out + (size_t)i * stride + slot * 16u)))
                    return 0;
            break;
        }
    }
    return 1;
}
#undef RSX_FETCH_LOOP
#undef RSX_FETCH_LOOP_OF

int rsx_vertex_fetch_many(
    const rsx_vertex_fetch_plan* plan, const rsx_vertex_ref* refs, u32 count,
    u8* out)
{
    return rsx_vertex_fetch_impl(plan, refs, count, out, 0);
}

int rsx_vertex_fetch_many_run(
    const rsx_vertex_fetch_plan* plan, const rsx_vertex_ref* refs, u32 count,
    u8* out)
{
    return rsx_vertex_fetch_impl(plan, refs, count, out, 1);
}

static u64 rsx_vertex_remap_hash(u64 value)
{
    value ^= value >> 33;
    value *= 0xff51afd7ed558ccdull;
    value ^= value >> 33;
    value *= 0xc4ceb9fe1a85ec53ull;
    value ^= value >> 33;
    return value;
}

int rsx_vertex_remap_build(
    rsx_vertex_remap* remap, rsx_vertex_ref* refs, u32 count,
    u32* unique_count)
{
    if (!remap || (!refs && count) || !unique_count)
        return 0;
    *unique_count = count;
    remap->run = 0;
    if (!count)
        return 1;

    if (count > remap->occurrence_capacity) {
        u32* occurrences = (u32*)realloc(
            remap->occurrence_to_unique, (size_t)count * sizeof(u32));
        if (!occurrences)
            return 0;
        remap->occurrence_to_unique = occurrences;
        remap->occurrence_capacity = count;
    }

    /* mnc: the dense case, which is nearly every draw: one base index and vertex ids packed
     * into a range not much larger than the draw (an indexed mesh, or a plain run of
     * vertices). A table indexed by vertex id then answers "seen before?" directly, where
     * the hash below costs a 64-bit mix and a probe into a cold table for every reference
     * (it was 10% of the RSX thread in Midnight Club). Same result: unique vertices numbered
     * in order of first use. */
    if (count <= UINT_MAX / 4u) {
        u32 lowest = refs[0].vertex_id, highest = lowest;
        const u32 base_index = refs[0].base_index;
        int one_base = 1;
        int in_order = 1;    /* mnc: ids ascending by one from the first reference */
        for (u32 i = 1; i < count; i++) {
            const u32 id = refs[i].vertex_id;
            if (id < lowest) lowest = id;
            if (id > highest) highest = id;
            one_base &= refs[i].base_index == base_index;
            in_order &= id == refs[0].vertex_id + i;
        }
        const u32 span = highest - lowest;
        /* mnc: the run cases. First, references that already are a run (a plain run of
         * vertices drawn without an index array): nothing repeats, nothing to collapse.
         * Second, references that outnumber the vertices of the id range they span: the
         * draw is given that whole range, lowest to highest, as its vertices. A reference's
         * vertex is then its id less the lowest, with no table to fill, and the fetch that
         * follows reads consecutive elements instead of gathering them one at a time
         * (rsx_vertex_fetch_many_run). A vertex of the range that no reference names is
         * fetched and never drawn: in Midnight Club the range holds about 1.5 vertices for
         * each one used, and the run decodes several times faster than the gather. */
        if (one_base && in_order) {
            for (u32 occurrence = 0; occurrence < count; occurrence++)
                remap->occurrence_to_unique[occurrence] = occurrence;
            remap->run = 1u;
            if (rsx_vstats_enabled()) {
                s_vstats.draws++;
                s_vstats.runs++;
                s_vstats.refs += count;
                s_vstats.run_verts += count;
            }
            return 1;
        }
        /* mnc: "span < count - 1" and not "span + 1 < count": ids at both ends of the
         * 32-bit range make span + 1 wrap to 0, and the two loops below then ran off the
         * end of the references */
        if (one_base && span < count - 1u) {
            for (u32 occurrence = 0; occurrence < count; occurrence++)
                remap->occurrence_to_unique[occurrence] = refs[occurrence].vertex_id - lowest;
            for (u32 vertex = 0; vertex <= span; vertex++) {
                refs[vertex].vertex_id = lowest + vertex;
                refs[vertex].base_index = base_index;
            }
            *unique_count = span + 1u;
            remap->run = 1u;
            if (rsx_vstats_enabled()) {
                s_vstats.draws++;
                s_vstats.runs++;
                s_vstats.refs += count;
                s_vstats.run_verts += (u64)span + 1u;
            }
            return 1;
        }
        if (one_base && span < count * 4u) {
            int have = span < remap->dense_capacity;
            if (!have) {
                u32* dense = (u32*)realloc(remap->dense, ((size_t)span + 1u) * sizeof(u32));
                if (dense) {
                    remap->dense = dense;
                    remap->dense_capacity = span + 1u;
                    have = 1;
                }
            }
            if (have) {
                memset(remap->dense, 0, ((size_t)span + 1u) * sizeof(u32));   /* 0: not seen */
                u32 unique = 0;
                for (u32 occurrence = 0; occurrence < count; occurrence++) {
                    const rsx_vertex_ref ref = refs[occurrence];
                    u32* seen = &remap->dense[ref.vertex_id - lowest];
                    if (!*seen) {
                        refs[unique] = ref;
                        *seen = ++unique;     /* unique index + 1 */
                    }
                    remap->occurrence_to_unique[occurrence] = *seen - 1u;
                }
                *unique_count = unique;
                if (rsx_vstats_enabled()) {      /* mnc: diagnostic, off by default */
                    s_vstats.draws++;
                    s_vstats.refs += count;
                    s_vstats.unique += unique;
                    s_vstats.span += (u64)span + 1u;
                }
                return 1;
            }
        }
    }
    if (rsx_vstats_enabled()) {                  /* mnc: diagnostic, off by default */
        s_vstats.draws++;
        s_vstats.sparse++;
        s_vstats.refs += count;
    }

    if (count > UINT_MAX / 2u)
        return 0;
    u32 slot_capacity = 16u;
    const u32 required_slots = count * 2u;
    while (slot_capacity < required_slots) {
        if (slot_capacity > UINT_MAX / 2u)
            return 0;
        slot_capacity *= 2u;
    }
    if (slot_capacity > remap->slot_capacity) {
        rsx_vertex_remap_slot* slots = (rsx_vertex_remap_slot*)realloc(
            remap->slots, (size_t)slot_capacity * sizeof(*slots));
        if (!slots)
            return 0;
        remap->slots = slots;
        remap->slot_capacity = slot_capacity;
        memset(remap->slots, 0,
               (size_t)remap->slot_capacity * sizeof(*remap->slots));
        remap->generation = 1u;
    } else {
        remap->generation++;
        if (!remap->generation) {
            memset(remap->slots, 0,
                   (size_t)remap->slot_capacity * sizeof(*remap->slots));
            remap->generation = 1u;
        }
    }

    u32 unique = 0;
    const u32 mask = remap->slot_capacity - 1u;
    for (u32 occurrence = 0; occurrence < count; occurrence++) {
        const rsx_vertex_ref ref = refs[occurrence];
        const u64 key = ((u64)ref.base_index << 32) | ref.vertex_id;
        u32 slot_index = (u32)rsx_vertex_remap_hash(key) & mask;
        for (;;) {
            rsx_vertex_remap_slot* slot = &remap->slots[slot_index];
            if (slot->generation != remap->generation) {
                slot->key = key;
                slot->value = unique;
                slot->generation = remap->generation;
                refs[unique] = ref;
                remap->occurrence_to_unique[occurrence] = unique;
                unique++;
                break;
            }
            if (slot->key == key) {
                remap->occurrence_to_unique[occurrence] = slot->value;
                break;
            }
            slot_index = (slot_index + 1u) & mask;
        }
    }
    *unique_count = unique;
    return 1;
}

u32 rsx_vertex_remap_index(
    const rsx_vertex_remap* remap, u32 occurrence)
{
    return remap && occurrence < remap->occurrence_capacity
        ? remap->occurrence_to_unique[occurrence] : occurrence;
}

void rsx_vertex_remap_destroy(rsx_vertex_remap* remap)
{
    if (!remap)
        return;
    free(remap->occurrence_to_unique);
    free(remap->slots);
    free(remap->dense);   /* mnc */
    memset(remap, 0, sizeof(*remap));
}

int rsx_vertex_topology_plan(
    u32 primitive, int refs_remapped, int* indexed)
{
    if (!indexed)
        return 0;
    switch (primitive) {
    case RSX_PRIMITIVE_TRIANGLES:
        *indexed = refs_remapped != 0;
        return 1;
    case RSX_PRIMITIVE_TRIANGLE_STRIP:
    case RSX_PRIMITIVE_TRIANGLE_FAN:
    case RSX_PRIMITIVE_QUADS:
        *indexed = 1;
        return 1;
    default:
        *indexed = 0;
        return 0;
    }
}
