/* mnc: gamma undone by the GPU's texture units instead of by the pixel programs.
 *
 * A title can ask for its colour textures to be read as sRGB: every fetch then comes back linear. The pixel program
 * decompiler writes that out (_rsx_gamma_input), which is right for any texture and any choice of channels, but slow:
 * in a race of Midnight Club LA three tenths of all the work on pixels when it was a power for each channel, and about
 * half of that as the polynomial that it is now. A texture unit does the same for nothing when the view of the texture
 * has an sRGB format.
 *
 * So the program gets a constant that is set when the pipeline is made (_rsx_srgb_units), one bit for a unit:
 * its texels are linear already. A unit can have that when every fetch from it wants red, green and blue
 * decoded and alpha not, which is what the sRGB formats do. Whether the bound texture has such a view is known only with
 * the draw (vk_eng_srgb_units), so a pipeline is made for each set of units that turns up; nearly always
 * that is all of them.
 *
 * One thing differs: the unit decodes the texels and then filters, the program could only decode what was filtered.
 *
 * Included by rsx_vulkan_backend.c, after the pipelines' structures. */
#ifndef RSX_VK_TEXTURE_GAMMA_H
#define RSX_VK_TEXTURE_GAMMA_H

#define VK_SRGB_UNITS_CONSTANT 0u   /* the specialization constant's number */

/* The sRGB format with the same bits as `f`, or VK_FORMAT_UNDEFINED. */
static VkFormat vk_srgb_format(VkFormat f)
{
    switch (f) {
    case VK_FORMAT_R8G8B8A8_UNORM:       return VK_FORMAT_R8G8B8A8_SRGB;
    case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
    case VK_FORMAT_BC2_UNORM_BLOCK:      return VK_FORMAT_BC2_SRGB_BLOCK;
    case VK_FORMAT_BC3_UNORM_BLOCK:      return VK_FORMAT_BC3_SRGB_BLOCK;
    default:                             return VK_FORMAT_UNDEFINED;
    }
}

/* Whether red, green and blue still come from colour channels and alpha from alpha behind this crossbar: an sRGB
 * format decodes the first three and leaves the last. 0 and 1 are the same either way. */
static int vk_srgb_crossbar(VkComponentMapping map)
{
    const VkComponentSwizzle colour[3] = { map.r, map.g, map.b };
    for (u32 i = 0; i < 3; i++) if (colour[i] == VK_COMPONENT_SWIZZLE_A) return 0;
    return map.a != VK_COMPONENT_SWIZZLE_R && map.a != VK_COMPONENT_SWIZZLE_G && map.a != VK_COMPONENT_SWIZZLE_B;
}

/* The end of a call: `p` is behind its opening bracket, the result is at the closing one, or NULL. */
static const char* vk_srgb_call_end(const char* p)
{
    for (int depth = 1; *p; p++) {
        if (*p == '(') depth++;
        else if (*p == ')' && !--depth) return p;
    }
    return NULL;
}

/* Whether the program's text at `p` names texture unit `unit`: rsx_tex[3] in the common array, rsx_tex3 where the units are
 * declared one by one. */
static int vk_srgb_names_unit(const char* p, u32 unit)
{
    char name[16];
    int n = snprintf(name, sizeof name, "rsx_tex[%u]", unit);
    if (!strncmp(p, name, (size_t)n)) return 1;
    n = snprintf(name, sizeof name, "rsx_tex%u", unit);
    return !strncmp(p, name, (size_t)n) && !(p[n] >= '0' && p[n] <= '9');
}

/* The units whose gamma a view can undo: each use of the unit in the program is a fetch that decodes red, green and
 * blue. */
static u32 vk_srgb_program_units(const char* program)
{
    static const char call[] = "_rsx_gamma_input(";
    u32 units = 0;
    if (!strstr(program, call)) return 0;
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) {
        u32 used = 0, decoded = 0;
        for (const char* p = program; (p = strstr(p, "rsx_tex")); p += 7) {
            if (!vk_srgb_names_unit(p, u)) continue;
            const char* const after = p + strcspn(p, " .,;)");
            if (*after == ' ') continue;   /* its declaration */
            used++;
            if (*after != '.' || p - program < (ptrdiff_t)sizeof call - 1 || strncmp(p - (sizeof call - 1), call, sizeof call - 1)) continue;
            const char* const end = vk_srgb_call_end(p);
            decoded += end && end - p > 4 && !strncmp(end - 4, ", 7u", 4);
        }
        if (used && used == decoded) units |= 1u << u;
    }
    return units;
}

/* The program with the constant, for those units. The caller frees it; NULL: no memory. */
static char* vk_srgb_program(const char* program, u32 units)
{
    static const char call[] = "_rsx_gamma_input(", head[] = "float4 _rsx_gamma_input(float4 v, uint mask) {\n", now[] = "_rsx_gamma_fetch(";
    static const char fetch[] =
        "[[vk::constant_id(0)]] const uint _rsx_srgb_units = 0u;\n"
        "float4 _rsx_gamma_fetch(uint unit, float4 v) {\n"
        "    if (((_rsx_srgb_units >> unit) & 1u) != 0u) return v;\n"
        "    return _rsx_gamma_input(v, 7u);\n}\n";
    const char* const helper = strstr(program, head);
    const char* const body = helper ? strstr(helper, "\n}\n") : NULL;
    if (!body) return NULL;
    size_t calls = 0;
    for (const char* p = program; (p = strstr(p, call)); p++) calls++;
    char* const out = malloc(strlen(program) + sizeof fetch + calls * 8u);
    if (!out) return NULL;
    size_t n = (size_t)(body + 3 - program);
    memcpy(out, program, n);
    memcpy(out + n, fetch, sizeof fetch - 1);
    n += sizeof fetch - 1;
    for (const char* p = body + 3;;) {
        const char* const next = strstr(p, call);
        const size_t plain = next ? (size_t)(next - p) : strlen(p);
        memcpy(out + n, p, plain);
        n += plain;
        if (!next) break;
        const char* const fetched = next + sizeof call - 1;
        const char* const end = vk_srgb_call_end(fetched);
        u32 u = 0;
        while (u < RSX_MAX_TEXTURES && !(units >> u & 1u && vk_srgb_names_unit(fetched, u))) u++;
        if (u == RSX_MAX_TEXTURES || !end) {   /* stays as it is */
            memcpy(out + n, next, sizeof call - 1);
            n += sizeof call - 1;
            p = fetched;
            continue;
        }
        n += (size_t)sprintf(out + n, "%s%uu, ", now, u);
        const size_t texel = (size_t)(end - 4 - fetched);   /* without the mask */
        memcpy(out + n, fetched, texel);
        n += texel;
        p = end;
    }
    out[n] = 0;
    return out;
}

#endif
