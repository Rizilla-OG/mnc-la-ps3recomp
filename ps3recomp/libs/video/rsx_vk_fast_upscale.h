/*
 * mnc: rsx_vk_fast_upscale.h: the other upscaler of rsx_vk_upscale.h (the only file that uses this), for a GPU that
 * has no time for FSR: RSX_VULKAN_UPSCALING_FAST.
 *
 * One pass over the display's pixels does it all. The scene is shifted by a part of a pixel in every frame, so its
 * samples of many frames together fill in the pixels between them. The pass takes the picture it made in the frame
 * before, moved to where everything is now, and adds this frame's samples to it: the more, the nearer one lies to
 * the pixel. What the picture before has to say counts only as far as the samples around the pixel allow for it: a
 * colour that none of them comes near belongs to something that is not there any more.
 *
 * That is the way of Brian Karis' "High Quality Temporal Supersampling" (SIGGRAPH 2014), cut down to what a Steam
 * Deck has time for: the maths is what costs here, not the reading, so the limits are plain least and most. It has none of what FSR does for thin lines,
 * for reflections and for what comes out from behind something else: that is what FSR's time goes into.
 */
#ifndef RSX_VK_FAST_UPSCALE_H
#define RSX_VK_FAST_UPSCALE_H

/* t0: the scene. t1: its depth, t2: its motion (both from vk_up_motion). t3: the picture made in the frame before. */
static const char* const kVkFastUpscaleHLSL =
    "Texture2D<float4> fu_scene : register(t0);\n"
    "Texture2D<float> fu_depth : register(t1);\n"
    "Texture2D<float2> fu_motion : register(t2);\n"
    "Texture2D<float4> fu_before : register(t3);\n"
    "SamplerState fu_linear : register(s0);\n"
    "[[vk::push_constant]] cbuffer Draw\n"
    "{\n"
    "    float4 fu_in;\n"      /* the scene's width and height, and 1 / each */
    "    float4 fu_out;\n"     /* the same of the display's picture */
    "    float2 fu_shift;\n"   /* of the scene in this frame, in its pixels */
    "    float fu_first;\n"    /* 1: there is no picture before */
    "    float fu_turn;\n"     /* another number in every frame */
    "};\n"
    "float3 Sample(float x, float y) { return fu_scene.SampleLevel(fu_linear, float2(x, y), 0.0).rgb; }\n"
    "float3 Tap(float x, float y) { return fu_before.SampleLevel(fu_linear, float2(x, y), 0.0).rgb; }\n"
    /* The picture before at a place between its pixels, by a Catmull-Rom curve: the mean of the nearest four would
     * blur it a little in every frame. Of the 16 pixels the ones in the corners hardly count and are left out; a tap
     * between two pixels reads both. Not in 16 bit floats: what they round away would add up from frame to frame. */
    "float3 Before(float2 uv)\n"
    "{\n"
    "    const float2 p = uv * fu_out.xy - 0.5, f = frac(p), centre = p - f + 0.5;\n"
    "    const float2 w0 = f * (f * (1.0 - 0.5 * f) - 0.5), w3 = f * f * (0.5 * f - 0.5), middle = 1.0 - w0 - w3;\n"
    "    const float2 w2 = f * (f * (2.0 - 1.5 * f) + 0.5);\n"
    "    const float2 a = (centre - 1.0) * fu_out.zw, b = (centre + w2 / middle) * fu_out.zw, c = (centre + 2.0) * fu_out.zw;\n"
    "    const float2 low = w0 * middle.yx, high = w3 * middle.yx;\n"
    "    const float here = middle.x * middle.y;\n"
    "    const float3 sum = Tap(b.x, a.y) * low.y + Tap(a.x, b.y) * low.x + Tap(b.x, b.y) * here + Tap(c.x, b.y) * high.x + Tap(b.x, c.y) * high.y;\n"
    "    return sum / (here + low.x + low.y + high.x + high.y);\n"
    "}\n"
    "float4 main(float4 pos : SV_Position) : SV_Target\n"
    "{\n"
    "    const float2 uv = pos.xy * fu_out.zw;\n"
    "    const float2 place = uv * fu_in.xy + fu_shift;\n"      /* in the scene as it was drawn */
    "    const float2 at = floor(place) + 0.5;\n"               /* the nearest sample */
    "    const float2 off = place - at;\n"                      /* from there to here, -0.5 to 0.5 */
    /* The motion of the nearest thing around: an edge moves with what is in front. */
    "    const float2 corner = floor(place - 0.5) + 1.0;\n"
    "    const float4 depths = fu_depth.Gather(fu_linear, corner * fu_in.zw);\n"   /* lower left, lower right, upper right, upper left */
    "    const float2 sides = min(depths.wz, depths.xy);\n"     /* the nearer of the left two, of the right two */
    "    const bool right = sides.y < sides.x;\n"
    "    const float2 column = right ? depths.zy : depths.wx;\n"
    "    const float2 nearest = corner + float2(right ? 0.5 : -0.5, column.y < column.x ? 0.5 : -0.5);\n"
    "    const float2 motion = fu_motion.SampleLevel(fu_linear, nearest * fu_in.zw, 0.0);\n"
    "    const float2 was = uv + motion;\n"
    /* 1 = it stands still .. 0 = it goes by so fast that the frames before say little of it: then this frame's
     * samples count more, and each is spread wider, or their rows would show. */
    "    const float still = 1.0 - saturate((length(motion * fu_out.xy) - 0.5) * 0.08);\n"
    /* The nearest sample and the four beside it make this frame's colour. Each counts by a curve like a bell,
     * (1 - r d^2)^4 at the distance d. */
    "    const float narrow = 0.5 * still + 0.5;\n"
    "    const float base = 1.0 - narrow * dot(off, off), next = base - narrow;\n"
    "    const float2 twice = 2.0 * narrow * off;\n"
    "    float4 w = max(float4(next - twice.x, next + twice.x, next - twice.y, next + twice.y), 0.0);\n"
    "    w *= w; w *= w;\n"
    "    float w0 = base * base; w0 *= w0;\n"
    "    const float2 c = at * fu_in.zw, l = c - fu_in.zw, h = c + fu_in.zw;\n"
    "    const float3 s0 = Sample(c.x, c.y), s1 = Sample(l.x, c.y), s2 = Sample(h.x, c.y), s3 = Sample(c.x, l.y), s4 = Sample(c.x, h.y);\n"
    "    const float3 now = (s0 * w0 + s1 * w.x + s2 * w.y + s3 * w.z + s4 * w.w) / (w0 + dot(w, 1.0));\n"
    /* The picture before, within the limits that these five set. Something that stands still may differ more: a thin
     * line is not in every frame's samples. */
    "    const float3 least = min(min(min(s0, s1), s2), min(s3, s4)), most = max(max(max(s0, s1), s2), max(s3, s4));\n"
    "    const float3 slack = (most - least) * (0.25 * still) + 0.004;\n"
    "    const float3 before = clamp(Before(was), least - slack, most + slack);\n"
    /* How much this frame's samples count: by the distance of the nearest, in the display's pixels. */
    "    const float2 far = off * fu_in.zw * fu_out.xy;\n"
    "    float close = saturate(1.0 - 0.75 * dot(far, far));\n"
    "    close *= close; close *= close;\n"
    "    float share = lerp(lerp(0.04, 0.006, still), lerp(0.18, 0.12, still), close);\n"
    "    if (fu_first > 0.5 || any(was != saturate(was))) share = 1.0;\n"
    /* The picture has 10 bits a colour. A small share of a small difference would be rounded away for good; the noise
     * lets it through now and then. */
    "    const float noise = frac(52.9829189 * frac(dot(pos.xy + 5.588238 * fu_turn, float2(0.06711056, 0.00583715)))) - 0.5;\n"
    "    return float4(lerp(before, now, share) + noise / 1023.0, 1.0);\n"
    "}\n";

#define VK_FU_FORMAT VK_FORMAT_A2B10G10R10_UNORM_PACK32   /* every device can draw into it and sample it */
#define VK_FU_SETS 8u        /* sets of images: one for each frame that may be in flight, as VK_UP_FRAMES */
#define VK_FU_TEXTURES 4u

typedef struct vk_fu_constants {
    float in[4], out[4], shift[2], first, turn;   /* as in the program */
} vk_fu_constants;

static struct {
    int                   state;             /* 0 not tried yet, 1 ready, -1 cannot */
    VkRenderPass          rp;
    VkSampler             sampler;
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout      pipe_layout;
    VkDescriptorPool      pool;
    VkDescriptorSet       set[VK_FU_SETS];
    VkPipeline            pipe;
    VkFramebuffer         fb[2];             /* over the two pictures: one is read while the other is made */
    u32                   turn;
} s_fu;

/* What does not depend on a size, once. 0 = ready. */
static int vk_fu_build(void)
{
    const VkAttachmentDescription attachment = {
        .format = VK_FU_FORMAT, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL };
    const VkAttachmentReference colour = { 0, VK_IMAGE_LAYOUT_GENERAL };
    const VkSubpassDescription subpass = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                           .colorAttachmentCount = 1, .pColorAttachments = &colour };
    const VkRenderPassCreateInfo pass = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1,
                                          .pAttachments = &attachment, .subpassCount = 1, .pSubpasses = &subpass };
    if (pvkCreateRenderPass(s_vk.device, &pass, NULL, &s_fu.rp) != VK_SUCCESS) return -1;
    const VkSamplerCreateInfo sampler = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE };
    if (pvkCreateSampler(s_vk.device, &sampler, NULL, &s_fu.sampler) != VK_SUCCESS) return -1;

    /* register(tN) and register(sN): the translator's contract (rsx_shader_spirv.h) */
    VkDescriptorSetLayoutBinding bindings[VK_FU_TEXTURES + 1u];
    for (u32 i = 0; i < VK_FU_TEXTURES; i++)
        bindings[i] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_TEXTURE_BINDING + i, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1,
                                                      VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    bindings[VK_FU_TEXTURES] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_SAMPLER_BINDING, VK_DESCRIPTOR_TYPE_SAMPLER, 1,
                                                               VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    const VkDescriptorSetLayoutCreateInfo layout = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                                     .bindingCount = VK_FU_TEXTURES + 1u, .pBindings = bindings };
    if (pvkCreateDescriptorSetLayout(s_vk.device, &layout, NULL, &s_fu.set_layout) != VK_SUCCESS) return -1;
    const VkPushConstantRange draw = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(vk_fu_constants) };
    const VkPipelineLayoutCreateInfo pipe_layout = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                                     .setLayoutCount = 1, .pSetLayouts = &s_fu.set_layout,
                                                     .pushConstantRangeCount = 1, .pPushConstantRanges = &draw };
    if (pvkCreatePipelineLayout(s_vk.device, &pipe_layout, NULL, &s_fu.pipe_layout) != VK_SUCCESS) return -1;
    const VkDescriptorPoolSize sizes[2] = { { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_FU_SETS * VK_FU_TEXTURES },
                                            { VK_DESCRIPTOR_TYPE_SAMPLER, VK_FU_SETS } };
    const VkDescriptorPoolCreateInfo pool = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = VK_FU_SETS,
                                              .poolSizeCount = 2, .pPoolSizes = sizes };
    if (pvkCreateDescriptorPool(s_vk.device, &pool, NULL, &s_fu.pool) != VK_SUCCESS) return -1;
    VkDescriptorSetLayout layouts[VK_FU_SETS];
    for (u32 i = 0; i < VK_FU_SETS; i++) layouts[i] = s_fu.set_layout;
    const VkDescriptorSetAllocateInfo sets = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = s_fu.pool,
                                               .descriptorSetCount = VK_FU_SETS, .pSetLayouts = layouts };
    if (pvkAllocateDescriptorSets(s_vk.device, &sets, s_fu.set) != VK_SUCCESS) return -1;
    s_fu.pipe = vk_fullscreen_pipeline(kVkFastUpscaleHLSL, s_fu.rp, s_fu.pipe_layout, 1);
    return s_fu.pipe ? 0 : -1;
}

/* The pictures go away. The GPU is idle. */
static void vk_fu_drop_size(void)
{
    for (u32 i = 0; i < 2; i++) {
        if (s_fu.fb[i]) pvkDestroyFramebuffer(s_vk.device, s_fu.fb[i], NULL);
        s_fu.fb[i] = VK_NULL_HANDLE;
    }
}

/* Two pictures of w x h pixels, format VK_FU_FORMAT, that the pass shall make in turn. 0 = ready. */
static int vk_fu_size(const VkImageView views[2], u32 w, u32 h)
{
    if (!s_fu.state) s_fu.state = vk_fu_build() ? -1 : 1;
    if (s_fu.state < 0) return -1;
    for (u32 i = 0; i < 2; i++) {
        const VkFramebufferCreateInfo info = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = s_fu.rp,
                                               .attachmentCount = 1, .pAttachments = &views[i], .width = w, .height = h, .layers = 1 };
        if (pvkCreateFramebuffer(s_vk.device, &info, NULL, &s_fu.fb[i]) != VK_SUCCESS) {
            s_fu.fb[i] = VK_NULL_HANDLE;
            vk_fu_drop_size();
            return -1;
        }
    }
    return 0;
}

/* Records the pass that makes picture "into" (0 or 1). textures: scene, depth, motion, and the other picture. The
 * frame that used the same set of them last, VK_FU_SETS frames ago, is done. */
static void vk_fu_record(const VkImageView textures[VK_FU_TEXTURES], u32 into, u32 in_w, u32 in_h, u32 out_w, u32 out_h,
                         const float shift[2], int first)
{
    const VkDescriptorSet set = s_fu.set[s_fu.turn++ % VK_FU_SETS];
    VkDescriptorImageInfo images[VK_FU_TEXTURES];
    VkWriteDescriptorSet writes[VK_FU_TEXTURES + 1u];
    for (u32 i = 0; i < VK_FU_TEXTURES; i++) {
        images[i] = (VkDescriptorImageInfo){ VK_NULL_HANDLE, textures[i], VK_IMAGE_LAYOUT_GENERAL };
        writes[i] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
                                            .dstBinding = RSX_SPIRV_TEXTURE_BINDING + i, .descriptorCount = 1,
                                            .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &images[i] };
    }
    const VkDescriptorImageInfo sampler = { s_fu.sampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
    writes[VK_FU_TEXTURES] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
                                                     .dstBinding = RSX_SPIRV_SAMPLER_BINDING, .descriptorCount = 1,
                                                     .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = &sampler };
    pvkUpdateDescriptorSets(s_vk.device, VK_FU_TEXTURES + 1u, writes, 0, NULL);

    const vk_fu_constants constants = {
        { (float)in_w, (float)in_h, 1.0f / (float)in_w, 1.0f / (float)in_h },
        { (float)out_w, (float)out_h, 1.0f / (float)out_w, 1.0f / (float)out_h },
        { shift[0], shift[1] }, first ? 1.0f : 0.0f, (float)(s_fu.turn % 64u) };
    const VkRect2D area = { { 0, 0 }, { out_w, out_h } };
    const VkViewport viewport = { 0.0f, 0.0f, (float)out_w, (float)out_h, 0.0f, 1.0f };
    const VkRenderPassBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = s_fu.rp,
                                          .framebuffer = s_fu.fb[into], .renderArea = area };
    pvkCmdBeginRenderPass(s_vk.cmd, &begin, VK_SUBPASS_CONTENTS_INLINE);
    pvkCmdBindPipeline(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_fu.pipe);
    pvkCmdSetViewport(s_vk.cmd, 0, 1, &viewport);
    pvkCmdSetScissor(s_vk.cmd, 0, 1, &area);
    pvkCmdBindDescriptorSets(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_fu.pipe_layout, 0, 1, &set, 0, NULL);
    pvkCmdPushConstants(s_vk.cmd, s_fu.pipe_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof constants, &constants);
    pvkCmdDraw(s_vk.cmd, 3, 1, 0, 0);
    pvkCmdEndRenderPass(s_vk.cmd);
}

/* Engine shutdown. The device is idle. */
static void vk_fu_shutdown(void)
{
    vk_fu_drop_size();
    if (s_fu.pipe)        pvkDestroyPipeline(s_vk.device, s_fu.pipe, NULL);
    if (s_fu.pipe_layout) pvkDestroyPipelineLayout(s_vk.device, s_fu.pipe_layout, NULL);
    if (s_fu.pool)        pvkDestroyDescriptorPool(s_vk.device, s_fu.pool, NULL);   /* and the sets */
    if (s_fu.set_layout)  pvkDestroyDescriptorSetLayout(s_vk.device, s_fu.set_layout, NULL);
    if (s_fu.sampler)     pvkDestroySampler(s_vk.device, s_fu.sampler, NULL);
    if (s_fu.rp)          pvkDestroyRenderPass(s_vk.device, s_fu.rp, NULL);
    memset(&s_fu, 0, sizeof s_fu);
}

#endif /* RSX_VK_FAST_UPSCALE_H */
