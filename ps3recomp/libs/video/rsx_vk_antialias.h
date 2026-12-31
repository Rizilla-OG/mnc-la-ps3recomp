/*
 * mnc: rsx_vk_antialias.h: smooths the edges of a finished scene, for rsx_vulkan_backend.c (the only file
 * that includes this, below the helpers it uses).
 *
 * Titles of this console draw their edges with two samples a pixel at best, and none at all where
 * something is drawn after those are put together. A filter over the finished picture hides most of the
 * steps that are left. There are two:
 *
 *   FXAA  one pass, after Timothy Lottes' description (NVIDIA, 2011): finds the edge a pixel lies at,
 *         follows it both ways to its ends, and moves the pixel's sample towards the other side by as
 *         much as the distance to the nearer end asks for.
 *   SMAA  three passes, after Jimenez et al., "SMAA: Enhanced Subpixel Morphological Antialiasing" (2012),
 *         without its diagonal patterns and corner detection: marks the edges, works out from the shape
 *         of each how much of a pixel lies on the other side of it, and mixes that much of the neighbour
 *         in. Sharper than FXAA, since a pixel without an edge is never touched. The share is computed
 *         where the paper looks it up in a table.
 *
 * When. The text and dials on top of the scene must stay as they are. A title draws the scene into the
 * picture it will show, then goes on to other targets to put its display together, then comes back to lay
 * that on top. So the filter runs when a draw first goes to another target after the picture on show has
 * been drawn into (vk_aa_watch), or at the present when that never happens.
 *
 * All of it is recorded into the open batch, in command order, on the thread that records the draws.
 */
#ifndef RSX_VK_ANTIALIAS_H
#define RSX_VK_ANTIALIAS_H

/* What every pass starts with. t0 is the picture, or the pass's first input; t1 the second. Texels
 * outside are the ones at the border. */
#define VK_AA_COMMON_HLSL \
    "Texture2D<float4> aa_first : register(t0);\n" \
    "Texture2D<float4> aa_second : register(t1);\n" \
    "SamplerState aa_linear : register(s0);\n" \
    "int2 Size()\n" \
    "{\n" \
    "    uint w, h;\n" \
    "    aa_first.GetDimensions(w, h);\n" \
    "    return int2(int(w), int(h));\n" \
    "}\n" \
    "float4 First(int2 at) { return aa_first.Load(int3(clamp(at, int2(0, 0), Size() - 1), 0)); }\n" \
    "float Luma(float3 colour) { return dot(colour, float3(0.299, 0.587, 0.114)); }\n" \
    "float LumaOf(int2 at) { return Luma(First(at).rgb); }\n"

static const char* const kVkAaFxaaHLSL =
    VK_AA_COMMON_HLSL
    "float LumaAt(float2 uv) { return Luma(aa_first.SampleLevel(aa_linear, uv, 0.0).rgb); }\n"
    "float4 main(float4 pos : SV_Position) : SV_Target\n"
    "{\n"
    "    const int2 at = int2(pos.xy);\n"
    "    const float4 here = First(at);\n"
    "    const float m = Luma(here.rgb);\n"
    "    const float n = LumaOf(at + int2(0, -1)), s = LumaOf(at + int2(0, 1));\n"
    "    const float w = LumaOf(at + int2(-1, 0)), e = LumaOf(at + int2(1, 0));\n"
    "    const float highest = max(m, max(max(n, s), max(w, e)));\n"
    "    const float range = highest - min(m, min(min(n, s), min(w, e)));\n"
    "    if (range < max(0.03, highest * 0.125)) return here;\n"
    "    const float nw = LumaOf(at + int2(-1, -1)), ne = LumaOf(at + int2(1, -1));\n"
    "    const float sw = LumaOf(at + int2(-1, 1)), se = LumaOf(at + int2(1, 1));\n"
    /* does the edge run along x or along y, and on which side of the pixel */
    "    const float changeY = abs(nw - 2.0 * w + sw) + 2.0 * abs(n - 2.0 * m + s) + abs(ne - 2.0 * e + se);\n"
    "    const float changeX = abs(nw - 2.0 * n + ne) + 2.0 * abs(w - 2.0 * m + e) + abs(sw - 2.0 * s + se);\n"
    "    const bool alongX = changeY >= changeX;\n"
    "    const float before = alongX ? n : w, after = alongX ? s : e;\n"
    "    const bool useBefore = abs(before - m) >= abs(after - m);\n"
    "    const float2 texel = 1.0 / float2(Size());\n"
    "    const float2 along = alongX ? float2(texel.x, 0.0) : float2(0.0, texel.y);\n"
    "    float2 across = alongX ? float2(0.0, texel.y) : float2(texel.x, 0.0);\n"
    "    if (useBefore) across = -across;\n"
    /* follow it on the line between the two pixels, where a sample is the mean of both */
    "    const float mean = 0.5 * (m + (useBefore ? before : after));\n"
    "    const float limit = 0.25 * max(abs(before - m), abs(after - m));\n"
    "    const float2 uv = pos.xy * texel;\n"
    "    const float2 onEdge = uv + across * 0.5;\n"
    "    const float step_[12] = { 1.0, 1.0, 1.0, 1.0, 1.0, 1.5, 2.0, 2.0, 2.0, 2.0, 4.0, 8.0 };\n"
    "    float back = 0.0, ahead = 0.0, endBack = 0.0, endAhead = 0.0;\n"
    "    bool backDone = false, aheadDone = false;\n"
    "    for (int i = 0; i < 12 && !(backDone && aheadDone); i++) {\n"
    "        if (!backDone) { back += step_[i]; endBack = LumaAt(onEdge - along * back) - mean; backDone = abs(endBack) >= limit; }\n"
    "        if (!aheadDone) { ahead += step_[i]; endAhead = LumaAt(onEdge + along * ahead) - mean; aheadDone = abs(endAhead) >= limit; }\n"
    "    }\n"
    "    const float endLuma = back < ahead ? endBack : endAhead;\n"
    "    const bool turnsHere = (endLuma < 0.0) != (m - mean < 0.0);\n"
    "    const float edgeShift = turnsHere ? 0.5 - min(back, ahead) / (back + ahead) : 0.0;\n"
    /* a dot or a line thinner than a pixel */
    "    const float around = (2.0 * (n + s + w + e) + nw + ne + sw + se) / 12.0;\n"
    "    const float apart = saturate(abs(around - m) / range);\n"
    "    const float smoothed = apart * apart * (3.0 - 2.0 * apart);\n"
    "    const float shift = max(edgeShift, smoothed * smoothed * 0.5);\n"
    "    return float4(aa_first.SampleLevel(aa_linear, uv + across * shift, 0.0).rgb, here.a);\n"
    "}\n";

/* SMAA 1: x = there is an edge between this pixel and the one to its left, y = and the one above. */
static const char* const kVkAaEdgesHLSL =
    VK_AA_COMMON_HLSL
    "float4 main(float4 pos : SV_Position) : SV_Target\n"
    "{\n"
    "    const int2 at = int2(pos.xy);\n"
    "    const float m = LumaOf(at);\n"
    "    const float left = LumaOf(at + int2(-1, 0)), top = LumaOf(at + int2(0, -1));\n"
    "    const float2 change = abs(float2(m - left, m - top));\n"
    "    if (max(change.x, change.y) < 0.07) return float4(0.0, 0.0, 0.0, 0.0);\n"
    /* next to a much stronger edge a weak one is not seen, and only spoils its shape */
    "    const float2 onward = abs(m - float2(LumaOf(at + int2(1, 0)), LumaOf(at + int2(0, 1))));\n"
    "    const float2 behind = abs(float2(left - LumaOf(at + int2(-2, 0)), top - LumaOf(at + int2(0, -2))));\n"
    "    const float2 both = max(max(change, onward), behind);\n"
    "    const float strongest = max(both.x, both.y);\n"
    "    const float2 edge = step(0.07, change) * step(strongest, 2.0 * change);\n"
    "    return float4(edge, 0.0, 0.0);\n"
    "}\n";

/* SMAA 2: how much of a pixel lies on the other side of its edges. x: of this pixel, in the one above;
 * y: of the one above, in this; z, w: the same for the one to the left. */
static const char* const kVkAaWeightsHLSL =
    VK_AA_COMMON_HLSL
    /* The area between the edge (y = 0) and the straight line from a to b, over the pixel from x to x + 1:
     * where the line is on this pixel's side (y > 0), and where it is on the other. */
    "float2 AreaUnder(float2 a, float2 b, float x)\n"
    "{\n"
    "    const float from = max(x, a.x), to = min(x + 1.0, b.x);\n"
    "    if (to <= from) return float2(0.0, 0.0);\n"
    "    const float slope = (b.y - a.y) / (b.x - a.x);\n"
    "    const float y0 = a.y + slope * (from - a.x), y1 = a.y + slope * (to - a.x);\n"
    "    if (y0 * y1 >= 0.0) {\n"
    "        const float area = 0.5 * (y0 + y1) * (to - from);\n"
    "        return float2(max(area, 0.0), max(-area, 0.0));\n"
    "    }\n"
    "    const float crossing = y0 / (y0 - y1);\n"
    "    const float2 part = 0.5 * (to - from) * float2(y0 * crossing, y1 * (1.0 - crossing));\n"
    "    return float2(max(part.x, 0.0) + max(part.y, 0.0), max(-part.x, 0.0) + max(-part.y, 0.0));\n"
    "}\n"
    /* The edge goes on for "back" pixels before this one and "ahead" pixels after it. turnBack, turnAhead:
     * where it goes at that end, 1 = to this pixel's side, -1 = to the other, 0 = nowhere. The line that
     * the steps stand for starts half a pixel off at an end that turns. */
    "float2 Shares(float back, float ahead, float turnBack, float turnAhead)\n"
    "{\n"
    "    const float whole = back + ahead + 1.0;\n"
    "    if (turnBack * turnAhead < 0.0) return AreaUnder(float2(0.0, 0.5 * turnBack), float2(whole, 0.5 * turnAhead), back);\n"
    "    float2 area = float2(0.0, 0.0);\n"
    "    if (turnBack != 0.0) area += AreaUnder(float2(0.0, 0.5 * turnBack), float2(0.5 * whole, 0.0), back);\n"
    "    if (turnAhead != 0.0) area += AreaUnder(float2(0.5 * whole, 0.0), float2(whole, 0.5 * turnAhead), back);\n"
    "    return area;\n"
    "}\n"
    "static const int Reach = 32;\n"
    /* The edges at a pixel, with the one asked about first: for the edge above, x and y change places. */
    "float2 EdgesAt(int2 at, bool above) { const float2 e = First(at).xy; return above ? e.yx : e; }\n"
    "float2 Follow(int2 at, bool above)\n"
    "{\n"
    "    const int2 along = above ? int2(1, 0) : int2(0, 1), other = above ? int2(0, -1) : int2(-1, 0);\n"
    "    int back = 0, ahead = 0;\n"
    "    float2 turn = float2(0.0, 0.0);\n"
    "    for (; back < Reach; back++) {\n"
    "        const int2 p = at - along * back;\n"
    "        turn = float2(EdgesAt(p, above).y, EdgesAt(p + other, above).y);\n"
    "        if (turn.x + turn.y > 0.5 || EdgesAt(p - along, above).x < 0.5) break;\n"
    "        turn = float2(0.0, 0.0);\n"
    "    }\n"
    "    const float turnBack = turn.x - turn.y;\n"
    "    turn = float2(0.0, 0.0);\n"
    "    for (; ahead < Reach; ahead++) {\n"
    "        const int2 p = at + along * (ahead + 1);\n"
    "        turn = float2(EdgesAt(p, above).y, EdgesAt(p + other, above).y);\n"
    "        if (turn.x + turn.y > 0.5 || EdgesAt(p, above).x < 0.5) break;\n"
    "        turn = float2(0.0, 0.0);\n"
    "    }\n"
    "    return Shares(float(back), float(ahead), turnBack, turn.x - turn.y);\n"
    "}\n"
    "float4 main(float4 pos : SV_Position) : SV_Target\n"
    "{\n"
    "    const int2 at = int2(pos.xy);\n"
    "    const float2 edge = First(at).xy;\n"
    "    float4 share = float4(0.0, 0.0, 0.0, 0.0);\n"
    "    if (edge.y > 0.5) share.xy = Follow(at, true);\n"
    "    if (edge.x > 0.5) share.zw = Follow(at, false);\n"
    "    return share;\n"
    "}\n";

/* SMAA 3: mixes them. t0 = the picture, t1 = the shares. */
static const char* const kVkAaBlendHLSL =
    VK_AA_COMMON_HLSL
    "float4 Second(int2 at) { return aa_second.Load(int3(clamp(at, int2(0, 0), Size() - 1), 0)); }\n"
    "float4 main(float4 pos : SV_Position) : SV_Target\n"
    "{\n"
    "    const int2 at = int2(pos.xy);\n"
    "    const float4 here = First(at), own = Second(at);\n"
    "    const float above = own.x, left = own.z;\n"
    "    const float below = Second(at + int2(0, 1)).y, right = Second(at + int2(1, 0)).w;\n"
    "    if (above + left + below + right < 1e-4) return here;\n"
    "    const bool sideways = max(left, right) > max(above, below);\n"
    "    const float2 share = sideways ? float2(left, right) : float2(above, below);\n"
    "    const int2 to = sideways ? int2(1, 0) : int2(0, 1);\n"
    "    const float3 one = lerp(here.rgb, First(at - to).rgb, share.x), two = lerp(here.rgb, First(at + to).rgb, share.y);\n"
    "    return float4((one * share.x + two * share.y) / (share.x + share.y), here.a);\n"
    "}\n";

/* The passes, and what each reads: set 0 = the copy of the picture, 1 = the edges, 2 = the copy and the shares. */
enum { VK_AA_FXAA, VK_AA_EDGES, VK_AA_WEIGHTS, VK_AA_BLEND, VK_AA_PASSES };
enum { VK_AA_COPY, VK_AA_EDGE_MAP, VK_AA_SHARES, VK_AA_IMAGES };
#define VK_AA_SHOWN 4u   /* pictures a title shows in turn */

static struct {
    int                   state;      /* 0 not tried yet, 1 ready, -1 cannot */
    VkRenderPass          rp;         /* one R8G8B8A8 attachment, nothing loaded */
    VkDescriptorSetLayout set_layout; /* t0, t1, s0 */
    VkPipelineLayout      pipe_layout;
    VkDescriptorPool      pool;
    VkSampler             sampler;
    VkDescriptorSet       set[3];
    VkPipeline            pipe[VK_AA_PASSES];
    u32                   w, h;       /* of the images below, in pixels; 0 = none yet */
    vk_image              image[VK_AA_IMAGES];
    VkFramebuffer         image_fb[VK_AA_IMAGES];
    struct { VkImageView view; VkFramebuffer fb; } shown[VK_AA_SHOWN];   /* the pictures as attachments */
    u32                   shown_next; /* the place the next one gets */
    u32                   scene;      /* the picture on show that has been drawn into in this frame, 0 = none */
    int                   done;       /* this frame has had its pass */
} s_aa;

/* The framebuffers over the title's pictures. Those go with them, so nothing may be in flight. */
static void vk_aa_drop_shown(void)
{
    for (u32 i = 0; i < VK_AA_SHOWN; i++)
        if (s_aa.shown[i].fb) pvkDestroyFramebuffer(s_vk.device, s_aa.shown[i].fb, NULL);
    memset(s_aa.shown, 0, sizeof s_aa.shown);
    s_aa.scene = 0;
}

static void vk_aa_drop_images(void)
{
    vk_rp_close();
    vk_eng_flush();
    for (u32 i = 0; i < VK_AA_IMAGES; i++) {
        if (s_aa.image_fb[i]) pvkDestroyFramebuffer(s_vk.device, s_aa.image_fb[i], NULL);
        s_aa.image_fb[i] = VK_NULL_HANDLE;
        vk_destroy_image(&s_aa.image[i]);
    }
    s_aa.w = s_aa.h = 0;
}

/* Engine shutdown. The device is idle. */
static void vk_aa_shutdown(void)
{
    vk_aa_drop_images();
    vk_aa_drop_shown();
    for (u32 i = 0; i < VK_AA_PASSES; i++)
        if (s_aa.pipe[i]) pvkDestroyPipeline(s_vk.device, s_aa.pipe[i], NULL);
    if (s_aa.pipe_layout) pvkDestroyPipelineLayout(s_vk.device, s_aa.pipe_layout, NULL);
    if (s_aa.pool)        pvkDestroyDescriptorPool(s_vk.device, s_aa.pool, NULL);   /* and the sets */
    if (s_aa.set_layout)  pvkDestroyDescriptorSetLayout(s_vk.device, s_aa.set_layout, NULL);
    if (s_aa.sampler)     pvkDestroySampler(s_vk.device, s_aa.sampler, NULL);
    if (s_aa.rp)          pvkDestroyRenderPass(s_vk.device, s_aa.rp, NULL);
    memset(&s_aa, 0, sizeof s_aa);
}

/* A pipeline that runs one pixel shader over the whole viewport, for all of a render pass's colour targets. `over`:
 * what is there shows through, by the alpha of a colour that is already multiplied by it; the target's own alpha
 * stays. Otherwise the colour replaces it. */
static VkPipeline vk_viewport_pipeline(const char* hlsl, VkRenderPass rp, VkPipelineLayout layout, u32 targets, int over)
{
    VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
    if (vk_eng_translate(kVkDacVertexHLSL, RSX_SHADER_STAGE_VERTEX, &vs)) return VK_NULL_HANDLE;
    if (vk_eng_translate(hlsl, RSX_SHADER_STAGE_FRAGMENT, &fs)) {
        pvkDestroyShaderModule(s_vk.device, vs, NULL);
        return VK_NULL_HANDLE;
    }
    const VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main" } };
    /* No vertex buffers: the three corners come from the vertex index. */
    const VkPipelineVertexInputStateCreateInfo inputs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    const VkPipelineInputAssemblyStateCreateInfo assembly = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    const VkPipelineViewportStateCreateInfo viewport = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1 };
    const VkPipelineRasterizationStateCreateInfo raster = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = VK_CULL_MODE_NONE, .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f };
    const VkPipelineMultisampleStateCreateInfo samples = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    const VkPipelineColorBlendAttachmentState all = {
        .blendEnable = over ? VK_TRUE : VK_FALSE,
        .srcColorBlendFactor = VK_BLEND_FACTOR_ONE, .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .colorBlendOp = VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
        .alphaBlendOp = VK_BLEND_OP_ADD,
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                          VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT };
    const VkPipelineColorBlendAttachmentState each[2] = { all, all };
    const VkPipelineColorBlendStateCreateInfo blend = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = targets, .pAttachments = each };
    const VkDynamicState dynamic[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    const VkPipelineDynamicStateCreateInfo dynamics = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dynamic };
    const VkGraphicsPipelineCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2, .pStages = stages,
        .pVertexInputState = &inputs, .pInputAssemblyState = &assembly, .pViewportState = &viewport,
        .pRasterizationState = &raster, .pMultisampleState = &samples, .pColorBlendState = &blend,
        .pDynamicState = &dynamics, .layout = layout, .renderPass = rp };
    VkPipeline pipe = VK_NULL_HANDLE;
    if (pvkCreateGraphicsPipelines(s_vk.device, VK_NULL_HANDLE, 1, &info, NULL, &pipe) != VK_SUCCESS) pipe = VK_NULL_HANDLE;
    pvkDestroyShaderModule(s_vk.device, vs, NULL);
    pvkDestroyShaderModule(s_vk.device, fs, NULL);
    return pipe;
}

static VkPipeline vk_fullscreen_pipeline(const char* hlsl, VkRenderPass rp, VkPipelineLayout layout, u32 targets)
{
    return vk_viewport_pipeline(hlsl, rp, layout, targets, 0);
}

/* Everything that does not depend on the picture's size, once. 0 = ready. */
static int vk_aa_build(void)
{
    const VkAttachmentDescription attachment = {
        .format = VK_FORMAT_R8G8B8A8_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL };
    const VkAttachmentReference colour = { 0, VK_IMAGE_LAYOUT_GENERAL };
    const VkSubpassDescription subpass = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                           .colorAttachmentCount = 1, .pColorAttachments = &colour };
    const VkRenderPassCreateInfo pass = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                          .attachmentCount = 1, .pAttachments = &attachment,
                                          .subpassCount = 1, .pSubpasses = &subpass };
    if (pvkCreateRenderPass(s_vk.device, &pass, NULL, &s_aa.rp) != VK_SUCCESS) return -1;

    const VkSamplerCreateInfo sampler = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE };
    if (pvkCreateSampler(s_vk.device, &sampler, NULL, &s_aa.sampler) != VK_SUCCESS) return -1;

    /* register(tN) and register(sN): the translator's contract (rsx_shader_spirv.h) */
    const VkDescriptorSetLayoutBinding bindings[3] = {
        { RSX_SPIRV_TEXTURE_BINDING, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { RSX_SPIRV_TEXTURE_BINDING + 1u, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { RSX_SPIRV_SAMPLER_BINDING, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL } };
    const VkDescriptorSetLayoutCreateInfo layout = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                                     .bindingCount = 3, .pBindings = bindings };
    if (pvkCreateDescriptorSetLayout(s_vk.device, &layout, NULL, &s_aa.set_layout) != VK_SUCCESS) return -1;
    const VkPipelineLayoutCreateInfo pipe_layout = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                                     .setLayoutCount = 1, .pSetLayouts = &s_aa.set_layout };
    if (pvkCreatePipelineLayout(s_vk.device, &pipe_layout, NULL, &s_aa.pipe_layout) != VK_SUCCESS) return -1;
    const VkDescriptorPoolSize sizes[2] = { { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 6 }, { VK_DESCRIPTOR_TYPE_SAMPLER, 3 } };
    const VkDescriptorPoolCreateInfo pool = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                              .maxSets = 3, .poolSizeCount = 2, .pPoolSizes = sizes };
    if (pvkCreateDescriptorPool(s_vk.device, &pool, NULL, &s_aa.pool) != VK_SUCCESS) return -1;
    const VkDescriptorSetLayout layouts[3] = { s_aa.set_layout, s_aa.set_layout, s_aa.set_layout };
    const VkDescriptorSetAllocateInfo sets = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                               .descriptorPool = s_aa.pool, .descriptorSetCount = 3, .pSetLayouts = layouts };
    if (pvkAllocateDescriptorSets(s_vk.device, &sets, s_aa.set) != VK_SUCCESS) return -1;

    static const char* const* const programs[VK_AA_PASSES] = { &kVkAaFxaaHLSL, &kVkAaEdgesHLSL, &kVkAaWeightsHLSL, &kVkAaBlendHLSL };
    for (u32 i = 0; i < VK_AA_PASSES; i++)
        if (!(s_aa.pipe[i] = vk_fullscreen_pipeline(*programs[i], s_aa.rp, s_aa.pipe_layout, 1))) return -1;
    return 0;
}

/* A framebuffer over one image of the picture's size. */
static VkFramebuffer vk_aa_framebuffer(VkImageView view)
{
    const VkFramebufferCreateInfo info = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = s_aa.rp,
                                           .attachmentCount = 1, .pAttachments = &view,
                                           .width = s_aa.w, .height = s_aa.h, .layers = 1 };
    VkFramebuffer fb = VK_NULL_HANDLE;
    return pvkCreateFramebuffer(s_vk.device, &info, NULL, &fb) == VK_SUCCESS ? fb : VK_NULL_HANDLE;
}

/* The images for a picture of w x h pixels, and the sets that name them. 0 = ready. */
static int vk_aa_size(u32 w, u32 h)
{
    if (s_aa.w == w && s_aa.h == h) return 0;
    vk_aa_drop_images();   /* waits for the GPU: the sets are free to be written */
    vk_aa_drop_shown();
    s_aa.w = w; s_aa.h = h;
    for (u32 i = 0; i < VK_AA_IMAGES; i++)
        if (vk_create_image(&s_aa.image[i], VK_FORMAT_R8G8B8A8_UNORM, w, h,
                            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                            VK_IMAGE_ASPECT_COLOR_BIT) ||
            !(s_aa.image_fb[i] = vk_aa_framebuffer(s_aa.image[i].view))) {
            vk_aa_drop_images();
            return -1;
        }
    /* what each set has at t0 and t1; a pass that does not read t1 still finds an image there */
    static const u8 inputs[3][2] = { { VK_AA_COPY, VK_AA_COPY }, { VK_AA_EDGE_MAP, VK_AA_EDGE_MAP }, { VK_AA_COPY, VK_AA_SHARES } };
    for (u32 set = 0; set < 3; set++) {
        const VkDescriptorImageInfo images[2] = {
            { VK_NULL_HANDLE, s_aa.image[inputs[set][0]].view, VK_IMAGE_LAYOUT_GENERAL },
            { VK_NULL_HANDLE, s_aa.image[inputs[set][1]].view, VK_IMAGE_LAYOUT_GENERAL } };
        const VkDescriptorImageInfo sampler = { s_aa.sampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
        const VkWriteDescriptorSet writes[3] = {
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s_aa.set[set], .dstBinding = RSX_SPIRV_TEXTURE_BINDING,
              .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &images[0] },
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s_aa.set[set], .dstBinding = RSX_SPIRV_TEXTURE_BINDING + 1u,
              .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &images[1] },
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s_aa.set[set], .dstBinding = RSX_SPIRV_SAMPLER_BINDING,
              .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = &sampler } };
        pvkUpdateDescriptorSets(s_vk.device, 3, writes, 0, NULL);
    }
    if (vk_begin()) { vk_aa_drop_images(); return -1; }
    for (u32 i = 0; i < VK_AA_IMAGES; i++)
        vk_barrier_image(s_aa.image[i].img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    if (vk_submit_and_wait()) { vk_aa_drop_images(); return -1; }
    return 0;
}

/* The framebuffer over the title's picture. */
static VkFramebuffer vk_aa_shown_framebuffer(VkImageView view)
{
    for (u32 i = 0; i < VK_AA_SHOWN; i++)
        if (s_aa.shown[i].fb && s_aa.shown[i].view == view) return s_aa.shown[i].fb;
    const u32 at = s_aa.shown_next++ % VK_AA_SHOWN;
    if (s_aa.shown[at].fb) {
        vk_rp_close();
        vk_eng_flush();
        pvkDestroyFramebuffer(s_vk.device, s_aa.shown[at].fb, NULL);
    }
    s_aa.shown[at].view = view;
    s_aa.shown[at].fb = vk_aa_framebuffer(view);
    return s_aa.shown[at].fb;
}

/* Records one pass: everything before it is finished first, and it covers the whole target. */
static void vk_aa_pass(u32 pass, u32 set, VkFramebuffer target)
{
    vk_cmd_after_everything(s_vk.cmd);
    const VkRect2D area = { { 0, 0 }, { s_aa.w, s_aa.h } };
    const VkRenderPassBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = s_aa.rp,
                                          .framebuffer = target, .renderArea = area };
    const VkViewport viewport = { 0.0f, 0.0f, (float)s_aa.w, (float)s_aa.h, 0.0f, 1.0f };
    vk_gt_mark("antialias", s_aa.w, s_aa.h);
    pvkCmdBeginRenderPass(s_vk.cmd, &begin, VK_SUBPASS_CONTENTS_INLINE);
    pvkCmdBindPipeline(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_aa.pipe[pass]);
    pvkCmdSetViewport(s_vk.cmd, 0, 1, &viewport);
    pvkCmdSetScissor(s_vk.cmd, 0, 1, &area);
    pvkCmdBindDescriptorSets(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_aa.pipe_layout, 0, 1, &s_aa.set[set], 0, NULL);
    pvkCmdDraw(s_vk.cmd, 3, 1, 0, 0);
    pvkCmdEndRenderPass(s_vk.cmd);
}

/* Smooths a colour target in place. */
static void vk_aa_run(u32 target, u32 method)
{
    const vk_eng_obj* const o = vk_eng_get(target, VK_ENG_COLOR);
    if (!o || o->fmt != VK_FORMAT_R8G8B8A8_UNORM || s_aa.state < 0) return;
    if (!s_aa.state) {
        s_aa.state = vk_aa_build() ? -1 : 1;
        VK_LOG("antialiasing: %s\n", s_aa.state > 0 ? "ready" : "the passes could not be made, it stays off");
        if (s_aa.state < 0) return;
    }
    const u32 w = vk_px_w(o, o->w), h = vk_px_h(o, o->h);
    if (vk_aa_size(w, h)) {
        VK_LOG("antialiasing: no memory for %ux%u, it stays off\n", w, h);
        s_aa.state = -1;
        return;
    }
    const VkFramebuffer picture = vk_aa_shown_framebuffer(o->im.view);
    if (!picture) return;

    const int batch = vk_eb_active();
    if (!(batch && s_eb_pending) && vk_begin()) return;
    vk_cmd_after_everything(s_vk.cmd);
    const VkImageCopy whole = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .extent = { w, h, 1 } };
    pvkCmdCopyImage(s_vk.cmd, o->im.img, VK_IMAGE_LAYOUT_GENERAL, s_aa.image[VK_AA_COPY].img, VK_IMAGE_LAYOUT_GENERAL, 1, &whole);
    if (method == RSX_VULKAN_ANTIALIAS_SMAA) {
        vk_aa_pass(VK_AA_EDGES, 0, s_aa.image_fb[VK_AA_EDGE_MAP]);
        vk_aa_pass(VK_AA_WEIGHTS, 1, s_aa.image_fb[VK_AA_SHARES]);
        vk_aa_pass(VK_AA_BLEND, 2, picture);
    } else {
        vk_aa_pass(VK_AA_FXAA, 0, picture);
    }
    vk_cmd_after_everything(s_vk.cmd);
    if (batch) vk_eb_recorded();
    else vk_submit_and_wait();
}

/* Before a draw into `target`, and with 0 before a present: smooths the scene when it is complete. */
static void vk_aa_watch(u32 target)
{
    const u32 method = vk_up_works() ? RSX_VULKAN_ANTIALIAS_OFF : rsx_vulkan_backend_antialias();
    if (s_aa.scene && s_aa.scene != target) {
        const u32 scene = s_aa.scene;
        s_aa.scene = 0;
        s_aa.done = 1;
        if (method != RSX_VULKAN_ANTIALIAS_OFF) vk_aa_run(scene, method);
    } else if (!s_aa.done && target && s_eobj[target].shown) {
        s_aa.scene = target;
    }
}

/* At a present of `surface`: the next frame starts. */
static void vk_aa_presented(u32 surface)
{
    vk_eng_obj* const o = vk_eng_get(surface, VK_ENG_COLOR);
    if (o) o->shown = 1;
    s_aa.done = 0;
}

#endif /* RSX_VK_ANTIALIAS_H */
