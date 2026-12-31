/*
 * ps3recomp - pictures over the finished frames: a small one at the edge (rsx_vulkan_backend_show_notice), a large one in
 * the middle (rsx_vulkan_backend_show_panel) and a small one at the bottom that stays (rsx_vulkan_backend_show_sign).
 *
 * mnc: new. Part of rsx_vulkan_backend.c, which includes it once, after rsx_vk_antialias.h. The pictures go into the
 * offscreen target that every present passes through, after the title's frame, so the window, captures and the
 * read-back all have them. Costs nothing while there is no picture to show.
 */

#ifndef RSX_VK_NOTICE_H
#define RSX_VK_NOTICE_H

#define VK_NOTICE_MOVE    0.25    /* seconds that coming in takes, and going */
#define VK_NOTICE_FRAME_H 1440.0f /* the frame height that pictures are made for */
#define VK_NOTICE_TOP     0.145f  /* where its upper edge is, in frame heights */
#define VK_PANEL_DIM      0.55f   /* how much darker the frame gets around a panel */
#define VK_NOTICE_STAYS   1e30    /* the time of a panel's or a sign's end, until it is told to go */
#define VK_SIGN_MOVE      0.08    /* a sign fades in and out in this time */
#define VK_SIGN_BOTTOM    0.965f  /* where its lower edge is, in frame heights */

/* t0 is the picture, its colour multiplied by its alpha. Around it there is only the darkening. */
static const char* const kVkNoticeHLSL =
    "Texture2D<float4> notice : register(t0);\n"
    "SamplerState notice_linear : register(s0);\n"
    "[[vk::push_constant]] cbuffer Draw { float2 nt_origin; float2 nt_step; float2 nt_size; float nt_fade; float nt_dim; };\n"
    "float4 main(float4 pos : SV_Position) : SV_Target\n"
    "{\n"
    "    const float2 at = (pos.xy - nt_origin) * nt_step;\n"
    "    const bool beside = any(at < 0.0) || any(at > nt_size);\n"
    "    const float4 picture = beside ? float4(0.0, 0.0, 0.0, 0.0) : notice.SampleLevel(notice_linear, at, 0.0);\n"
    "    return float4(picture.rgb, picture.a + (1.0 - picture.a) * nt_dim) * nt_fade;\n"
    "}\n";

typedef struct {
    float origin[2];   /* the picture's upper left corner, in pixels of the frame */
    float step[2];     /* what one of those is in the image, which is 1 x 1 */
    float size[2];     /* the picture's part of the image */
    float fade;        /* 0 gone .. 1 there */
    float dim;         /* VK_PANEL_DIM or 0 */
} vk_notice_draw_constants;

typedef enum {
    VK_NOTICE_EDGE,    /* comes in from the right edge and goes again by itself */
    VK_NOTICE_PANEL,   /* in the middle of a darkened frame, until it is told to go */
    VK_NOTICE_SIGN     /* in the middle of the lower edge, until it is told to go */
} vk_notice_kind;

typedef struct {
    const u32             image_w, image_h;   /* the largest picture */
    const vk_notice_kind  kind;
    pthread_mutex_t       lock;       /* over `waiting` and what describes it */
    u8*                   waiting;    /* a picture that no frame has had yet, NULL = none */
    u32                   waiting_w, waiting_h, waiting_ms;
    int                   leaves;     /* one that stays has been told to go */
    int                   wanted;     /* there is, or was, a picture: read without the lock */

    int                   state;      /* 0 not built yet, 1 ready, -1 cannot; written by the render thread */
    VkRenderPass          rp;         /* over a frame that is there */
    VkDescriptorSetLayout set_layout; /* t0, s0 */
    VkPipelineLayout      pipe_layout;
    VkDescriptorPool      pool;
    VkDescriptorSet       set;
    VkSampler             sampler;
    VkPipeline            pipe;
    vk_image              image;      /* the largest picture's size; a smaller one is in its upper left */
    vk_buffer             stage;      /* the same for the CPU */
    VkFramebuffer         fb;         /* over the offscreen target ... */
    u32                   fb_serial;  /* ... with this view */

    u32                   w, h;       /* the picture on show, in its own pixels; 0 = none */
    double                from, until;   /* seconds, vk_now_seconds */
} vk_notice;
static vk_notice s_notice = { RSX_VULKAN_NOTICE_WIDTH, RSX_VULKAN_NOTICE_HEIGHT, VK_NOTICE_EDGE, .lock = PTHREAD_MUTEX_INITIALIZER };
static vk_notice s_panel = { RSX_VULKAN_PANEL_WIDTH, RSX_VULKAN_PANEL_HEIGHT, VK_NOTICE_PANEL, .lock = PTHREAD_MUTEX_INITIALIZER };
static vk_notice s_sign = { RSX_VULKAN_SIGN_WIDTH, RSX_VULKAN_SIGN_HEIGHT, VK_NOTICE_SIGN, .lock = PTHREAD_MUTEX_INITIALIZER };

/* Any thread: leaves a copy of a picture for the next frame. */
static void vk_notice_ask(vk_notice* n, const u8* rgba, u32 width, u32 height, u32 milliseconds)
{
    if (!rgba || !width || !height || width > n->image_w || height > n->image_h) return;
    u8* const copy = (u8*)malloc((size_t)width * height * 4u);
    if (!copy) return;
    for (size_t i = 0; i < (size_t)width * height * 4u; i += 4) {
        const u32 alpha = rgba[i + 3];
        for (size_t c = 0; c < 3; c++) copy[i + c] = (u8)((rgba[i + c] * alpha + 127u) / 255u);
        copy[i + 3] = (u8)alpha;
    }
    pthread_mutex_lock(&n->lock);
    free(n->waiting);
    n->waiting = copy;
    n->waiting_w = width;
    n->waiting_h = height;
    n->waiting_ms = milliseconds;
    n->leaves = 0;
    pthread_mutex_unlock(&n->lock);
    __atomic_store_n(&n->wanted, 1, __ATOMIC_RELEASE);
}

void rsx_vulkan_backend_show_notice(const u8* rgba, u32 width, u32 height, u32 milliseconds)
{
    vk_notice_ask(&s_notice, rgba, width, height, milliseconds);
}

void rsx_vulkan_backend_show_panel(const u8* rgba, u32 width, u32 height)
{
    vk_notice_ask(&s_panel, rgba, width, height, 0u);
}

void rsx_vulkan_backend_show_sign(const u8* rgba, u32 width, u32 height)
{
    vk_notice_ask(&s_sign, rgba, width, height, 0u);
}

static void vk_notice_leave(vk_notice* n)
{
    pthread_mutex_lock(&n->lock);
    free(n->waiting);
    n->waiting = NULL;
    n->leaves = 1;
    pthread_mutex_unlock(&n->lock);
}

void rsx_vulkan_backend_hide_panel(void) { vk_notice_leave(&s_panel); }
void rsx_vulkan_backend_hide_sign(void)  { vk_notice_leave(&s_sign); }

static int vk_notice_build(vk_notice* n)
{
    const VkAttachmentDescription attachment = {
        .format = VK_FORMAT_R8G8B8A8_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL };
    const VkAttachmentReference colour = { 0, VK_IMAGE_LAYOUT_GENERAL };
    const VkSubpassDescription subpass = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                           .colorAttachmentCount = 1, .pColorAttachments = &colour };
    const VkRenderPassCreateInfo pass = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                          .attachmentCount = 1, .pAttachments = &attachment,
                                          .subpassCount = 1, .pSubpasses = &subpass };
    if (pvkCreateRenderPass(s_vk.device, &pass, NULL, &n->rp) != VK_SUCCESS) return -1;

    const VkSamplerCreateInfo sampler = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE };
    if (pvkCreateSampler(s_vk.device, &sampler, NULL, &n->sampler) != VK_SUCCESS) return -1;

    /* register(tN) and register(sN): the translator's contract (rsx_shader_spirv.h) */
    const VkDescriptorSetLayoutBinding bindings[2] = {
        { RSX_SPIRV_TEXTURE_BINDING, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { RSX_SPIRV_SAMPLER_BINDING, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL } };
    const VkDescriptorSetLayoutCreateInfo layout = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                                     .bindingCount = 2, .pBindings = bindings };
    if (pvkCreateDescriptorSetLayout(s_vk.device, &layout, NULL, &n->set_layout) != VK_SUCCESS) return -1;
    const VkPushConstantRange draw = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(vk_notice_draw_constants) };
    const VkPipelineLayoutCreateInfo pipe_layout = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                                     .setLayoutCount = 1, .pSetLayouts = &n->set_layout,
                                                     .pushConstantRangeCount = 1, .pPushConstantRanges = &draw };
    if (pvkCreatePipelineLayout(s_vk.device, &pipe_layout, NULL, &n->pipe_layout) != VK_SUCCESS) return -1;
    const VkDescriptorPoolSize sizes[2] = { { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1 }, { VK_DESCRIPTOR_TYPE_SAMPLER, 1 } };
    const VkDescriptorPoolCreateInfo pool = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1,
                                              .poolSizeCount = 2, .pPoolSizes = sizes };
    if (pvkCreateDescriptorPool(s_vk.device, &pool, NULL, &n->pool) != VK_SUCCESS) return -1;
    const VkDescriptorSetAllocateInfo one = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                              .descriptorPool = n->pool, .descriptorSetCount = 1,
                                              .pSetLayouts = &n->set_layout };
    if (pvkAllocateDescriptorSets(s_vk.device, &one, &n->set) != VK_SUCCESS) return -1;

    if (vk_create_image(&n->image, VK_FORMAT_R8G8B8A8_UNORM, n->image_w, n->image_h,
                        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT) ||
        vk_create_host_buffer(&n->stage, (VkDeviceSize)n->image_w * n->image_h * 4u,
                              VK_BUFFER_USAGE_TRANSFER_SRC_BIT) || !n->stage.coherent)
        return -1;
    const VkDescriptorImageInfo image = { VK_NULL_HANDLE, n->image.view, VK_IMAGE_LAYOUT_GENERAL };
    const VkDescriptorImageInfo linear = { n->sampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
    const VkWriteDescriptorSet writes[2] = {
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = n->set, .dstBinding = RSX_SPIRV_TEXTURE_BINDING,
          .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &image },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = n->set, .dstBinding = RSX_SPIRV_SAMPLER_BINDING,
          .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = &linear } };
    pvkUpdateDescriptorSets(s_vk.device, 2, writes, 0, NULL);
    n->pipe = vk_viewport_pipeline(kVkNoticeHLSL, n->rp, n->pipe_layout, 1, 1);
    return n->pipe ? 0 : -1;
}

static void vk_notice_prepare_one(vk_notice* n)
{
    if (!__atomic_load_n(&n->wanted, __ATOMIC_ACQUIRE) || n->state) return;
    const int failed = vk_notice_build(n);
    if (failed) VK_LOG("notices over the frame are not possible here\n");
    __atomic_store_n(&n->state, failed ? -1 : 1, __ATOMIC_RELEASE);
}

/* The render thread, before it presents: builds what the first picture needs. */
static void vk_notice_prepare(void)
{
    vk_notice_prepare_one(&s_notice);
    vk_notice_prepare_one(&s_panel);
    vk_notice_prepare_one(&s_sign);
}

/* A picture that waits becomes the one on show: records its way into the image. */
static void vk_notice_take(vk_notice* n, VkCommandBuffer cb)
{
    pthread_mutex_lock(&n->lock);
    u8* const rgba = n->waiting;
    const u32 w = n->waiting_w, h = n->waiting_h, ms = n->waiting_ms;
    n->waiting = NULL;
    const int leaves = n->leaves;
    n->leaves = 0;
    pthread_mutex_unlock(&n->lock);
    const double move = n->kind == VK_NOTICE_SIGN ? VK_SIGN_MOVE : VK_NOTICE_MOVE;
    if (leaves && n->w && n->until == VK_NOTICE_STAYS) n->until = vk_now_seconds() + move;
    if (!rgba) return;

    /* What is beside the picture is clear, so that its edges fade into nothing. A picture that comes within a few
     * frames of another can change this under a copy that still runs. Then a frame that is on its way shows some of
     * the new one early, and the next copy puts it right. */
    memset(n->stage.ptr, 0, (size_t)n->stage.size);
    for (u32 y = 0; y < h; y++)
        memcpy((u8*)n->stage.ptr + (size_t)y * n->image_w * 4u, rgba + (size_t)y * w * 4u, (size_t)w * 4u);
    free(rgba);
    const VkBufferImageCopy region = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                       .imageExtent = { n->image_w, n->image_h, 1 } };
    vk_barrier_image_on(cb, n->image.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    pvkCmdCopyBufferToImage(cb, n->stage.buf, n->image.img, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    vk_barrier_image_on(cb, n->image.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    /* One that stays and is there already only changes, it does not come in again. */
    const int stays = n->kind != VK_NOTICE_EDGE;
    if (!stays || !n->w || n->until != VK_NOTICE_STAYS) n->from = vk_now_seconds();
    n->until = stays ? VK_NOTICE_STAYS : n->from + ms * 0.001;
    n->w = w;
    n->h = h;
}

static void vk_notice_draw_one(vk_notice* n, VkCommandBuffer cb)
{
    if (__atomic_load_n(&n->state, __ATOMIC_ACQUIRE) != 1) return;
    vk_notice_take(n, cb);
    if (!n->w) return;
    const double now = vk_now_seconds();
    if (now >= n->until) { n->w = 0; return; }

    if (!n->fb || n->fb_serial != s_vk.color.serial) {
        /* The old target went after the last present that used it, so nothing uses its framebuffer either. */
        if (n->fb) pvkDestroyFramebuffer(s_vk.device, n->fb, NULL);
        const VkFramebufferCreateInfo info = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = n->rp,
                                               .attachmentCount = 1, .pAttachments = &s_vk.color.view,
                                               .width = vk_out_w(), .height = vk_out_h(), .layers = 1 };
        n->fb_serial = s_vk.color.serial;
        if (pvkCreateFramebuffer(s_vk.device, &info, NULL, &n->fb) != VK_SUCCESS) { n->fb = VK_NULL_HANDLE; return; }
    }

    /* 0 beside the frame .. 1 in its place, slower towards the end */
    const double edge = now - n->from < n->until - now ? now - n->from : n->until - now;
    const int is_panel = n->kind == VK_NOTICE_PANEL, is_sign = n->kind == VK_NOTICE_SIGN;
    const double move = is_sign ? VK_SIGN_MOVE : VK_NOTICE_MOVE;
    const float linear = edge < move ? (float)(edge / move) : 1.0f;
    const float there = 1.0f - (1.0f - linear) * (1.0f - linear);
    const float frame_w = (float)vk_out_w(), frame_h = (float)vk_out_h(), scale = frame_h / VK_NOTICE_FRAME_H;
    const float w = (float)n->w * scale, h = (float)n->h * scale;
    /* A panel is drawn over the whole frame, for the darkening. */
    const float x = is_panel || is_sign ? (float)(int)((frame_w - w) * 0.5f) : frame_w - w * there;
    const float y = is_panel ? (float)(int)((frame_h - h) * 0.5f)
                  : is_sign  ? (float)(int)(frame_h * VK_SIGN_BOTTOM - h) : (float)(int)(frame_h * VK_NOTICE_TOP);
    const VkViewport viewport = is_panel ? (VkViewport){ 0.0f, 0.0f, frame_w, frame_h, 0.0f, 1.0f }
                                         : (VkViewport){ x, y, w, h, 0.0f, 1.0f };
    const u32 left = is_panel || x < 0.0f ? 0u : (u32)x;   /* below 0 in a window that is narrower than the picture */
    const u32 top = is_panel ? 0u : (u32)y;
    const u32 bottom = !is_panel && top + (u32)h + 1u < vk_out_h() ? top + (u32)h + 1u : vk_out_h();
    if (left >= vk_out_w() || top >= bottom) return;
    const VkRect2D area = { { (int32_t)left, (int32_t)top }, { vk_out_w() - left, bottom - top } };
    const vk_notice_draw_constants constants = {
        { x, y }, { 1.0f / (scale * (float)n->image_w), 1.0f / (scale * (float)n->image_h) },
        { (float)n->w / (float)n->image_w, (float)n->h / (float)n->image_h }, there, is_panel ? VK_PANEL_DIM : 0.0f };

    vk_barrier_image_on(cb, s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    const VkRenderPassBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = n->rp,
                                          .framebuffer = n->fb, .renderArea = area };
    pvkCmdBeginRenderPass(cb, &begin, VK_SUBPASS_CONTENTS_INLINE);
    pvkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, n->pipe);
    pvkCmdSetViewport(cb, 0, 1, &viewport);
    pvkCmdSetScissor(cb, 0, 1, &area);
    pvkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, n->pipe_layout, 0, 1, &n->set, 0, NULL);
    pvkCmdPushConstants(cb, n->pipe_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof constants, &constants);
    pvkCmdDraw(cb, 3, 1, 0, 0);
    pvkCmdEndRenderPass(cb);
}

/* Whoever records a present, with the title's frame in the offscreen target: puts the pictures on it. */
static void vk_notice_draw(VkCommandBuffer cb)
{
    vk_notice_draw_one(&s_sign, cb);
    vk_notice_draw_one(&s_panel, cb);
    vk_notice_draw_one(&s_notice, cb);
}

static void vk_notice_shutdown_one(vk_notice* n)
{
    if (n->fb)          pvkDestroyFramebuffer(s_vk.device, n->fb, NULL);
    if (n->pipe)        pvkDestroyPipeline(s_vk.device, n->pipe, NULL);
    if (n->pipe_layout) pvkDestroyPipelineLayout(s_vk.device, n->pipe_layout, NULL);
    if (n->pool)        pvkDestroyDescriptorPool(s_vk.device, n->pool, NULL);   /* and the set */
    if (n->set_layout)  pvkDestroyDescriptorSetLayout(s_vk.device, n->set_layout, NULL);
    if (n->sampler)     pvkDestroySampler(s_vk.device, n->sampler, NULL);
    if (n->rp)          pvkDestroyRenderPass(s_vk.device, n->rp, NULL);
    vk_destroy_image(&n->image);
    vk_destroy_buffer(&n->stage);
    n->fb = VK_NULL_HANDLE;
    n->pipe = VK_NULL_HANDLE;
    n->pipe_layout = VK_NULL_HANDLE;
    n->pool = VK_NULL_HANDLE;
    n->set_layout = VK_NULL_HANDLE;
    n->sampler = VK_NULL_HANDLE;
    n->rp = VK_NULL_HANDLE;
    n->w = 0;
    n->state = 0;
}

/* Engine shutdown. The device is idle. A picture that waits stays for the next engine. */
static void vk_notice_shutdown(void)
{
    vk_notice_shutdown_one(&s_notice);
    vk_notice_shutdown_one(&s_panel);
    vk_notice_shutdown_one(&s_sign);
}

#endif /* RSX_VK_NOTICE_H */
