/*
 * mnc: rsx_vk_gpu_times.h: a stopwatch on the GPU, for rsx_vulkan_backend.c (the only file that includes
 * this). PS3RECOMP_VK_GPU_TIMES=1 turns it on; off it costs a test of a flag for each render pass.
 *
 * vk_gt_mark says what the commands from here on are for. The GPU writes down when it has done everything
 * before that, so the time between two marks belongs to the first. Every few hundred frames the log gets a
 * list: how long each kind of work took in a frame, the longest first. PS3RECOMP_VK_GPU_TIMES=2 also lists
 * one frame step by step, in the order of its commands, with the target's number. PS3RECOMP_VK_GPU_TIMES=3
 * takes only the time of whole frames and prints nothing: that is for the lines of a comparison run
 * (SPURS_AB, cellSpurs.c), which turns it on by itself unless PS3RECOMP_VK_GPU_TIMES says something else.
 *
 * The GPU also waits, for the next batch of commands: that is a kind of its own ("waits for commands") and not
 * part of a frame's time.
 *
 * All calls are on the thread that records the draws, outside of a render pass.
 */
#ifndef RSX_VK_GPU_TIMES_H
#define RSX_VK_GPU_TIMES_H

#define VK_GT_FRAMES 8u              /* a frame's times are read when its place is needed again */
#define VK_GT_MARKS  512u            /* in a frame; what comes after them belongs to the last */
#define VK_GT_KINDS  96u
#define VK_GT_EVERY  600u            /* frames between two lists */

/* The time of all frames so far and their number, for who wants the average of a while. */
volatile uint64_t g_vk_gpu_frame_ns, g_vk_gpu_frames_timed;

static struct {
    int         state;               /* 0 not asked yet, 1 on, -1 off */
    VkQueryPool pool;
    double      tick_ms;
    u32         frame;               /* the place in use */
    u32         marks[VK_GT_FRAMES];
    u8          kind[VK_GT_FRAMES][VK_GT_MARKS];
    u32         target[VK_GT_FRAMES][VK_GT_MARKS];   /* what vk_gt_target said */
    u32         next_target;
    int         steps;               /* list a frame's steps too */
    int         totals;              /* only whole frames, no list */
    struct { const char* what; u32 w, h; double ms; u64 count; } kinds[VK_GT_KINDS];
    u32         n_kinds, frames;
    PFN_vkCmdResetQueryPool   reset;
    PFN_vkCmdWriteTimestamp   stamp;
    PFN_vkGetQueryPoolResults results;
} s_gt;

static const char s_gt_waits[] = "waits for commands";

static int vk_gt_init(void)
{
    const char* const asked = getenv("PS3RECOMP_VK_GPU_TIMES");
    const int mode = asked ? atoi(asked) : getenv("SPURS_AB") ? 3 : 0;
    if (!mode) return -1;
    s_gt.steps = mode == 2;
    s_gt.totals = mode == 3;
    VkPhysicalDeviceProperties device;
    pvkGetPhysicalDeviceProperties(s_vk.phys, &device);
    s_gt.tick_ms = (double)device.limits.timestampPeriod * 1e-6;
    s_gt.reset = (PFN_vkCmdResetQueryPool)pvkGetDeviceProcAddr(s_vk.device, "vkCmdResetQueryPool");
    s_gt.stamp = (PFN_vkCmdWriteTimestamp)pvkGetDeviceProcAddr(s_vk.device, "vkCmdWriteTimestamp");
    s_gt.results = (PFN_vkGetQueryPoolResults)pvkGetDeviceProcAddr(s_vk.device, "vkGetQueryPoolResults");
    const PFN_vkCreateQueryPool make = (PFN_vkCreateQueryPool)pvkGetDeviceProcAddr(s_vk.device, "vkCreateQueryPool");
    const VkQueryPoolCreateInfo info = { .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP,
                                         .queryCount = VK_GT_FRAMES * VK_GT_MARKS };
    if (!s_gt.reset || !s_gt.stamp || !s_gt.results || !make || make(s_vk.device, &info, NULL, &s_gt.pool) != VK_SUCCESS) return -1;
    return 1;
}

/* The next mark is about this target or texture (its handle in the engine), for the list of steps. */
static void vk_gt_target(u32 handle)
{
    s_gt.next_target = handle;
}

/* The commands from here on are for `what` (a string that stays), with a picture of w x h pixels. */
static void vk_gt_mark(const char* what, u32 w, u32 h)
{
    if (s_gt.state < 0) return;
    if (!s_gt.state) s_gt.state = vk_gt_init();
    if (s_gt.state < 0) return;
    const u32 at = s_gt.marks[s_gt.frame];
    if (at == VK_GT_MARKS) return;
    /* for whole frames it is enough to know when the GPU has work */
    if (s_gt.totals && at && what != s_gt_waits && s_gt.kinds[s_gt.kind[s_gt.frame][at - 1u]].what != s_gt_waits) return;
    u32 kind = 0;
    while (kind < s_gt.n_kinds && (s_gt.kinds[kind].what != what || s_gt.kinds[kind].w != w || s_gt.kinds[kind].h != h)) kind++;
    if (kind == VK_GT_KINDS) kind--;
    else if (kind == s_gt.n_kinds) {
        s_gt.kinds[kind].what = what; s_gt.kinds[kind].w = w; s_gt.kinds[kind].h = h;
        s_gt.n_kinds++;
    }
    const u32 first = s_gt.frame * VK_GT_MARKS;
    if (!at) s_gt.reset(s_vk.cmd, s_gt.pool, first, VK_GT_MARKS);
    s_gt.stamp(s_vk.cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s_gt.pool, first + at);
    s_gt.kind[s_gt.frame][at] = (u8)kind;
    s_gt.target[s_gt.frame][at] = s_gt.next_target;
    s_gt.next_target = 0;
    s_gt.marks[s_gt.frame] = at + 1u;
}

/* A command buffer has begun, or is about to end. */
static void vk_gt_batch_begins(void) { vk_gt_mark("start of a batch", 0, 0); }
static void vk_gt_batch_ends(void)   { vk_gt_mark(s_gt_waits, 0, 0); }

/* The frame has no more commands. */
static void vk_gt_end(void)
{
    const int totals = s_gt.totals;
    s_gt.totals = 0;
    vk_gt_mark("the end", 0, 0);
    s_gt.totals = totals || s_gt.totals;
}

/* At a present: the next frame starts. */
static void vk_gt_presented(void)
{
    if (s_gt.state <= 0) return;
    s_gt.frame = (s_gt.frame + 1u) % VK_GT_FRAMES;
    static u64 times[VK_GT_MARKS];
    const u32 n = s_gt.marks[s_gt.frame];
    double work = 0.0;
    if (n > 1u && s_gt.results(s_vk.device, s_gt.pool, s_gt.frame * VK_GT_MARKS, n, n * sizeof times[0], times, sizeof times[0],
                               VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
        for (u32 i = 0; i + 1u < n; i++) {
            const u32 kind = s_gt.kind[s_gt.frame][i];
            const double took = times[i + 1u] > times[i] ? (double)(times[i + 1u] - times[i]) * s_gt.tick_ms : 0.0;
            s_gt.kinds[kind].ms += took;
            s_gt.kinds[kind].count++;
            if (s_gt.kinds[kind].what != s_gt_waits) work += took;
        }
        s_gt.frames++;
        g_vk_gpu_frame_ns += (u64)(work * 1e6);
        g_vk_gpu_frames_timed++;
    }
    if (s_gt.steps && s_gt.frames == VK_GT_EVERY && n > 1u) {
        for (u32 i = 0; i + 1u < n; i++) {
            const u32 kind = s_gt.kind[s_gt.frame][i];
            VK_LOG("GPU step %3u at %7.3f ms: %6.3f ms  %s %ux%u, target %u\n", i, (double)(times[i] - times[0]) * s_gt.tick_ms,
                   times[i + 1u] > times[i] ? (double)(times[i + 1u] - times[i]) * s_gt.tick_ms : 0.0,
                   s_gt.kinds[kind].what, s_gt.kinds[kind].w, s_gt.kinds[kind].h, s_gt.target[s_gt.frame][i]);
        }
    }
    s_gt.marks[s_gt.frame] = 0;
    if (s_gt.totals || s_gt.frames < VK_GT_EVERY) return;
    double all = 0.0;
    for (u32 i = 0; i < s_gt.n_kinds; i++) if (s_gt.kinds[i].what != s_gt_waits) all += s_gt.kinds[i].ms;
    VK_LOG("GPU times: %.2f ms a frame\n", all / s_gt.frames);
    for (u32 shown = 0; shown < 24u; shown++) {
        u32 longest = 0;
        for (u32 i = 1; i < s_gt.n_kinds; i++) if (s_gt.kinds[i].ms > s_gt.kinds[longest].ms) longest = i;
        if (s_gt.kinds[longest].ms / s_gt.frames < 0.02) break;
        VK_LOG("GPU times: %6.2f ms  %5.1f x  %s %ux%u\n", s_gt.kinds[longest].ms / s_gt.frames, (double)s_gt.kinds[longest].count / s_gt.frames,
               s_gt.kinds[longest].what, s_gt.kinds[longest].w, s_gt.kinds[longest].h);
        s_gt.kinds[longest].ms = 0.0;
    }
    for (u32 i = 0; i < s_gt.n_kinds; i++) { s_gt.kinds[i].ms = 0.0; s_gt.kinds[i].count = 0; }
    s_gt.frames = 0;
}

/* The upscaler's steps by their number (rsx_fsr3_before_step). */
static void vk_gt_upscaler_step(u32 number, u32 groups_x, u32 groups_y)
{
    static const char* const names[] = { "FSR step 0", "FSR step 1", "FSR step 2", "FSR step 3", "FSR step 4", "FSR step 5",
                                         "FSR step 6", "FSR step 7", "FSR step 8", "FSR step 9", "FSR step 10", "FSR steps after" };
    const u32 last = (u32)(sizeof names / sizeof names[0]) - 1u;
    vk_gt_mark(names[number < last ? number : last], groups_x, groups_y);
}

static void vk_gt_shutdown(void)
{
    const PFN_vkDestroyQueryPool drop = s_gt.pool ? (PFN_vkDestroyQueryPool)pvkGetDeviceProcAddr(s_vk.device, "vkDestroyQueryPool") : NULL;
    if (drop) drop(s_vk.device, s_gt.pool, NULL);
    memset(&s_gt, 0, sizeof s_gt);
}

/* PS3RECOMP_VK_GPU_FIXED_CLOCK=1: the GPU runs at one clock for as long as the program does, so that the times of
 * two runs or of two settings can be compared (left alone it slows down when it has less to do). The lock that
 * Vulkan's performance counters need brings it with it on AMD's RADV; the counters themselves are not used. The
 * clock is a high one: for measuring, not for playing on a small power budget. */
static int s_fixed_clock;

/* Before the device is made: adds what the lock needs to the extensions and to the chain of features. */
static const void* vk_fixed_clock_features(const void* chain, const char** exts, u32* ext_count)
{
    s_fixed_clock = 0;
    const char* const asked = getenv("PS3RECOMP_VK_GPU_FIXED_CLOCK");
    if (!asked || !atoi(asked) ||
        !vk_has_device_extension(s_vk.phys, VK_KHR_PERFORMANCE_QUERY_EXTENSION_NAME)) return chain;
    static VkPhysicalDevicePerformanceQueryFeaturesKHR counters;
    counters = (VkPhysicalDevicePerformanceQueryFeaturesKHR){
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PERFORMANCE_QUERY_FEATURES_KHR, .pNext = (void*)chain,
        .performanceCounterQueryPools = VK_TRUE };
    exts[(*ext_count)++] = VK_KHR_PERFORMANCE_QUERY_EXTENSION_NAME;
    s_fixed_clock = 1;
    return &counters;
}

/* After that: takes the lock. It ends with the device. */
static void vk_fixed_clock_take(void)
{
    if (!s_fixed_clock) return;
    const PFN_vkAcquireProfilingLockKHR take =
        (PFN_vkAcquireProfilingLockKHR)pvkGetDeviceProcAddr(s_vk.device, "vkAcquireProfilingLockKHR");
    const VkAcquireProfilingLockInfoKHR info = { .sType = VK_STRUCTURE_TYPE_ACQUIRE_PROFILING_LOCK_INFO_KHR, .timeout = 1000000000ull };
    const VkResult got = take ? take(s_vk.device, &info) : VK_ERROR_EXTENSION_NOT_PRESENT;
    VK_LOG("GPU clock: %s (%d)\n", got == VK_SUCCESS ? "fixed" : "could not be fixed", (int)got);
}

#endif /* RSX_VK_GPU_TIMES_H */
