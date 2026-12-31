/* spurs_job.c — stage and enter a SPURS jobchain job the way Sony's jm2 does.
 *
 * A job binary is not an SPU ELF and not a policy module: it is a raw image
 * built by the SDK's job_elf-to-bin, linked against Sony's job_start_w_crt.o.
 * That CRT is what every job entry actually runs first — it saves r3/r4, runs
 * the ctors, and calls
 *
 *     void cellSpursJobMain2(CellSpursJobContext2 *jobContext,   // r3
 *                            CellSpursJob256      *job);         // r4
 *
 * (target/spu/include/cell/spurs/job_chain.h). Both are LOCAL STORE pointers,
 * so the manager must have laid the whole working set out in LS before entry.
 * Entering a job without that context is what left LBP's job parked with zero
 * DMA traffic: it reads its ioBuffer pointer out of a zeroed context and stalls.
 *
 * The layout is pinned by _cellSpursCheckJob() in
 * target/common/include/cell/spurs/job_descriptor.h, which sums the exact LS a
 * job consumes. For a jobchain it runs with align = 1024, isScratchStackUnified
 * = 1, maxUsableMemorySize = CELL_SPURS_MAX_SIZE_JOB_MEMORY (234 KB):
 *
 *     align1024(sizeBinary<<4)                                   binary + bss
 *   + align1024(sizeInOrInOut)                                   ioBuffer
 *   + align1024(sizeOut)                                         oBuffer
 *   + align1024((sizeScratch<<4) + (sizeStack ? sizeStack<<4 : 8192))
 *                                                                scratch + stack
 *   + per cache entry: align1024(size)                           cacheBuffer[0..3]
 *
 * We reproduce that arithmetic rather than invent a layout, so a job that
 * range-checks its own buffers sees what it would on hardware.
 *
 * Load address: the job binary is position-independent (job_start_w_crt derives
 * its load delta with a brsl-to-next / subtract-link-time-address idiom), so jm2
 * may place it anywhere. We place it at LS 0 — the lifted C is keyed to
 * link-time addresses, which makes the delta zero and the lifted branch targets
 * exact.
 */

#include "spu_coherency.h"
#include "spu_workload.h"
#include "spu_context.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>   /* mnc: clock_gettime for the interpreter-run timing */
#include "ps3emu/log_first.h"
#include "ps3emu/ps3_env_once.h"   /* ps3_env_once: each switch looked up once */

extern uint8_t* vm_base;
extern int spu_run_with_halt(void (*)(spu_context*), spu_context*);

/* ---- guest reads (big-endian) ------------------------------------------ */
static uint32_t g32(uint32_t ea)
{
    const uint8_t* p = vm_base + ea;
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}
static uint16_t g16(uint32_t ea)
{
    const uint8_t* p = vm_base + ea;
    return (uint16_t)(((uint32_t)p[0] << 8) | (uint32_t)p[1]);
}
static uint64_t g64(uint32_t ea)
{
    return ((uint64_t)g32(ea) << 32) | (uint64_t)g32(ea + 4);
}

/* ---- local-store writes (big-endian) ----------------------------------- */
static void ls32(uint8_t* ls, uint32_t o, uint32_t v)
{
    ls[o] = (uint8_t)(v >> 24); ls[o+1] = (uint8_t)(v >> 16);
    ls[o+2] = (uint8_t)(v >> 8); ls[o+3] = (uint8_t)v;
}
static void ls16(uint8_t* ls, uint32_t o, uint16_t v)
{
    ls[o] = (uint8_t)(v >> 8); ls[o+1] = (uint8_t)v;
}

/* CellSpursJobHeader, 48 B — job_descriptor.h */
enum {
    JH_EA_BINARY           = 0x00,   /* be u64; low bit = CACHE_INHIBIT flag */
    JH_SIZE_BINARY         = 0x08,   /* be u16; bytes >> 4                   */
    JH_SIZE_DMA_LIST       = 0x0A,   /* be u16; input list size in BYTES     */
    JH_EA_HIGH_INPUT       = 0x0C,
    JH_USE_INOUT_BUFFER    = 0x10,
    JH_SIZE_IN_OR_INOUT    = 0x14,
    JH_SIZE_OUT            = 0x18,
    JH_SIZE_STACK          = 0x1C,   /* be u16; quadwords */
    JH_SIZE_SCRATCH        = 0x1E,   /* be u16; quadwords */
    JH_EA_HIGH_CACHE       = 0x20,
    JH_SIZE_CACHE_DMA_LIST = 0x24,   /* be u32; bytes */
    JH_JOB_TYPE            = 0x2C,
    JH_SIZE                = 0x30,
};

/* CellSpursJobContext2, 48 B — job_context_types.h. SPU pointers are 32-bit LS
 * offsets and the struct lives in local store, so every field is big-endian. */
enum {
    JC_IO_BUFFER          = 0x00,
    JC_CACHE_BUFFER       = 0x04,   /* void *cacheBuffer[4] */
    JC_SIZE_JOB_DESC      = 0x14,   /* sizeJobDescriptor:4 + pad:28 */
    JC_NUM_IO_BUFFER      = 0x18,
    JC_NUM_CACHE_BUFFER   = 0x1A,
    JC_O_BUFFER           = 0x1C,
    JC_S_BUFFER           = 0x20,
    JC_DMA_TAG            = 0x24,
    JC_EA_JOB_DESCRIPTOR  = 0x28,   /* be u64 */
    JC_SIZE               = 0x30,
};

#define ALIGN1024(x)  (((x) + 1023u) & ~1023u)
#define JOB_DMA_TAG   20u          /* "one of: {20,21}" — job_context_types.h */
#define JOB_STACK_DEFAULT 8192u    /* _cellSpursCheckJob's sizeStack==0 default */

/* Local store of the most recent job, kept alive past the run.
 *
 * A title can poll the SPU that runs a job chain with sys_spu_thread_read_LS,
 * identifying it by the CHAIN HANDLE rather than an lv2 thread id -- Tokyo
 * Jungle reads its bus counts that way, 45k polls of offset 0 in a 45 s run.
 * The job context is a stack local, so by the time the PPU looks there is
 * nothing to read and every poll fails. Retain the store and let the syscall
 * resolve a chain handle to it. */
static uint8_t  s_job_ls[SPU_LS_SIZE];
static int      s_job_ls_valid;
uint32_t        g_spurs_job_ls_handle;   /* set by the chain walker */

const uint8_t* spurs_job_ls_for_handle(uint32_t handle)
{
    if (!s_job_ls_valid || !handle || handle != g_spurs_job_ls_handle) return 0;
    return s_job_ls;
}

/* Last outbound mailbox posted by a finished job (see below). */
/* THREAD-LOCAL. A job's answer is read back by the completion event that
 * follows it, and jc_execute signals immediately after each job -- but the walk
 * runs on whichever guest thread drives the chain, and more than one can be in
 * flight. As plain globals these were clobbered between a job finishing and its
 * own completion being pushed, so a query could be answered with an unrelated
 * job's mailbox. Per-thread keeps each job paired with its own answer. */
/* __declspec(thread) for MSVC only: MinGW GCC ignores it, which would make
 * these process-wide. spurs_job.c and cellSpurs.c must agree. */
#if defined(_MSC_VER)
#  define SPURS_JOB_TLS __declspec(thread)
#else
#  define SPURS_JOB_TLS __thread
#endif
SPURS_JOB_TLS uint32_t g_spurs_job_mbox, g_spurs_job_mbox_intr;
/* The command this job ran, read from its own command block. Only a query
 * expects an answer back through the completion event. */
SPURS_JOB_TLS uint32_t g_spurs_job_cmd;
SPURS_JOB_TLS int g_spurs_job_mbox_valid;
/* The SPU number a job sees (cellSpursGetCurrentSpuId, kernel LS 0x1C8). A host
 * thread that runs jobs concurrently with others must claim its own: titles
 * key per-SPU resources on it (Edge output rings, one RSX label per SPU), and
 * two jobs that both think they are SPU 0 corrupt each other's ring. */
SPURS_JOB_TLS uint32_t g_spurs_job_spu_num;
void spurs_job_set_spu_num(uint32_t n) { g_spurs_job_spu_num = n; }
/* mnc: the CellSpurs EA of the chain this thread walks (0 = unknown). The SPU
 * job library reads it from the kernel context at LS 0x1C0 (lqa 0x1C0) when a
 * job kicks a chain itself (cellSpursRunJobChain on the SPU, EBOOT job 0x7D4D SPU
 * 0xE5E0: GETLLAR/PUTLLC on the CellSpurs line to set the workload signal). */
SPURS_JOB_TLS uint32_t g_spurs_job_spurs_ea;
void spurs_job_set_spurs_ea(uint32_t ea) { g_spurs_job_spurs_ea = ea; }
/* mnc: called after every job; the job-chain code installs it to resume chains
 * whose guard an SPU job released (cellSpurs.c, jc_poll_parked_guards). */
void (*g_spurs_job_after_hook)(void);
/* mnc: how this thread's last job stopped, for the record of a task manager's jobs (libs/spurs/spurs_task_record.h) */
SPURS_JOB_TLS uint32_t g_spurs_job_exit_stop, g_spurs_job_exit_pc;
/* mnc: and what it was last sending or fetching: main memory's address, the local store's, the bytes, and the first
 * eight of them as they are in the local store */
SPURS_JOB_TLS uint32_t g_spurs_job_exit_dma[3];
SPURS_JOB_TLS uint64_t g_spurs_job_exit_dma_data;

/* mnc: does the job image load the kernel context quadword at LS 0x1C0
 * (lqa rt, 0x1C0 = 0x30803800 | rt)? Cached per image id (0 unknown, 1 no,
 * 2 yes; several chain threads run jobs at once, so one atomic byte each):
 * the scan is the whole binary and jobs run thousands of times a second. */
static int spurs_job_reads_kernel_ctx(int image_id, const uint8_t* bin, uint32_t size)
{
    static unsigned char s_cache[64];
    const int cacheable = image_id >= 0 && image_id < 64;
    if (cacheable) {
        const unsigned char c = __atomic_load_n(&s_cache[image_id], __ATOMIC_RELAXED);
        if (c) return c == 2;
    }
    int yes = 0;
    for (uint32_t o = 0; o + 4 <= size; o += 4) {
        const uint32_t w = ((uint32_t)bin[o] << 24) | ((uint32_t)bin[o+1] << 16) |
                           ((uint32_t)bin[o+2] << 8) | bin[o+3];
        if ((w & 0xFFFFFF80u) == 0x30803800u) { yes = 1; break; }
    }
    if (cacheable) __atomic_store_n(&s_cache[image_id], (unsigned char)(yes ? 2 : 1), __ATOMIC_RELAXED);
    return yes;
}

/* mnc: MNC_SPU_JOB_INTERP=<image id> (diagnostic): while the file named by
 * MNC_SPU_JOB_INTERP_GATE exists (or always, without a gate), run that job
 * image through the SPU interpreter instead of its lifted code, as a pure
 * interpretation (image_id -1, so it never rejoins lifted functions). The
 * interpreter is generated separately from the lifter, so comparing what the
 * two produce for the same job localises a lifter bug. Used on Midnight Club
 * LA's Edge geometry job (0x91DB), whose command-buffer holes come out empty. */
static void mnc_job_interp_entry(spu_context* ctx)
{
    extern uint32_t spu_interp_run(spu_context* ctx, uint32_t start_lsa);
    spu_interp_run(ctx, 0u);   /* the job image is staged at LS 0 */
}

static int mnc_job_interp_wanted(int image_id)
{
    static int interp_image = -2;
    static const char* gate;
    static unsigned polls;
    static int open;
    if (interp_image == -2) {
        const char* e = ps3_env_once("MNC_SPU_JOB_INTERP");
        gate = ps3_env_once("MNC_SPU_JOB_INTERP_GATE");
        interp_image = e ? atoi(e) : -1;
    }
    if (interp_image < 0 || interp_image != image_id) return 0;
    /* MNC_SPU_JOB_INTERP_EVERY=<n>: interpret only every n-th run of the image,
     * so the game keeps its frame rate while a few interpreted runs sample it. */
    {
        static unsigned every;
        static unsigned runs;
        if (!every) {
            const char* e = ps3_env_once("MNC_SPU_JOB_INTERP_EVERY");
            every = (e && atoi(e) > 0) ? (unsigned)atoi(e) : 1u;
        }
        if (__atomic_fetch_add(&runs, 1u, __ATOMIC_RELAXED) % every) return 0;
    }
    if (!gate) return 1;
    if ((__atomic_fetch_add(&polls, 1u, __ATOMIC_RELAXED) & 255u) == 0) {
        FILE* gf = fopen(gate, "rb");
        __atomic_store_n(&open, gf != NULL, __ATOMIC_RELAXED);
        if (gf) fclose(gf);
    }
    return __atomic_load_n(&open, __ATOMIC_RELAXED);
}

#ifndef _WIN32
#include <pthread.h>
#include <stddef.h>
/* ---------------------------------------------------------------------------
 * mnc: lazy local-store clear (on by default; SPURS_JOB_LAZY_LS=0 turns it off).
 *
 * A job enters with a local store that is zero everywhere except what is
 * staged for it. That took a fresh context for every job: a 256 KB memset.
 * Midnight Club LA runs about 55,000 Edge geometry jobs a second on a chain
 * that is the frame rate, and a tenth of that chain's time was this memset.
 *
 * Each host thread now keeps one context between jobs, together with the end
 * of the area the last job could have written: its staged regions (binary,
 * in/out buffers, scratch, stack, cache buffers) all lie in [0, dirty_end),
 * and the job context and descriptor in the top block. The next job clears
 * only those two areas, so it enters with the same bytes as before.
 *
 * This holds as long as a job keeps to the memory it declared. To catch one
 * that does not, the area between dirty_end and the top block is scanned
 * after the first 512 runs of each image and after every 64th run from then
 * on. A stray write is logged once and that image goes back to the full
 * clear for good.
 * -----------------------------------------------------------------------*/
#define JOB_LS_TOP_BLOCK   (SPU_LS_SIZE - 0x440u)   /* job context + descriptor, see ctx_ls / desc_ls */
#define JOB_CTX_SPARE_MAX  16
typedef struct job_ctx_holder {
    uint32_t dirty_end;   /* LS [0, dirty_end) may hold the last job's bytes */
    int      busy;        /* a job is running in ctx (a nested run must not share it) */
    uint32_t bin_ea, bin_size;   /* the binary that is at LS 0, see job_bin_keep; bin_size 0: none */
    int      bin_image;
    int      cleared;     /* JOB_CLEAR_*: how the store was cleared for the job that runs */
    uint32_t bin_kept;    /* how much of its binary was kept for the job that runs, for the message about a write into it */
    spu_context ctx;
} job_ctx_holder;
static job_ctx_holder* s_job_ctx_spare[JOB_CTX_SPARE_MAX];   /* contexts of threads that ended */
static int             s_job_ctx_spares;
static pthread_mutex_t s_job_ctx_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_key_t   s_job_ctx_key;
static pthread_once_t  s_job_ctx_once = PTHREAD_ONCE_INIT;
static SPURS_JOB_TLS job_ctx_holder* t_job_ctx_holder;
static uint8_t  s_job_ls_wild[256];      /* by image id: wrote outside its regions, always full clear */
static unsigned s_job_ls_checks[256];    /* by image id: runs counted for the scan schedule */

static int job_lazy_ls_on(void)
{
    static int s_on = -1;
    if (s_on < 0) { const char* e = ps3_env_once("SPURS_JOB_LAZY_LS"); s_on = (e && !strcmp(e, "0")) ? 0 : 1; }
    return s_on;
}

/* A thread is ending: keep its context for the next thread, which finds it in
 * the state dirty_end describes. Chain walkers are short-lived threads. */
static void job_ctx_thread_exit(void* value)
{
    job_ctx_holder* holder = (job_ctx_holder*)value;
    if (!holder) return;
    pthread_mutex_lock(&s_job_ctx_mu);
    if (!holder->busy && s_job_ctx_spares < JOB_CTX_SPARE_MAX) {
        s_job_ctx_spare[s_job_ctx_spares++] = holder;
        holder = NULL;
    }
    pthread_mutex_unlock(&s_job_ctx_mu);
    if (holder) spu_mfc_release(&holder->ctx);   /* it kept its DMA engine from job to job */
    free(holder);
}
static void job_ctx_key_make(void)
{
    (void)pthread_key_create(&s_job_ctx_key, job_ctx_thread_exit);
}

/* This thread's kept context, or NULL when it is in use or cannot be made. */
static job_ctx_holder* job_ctx_take(void)
{
    job_ctx_holder* holder = t_job_ctx_holder;
    if (holder) return holder->busy ? NULL : holder;
    pthread_once(&s_job_ctx_once, job_ctx_key_make);
    pthread_mutex_lock(&s_job_ctx_mu);
    if (s_job_ctx_spares) holder = s_job_ctx_spare[--s_job_ctx_spares];
    pthread_mutex_unlock(&s_job_ctx_mu);
    if (!holder) {
        void* memory = NULL;
        if (posix_memalign(&memory, 64, sizeof(job_ctx_holder)) != 0) return NULL;
        holder = (job_ctx_holder*)memory;
        memset(holder, 0, sizeof(*holder));   /* all zero: dirty_end 0 is true */
    }
    if (pthread_setspecific(s_job_ctx_key, holder) != 0) { free(holder); return NULL; }
    t_job_ctx_holder = holder;
    return holder;
}

/* ---------------------------------------------------------------------------
 * mnc: less to clear and to copy before a job.
 *
 * SPURS_JOB_LS_CLEAR=0: the job finds what the last one left in its buffers, scratch and stack. That is what an SPU gives
 * it: nothing clears a local store between two jobs, so no job that works there counts on zeros. =poison fills them with
 * a pattern instead, to try a title out: with that it must run as well as ever. The block of the job context and the
 * descriptor is cleared all the same.
 *
 * SPURS_JOB_KEEP_BINARY=1: a thread that ran the same job binary last time does not copy it again, as far as jobs leave
 * it alone. How far that is, is found out per image: after each of its first JOB_BIN_LEARN runs the local store is
 * compared with main memory, and the first byte that differs is where its data begins. From there on it is copied for
 * every job. Every 64th run is compared after that too; an image that has written further down is copied whole for good.
 * Right for binaries that lie in the read-only part of the title's program, where an address means the same bytes for
 * the whole run.
 *
 * In Midnight Club LA, with 200 jobs a frame of 40 to 80 KB each, the two were 3 % of all CPU time.
 * -----------------------------------------------------------------------*/
enum { JOB_CLEAR_ZERO, JOB_CLEAR_NOT, JOB_CLEAR_POISON };
#define JOB_BIN_LEARN      512u
/* Where the SPURS kernel keeps its own words on an SPU, below every job. Here a job's binary begins at 0, so what the job
 * and spu_run_spurs_job write to those addresses (Midnight Club LA's Edge geometry job a line at 0x80, now and then)
 * lands in the binary. Copied for every job, never compared. */
#define JOB_BIN_KERNEL     0x300u
volatile int g_spu_job_stage_full;            /* in-run comparison SPURS_AB=jobls (libs/spurs/cellSpurs.c): nonzero = clear and copy all */
static uint32_t s_job_bin_runs[256];          /* by image id: runs compared or counted */
static uint32_t s_job_bin_data[256];          /* by image id: 1 + the first byte that ever changed; 0 = none yet */
static uint8_t  s_job_bin_whole[256];         /* by image id: do not keep it */

static int job_clear_how(void)
{
    static int s_how = -1;
    if (s_how < 0) {
        const char* e = ps3_env_once("SPURS_JOB_LS_CLEAR");
        s_how = !e ? JOB_CLEAR_ZERO : !strcmp(e, "poison") ? JOB_CLEAR_POISON : !strcmp(e, "0") ? JOB_CLEAR_NOT : JOB_CLEAR_ZERO;
    }
    return g_spu_job_stage_full ? JOB_CLEAR_ZERO : s_how;
}

static int job_bin_keep_on(void)
{
    static int s_on = -1;
    if (s_on < 0) { const char* e = ps3_env_once("SPURS_JOB_KEEP_BINARY"); s_on = e && *e == '1'; }
    return s_on;
}

/* From where on an image's binary is copied for every job, when the first byte seen to change is data - 1 (0: none seen).
 * Its data begins a little further down, perhaps with words that change seldom, so there is a margin. */
static uint32_t job_bin_copy_from(uint32_t data, uint32_t size)
{
    if (!data) return size;
    const uint32_t from = (data - 1u) & ~1023u;
    return from > 1024u ? from - 1024u : 0u;
}

/* How many bytes of this binary are still at LS 0 from the last job of this thread. */
static uint32_t job_bin_keep(const job_ctx_holder* holder, int image_id, uint32_t ea, uint32_t size)
{
    const unsigned slot = (unsigned)image_id & 255u;
    if (!job_bin_keep_on() || g_spu_job_stage_full || holder->bin_size != size || holder->bin_ea != ea || holder->bin_image != image_id) return 0;
    if (__atomic_load_n(&s_job_bin_whole[slot], __ATOMIC_RELAXED)) return 0;
    if (__atomic_load_n(&s_job_bin_runs[slot], __ATOMIC_RELAXED) < JOB_BIN_LEARN) return 0;
    return job_bin_copy_from(__atomic_load_n(&s_job_bin_data[slot], __ATOMIC_RELAXED), size);
}

/* The first byte in which the binary at LS 0 is not the one in main memory, or size. */
static uint32_t job_bin_first_change(const uint8_t* ls, const uint8_t* binary, uint32_t size)
{
    for (uint32_t at = JOB_BIN_KERNEL; at < size; at += 256u) {
        const uint32_t n = size - at < 256u ? size - at : 256u;
        if (!memcmp(ls + at, binary + at, n)) continue;
        for (uint32_t k = 0; k < n; k++) if (ls[at + k] != binary[at + k]) return at + k;
    }
    return size;
}

/* A job is over: what is at LS 0 now, and what that says about its image. */
static void job_bin_done(job_ctx_holder* holder, int image_id, uint32_t ea, uint32_t size)
{
    const unsigned slot = (unsigned)image_id & 255u;
    if (!job_bin_keep_on()) { holder->bin_size = 0; return; }
    holder->bin_ea = ea;
    holder->bin_size = size;
    holder->bin_image = image_id;
    const uint32_t run = __atomic_fetch_add(&s_job_bin_runs[slot], 1u, __ATOMIC_RELAXED);
    if (run >= JOB_BIN_LEARN && (run & 63u) != 0) return;
    const uint32_t first = job_bin_first_change(holder->ctx.ls_store, vm_base + ea, size);
    if (first >= size) return;
    uint32_t known = __atomic_load_n(&s_job_bin_data[slot], __ATOMIC_RELAXED);
    if (known && first + 1u >= known) return;
    if (run >= JOB_BIN_LEARN && first >= job_bin_copy_from(known, size)) return;   /* in the part that is copied anyway */
    if (run >= JOB_BIN_LEARN) {
        static unsigned s_told;
        __atomic_store_n(&s_job_bin_whole[slot], 1, __ATOMIC_RELAXED);
        if (__atomic_fetch_add(&s_told, 1u, __ATOMIC_RELAXED) < 24u) {
            const uint8_t* ls = holder->ctx.ls_store;
            uint32_t differ = 0;
            for (uint32_t k = first; k < size; k++) differ += ls[k] != vm_base[ea + k];
            char is[36], was[36];
            for (uint32_t k = 0; k < 16u; k++) {
                snprintf(is + 2u * k, 3, "%02X", ls[(first & ~15u) + k]);
                snprintf(was + 2u * k, 3, "%02X", vm_base[ea + (first & ~15u) + k]);
            }
            fprintf(stderr, "[spurs-job] image %d wrote LS 0x%05X of its binary (%u bytes) for the first time in run %u, copied "
                            "whole from now on: %s, was %s, %u bytes differ from there on, clear=%d kept=%u stop=0x%X\n",
                    image_id, first, size, run, is, was, differ, holder->cleared, holder->bin_kept, holder->ctx.stop_code);
        }
    }
    while ((!known || first + 1u < known) &&
           !__atomic_compare_exchange_n(&s_job_bin_data[slot], &known, first + 1u, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) { }
}

/* What was found out about an image, once it is through its first runs. */
static void job_bin_report(int image_id, uint32_t ea, uint32_t size)
{
    const unsigned slot = (unsigned)image_id & 255u;
    static uint8_t s_told[256];
    if (__atomic_load_n(&s_told[slot], __ATOMIC_RELAXED) || __atomic_load_n(&s_job_bin_runs[slot], __ATOMIC_RELAXED) < JOB_BIN_LEARN) return;
    if (__atomic_exchange_n(&s_told[slot], 1, __ATOMIC_RELAXED)) return;
    fprintf(stderr, "[spurs-job] image %d: binary 0x%08X, %u bytes, %u of them stay from job to job\n", image_id, ea, size,
            job_bin_copy_from(__atomic_load_n(&s_job_bin_data[slot], __ATOMIC_RELAXED), size));
}

/* Make the kept context look like spu_context_init left it, for a job whose
 * binary (size_bin bytes, copied in by the caller) covers the start of LS. */
static void job_ctx_reset(job_ctx_holder* holder, uint32_t size_bin)
{
    spu_context* ctx = &holder->ctx;
    const size_t ls_offset = offsetof(spu_context, ls_store);
    holder->busy = 1;
    memset(ctx, 0, ls_offset);
    memset((uint8_t*)ctx + ls_offset + SPU_LS_SIZE, 0, sizeof(*ctx) - ls_offset - SPU_LS_SIZE);
    ctx->ls     = ctx->ls_store;
    ctx->spu_id = 0;
    ctx->status = SPU_STATUS_STOPPED;
    const int how = job_clear_how();
    holder->cleared = how;
    if (how == JOB_CLEAR_ZERO && holder->dirty_end > size_bin)
        memset(ctx->ls_store + size_bin, 0, holder->dirty_end - size_bin);
    if (how == JOB_CLEAR_POISON && size_bin < JOB_LS_TOP_BLOCK)
        memset(ctx->ls_store + size_bin, 0xA5, JOB_LS_TOP_BLOCK - size_bin);
    if (how != JOB_CLEAR_ZERO || holder->dirty_end < SPU_LS_SIZE)
        memset(ctx->ls_store + JOB_LS_TOP_BLOCK, 0, SPU_LS_SIZE - JOB_LS_TOP_BLOCK);
}

/* The job is over; staged_end is where its declared regions ended. Record
 * what the next job has to clear. */
static void job_ctx_done(job_ctx_holder* holder, int image_id, uint32_t staged_end)
{
    const unsigned slot = (unsigned)image_id & 255u;
    uint32_t dirty_end = (staged_end > JOB_LS_TOP_BLOCK) ? SPU_LS_SIZE : staged_end;
    if (holder->cleared != JOB_CLEAR_ZERO) {
        dirty_end = SPU_LS_SIZE;   /* mnc: old bytes everywhere, should the next job want zeros after all */
    } else if (__atomic_load_n(&s_job_ls_wild[slot], __ATOMIC_RELAXED)) {
        dirty_end = SPU_LS_SIZE;
    } else if (dirty_end < JOB_LS_TOP_BLOCK) {
        const unsigned run = __atomic_fetch_add(&s_job_ls_checks[slot], 1u, __ATOMIC_RELAXED);
        if (run < 512u || (run & 63u) == 0) {
            const uint8_t* ls = holder->ctx.ls_store;
            uint32_t at = (dirty_end + 7u) & ~7u;
            for (; at < JOB_LS_TOP_BLOCK; at += 8) {
                uint64_t word;
                memcpy(&word, ls + at, sizeof(word));
                if (word) break;
            }
            if (at < JOB_LS_TOP_BLOCK) {
                __atomic_store_n(&s_job_ls_wild[slot], 1, __ATOMIC_RELAXED);
                fprintf(stderr, "[spurs-job] image %d wrote LS 0x%05X, past its regions (end 0x%05X): "
                                "full clear for this image from now on\n", image_id, at, staged_end);
                dirty_end = SPU_LS_SIZE;
            }
        }
    }
    holder->dirty_end = dirty_end;
    holder->busy = 0;
}
#endif


#ifndef _WIN32
/* mnc: SPU_JOBSPLIT=1 (diagnostic): for each job image, how much of a run comes before
 * its first GETLLAR and how much after. The part before is what could run beside another
 * job of the same SPU (see g_spu_first_llar_hook in spu_channels.c). Printed every two
 * seconds for the images that ran. */
extern SPURS_JOB_TLS void (*g_spu_first_llar_hook)(void* arg);
extern SPURS_JOB_TLS void* g_spu_first_llar_arg;
static SPURS_JOB_TLS long long t_job_split_llar_ns;   /* when this run's first GETLLAR came, 0 = none */
static long long s_job_split_before_ns[64], s_job_split_after_ns[64];   /* atomic, by image id */
static long long s_job_split_runs[64], s_job_split_claims[64];
static long long s_job_split_printed_ns;

static int job_split_on(void)
{
    static int s_on = -1;
    if (s_on < 0) { const char* e = ps3_env_once("SPU_JOBSPLIT"); s_on = (e && atoi(e) > 0) ? 1 : 0; }
    return s_on;
}

static long long job_split_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

static void job_split_first_llar(void* arg)
{
    (void)arg;
    t_job_split_llar_ns = job_split_now_ns();
}

/* Book one run, and print the window when it is two seconds old. */
static void job_split_account(int image_id, long long start_ns, long long end_ns)
{
    const unsigned k = (unsigned)image_id & 63u;
    const long long llar_ns = t_job_split_llar_ns;
    __atomic_fetch_add(&s_job_split_runs[k], 1, __ATOMIC_RELAXED);
    if (llar_ns) {
        __atomic_fetch_add(&s_job_split_claims[k], 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&s_job_split_before_ns[k], llar_ns - start_ns, __ATOMIC_RELAXED);
        __atomic_fetch_add(&s_job_split_after_ns[k], end_ns - llar_ns, __ATOMIC_RELAXED);
    } else {
        __atomic_fetch_add(&s_job_split_before_ns[k], end_ns - start_ns, __ATOMIC_RELAXED);
    }
    long long printed_ns = __atomic_load_n(&s_job_split_printed_ns, __ATOMIC_RELAXED);
    if (end_ns - printed_ns < 2000000000ll) return;
    if (!__atomic_compare_exchange_n(&s_job_split_printed_ns, &printed_ns, end_ns, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    for (unsigned i = 0; i < 64; i++) {
        const long long runs   = __atomic_exchange_n(&s_job_split_runs[i], 0, __ATOMIC_RELAXED);
        const long long claims = __atomic_exchange_n(&s_job_split_claims[i], 0, __ATOMIC_RELAXED);
        const long long before = __atomic_exchange_n(&s_job_split_before_ns[i], 0, __ATOMIC_RELAXED);
        const long long after  = __atomic_exchange_n(&s_job_split_after_ns[i], 0, __ATOMIC_RELAXED);
        if (runs < 100 || before + after <= 0) continue;
        fprintf(stderr, "[jobsplit] image=%u runs=%lld with_getllar=%lld before=%.1f us after=%.1f us after_share=%.0f%%\n",
                i, runs, claims, (double)before / 1e3 / (double)runs,
                claims ? (double)after / 1e3 / (double)claims : 0.0,
                100.0 * (double)after / (double)(before + after));
    }
}
#endif

#define JOB_DECREMENTER_START 0x7FFFFFFFu   /* mnc: what a job's first read of the decrementer gives, see below */

/* mnc: in-run comparison SPURS_AB=jobend (libs/spurs/cellSpurs.c): nonzero = give everything back after each job */
volatile int g_spu_job_end_full;

int spu_run_spurs_job(spu_lifted_entry_fn entry, int image_id,
                      uint32_t job_ea, uint32_t job_desc_size)
{
    if (!entry || !job_ea) return -1;

    /* ---- descriptor ---------------------------------------------------- */
    uint32_t ea_bin   = (uint32_t)(g64(job_ea + JH_EA_BINARY) & ~1ull);
    uint32_t size_bin = (uint32_t)g16(job_ea + JH_SIZE_BINARY) << 4;
    uint32_t n_dma    = (uint32_t)g16(job_ea + JH_SIZE_DMA_LIST) / 8u;
    uint32_t use_io   = g32(job_ea + JH_USE_INOUT_BUFFER);
    uint32_t size_io  = g32(job_ea + JH_SIZE_IN_OR_INOUT);
    uint32_t size_out = g32(job_ea + JH_SIZE_OUT);
    uint32_t size_stk = (uint32_t)g16(job_ea + JH_SIZE_STACK) << 4;
    uint32_t size_scr = (uint32_t)g16(job_ea + JH_SIZE_SCRATCH) << 4;
    uint32_t n_cache  = g32(job_ea + JH_SIZE_CACHE_DMA_LIST) / 8u;

    if (n_cache > 4) n_cache = 4;                    /* jm2 caps at 4 */
    if (!size_stk) size_stk = JOB_STACK_DEFAULT;
    if (!size_bin || size_bin > SPU_LS_SIZE) {
        fprintf(stderr, "[spurs-job] job 0x%08X: bad sizeBinary=%u -- not run\n",
                job_ea, size_bin);
        return -1;
    }

    /* mnc: stage the job straight into the context's own local store. This
     * used to calloc a 256 KB scratch store, build the job there, zero a fresh
     * context (another 256 KB) and copy the scratch store over it: three full
     * local-store passes per job, on top of the run itself. Midnight Club runs
     * its 0x91DB job about 12,000 times a second, so that was gigabytes a
     * second of memset/memcpy on the chain thread the render job waits for.
     * The job still enters with the same bytes: zero everywhere except what
     * is staged below. */
    spu_context stack_ctx;
    spu_context* ctx = &stack_ctx;
#ifndef _WIN32
    /* mnc: unless SPURS_JOB_LAZY_LS=0, the job runs in this thread's kept context,
     * cleared only where the job before it could have written (see
     * job_ctx_holder). A nested run, or a failed allocation, falls back to the
     * stack context and its full clear. */
    job_ctx_holder* holder = job_lazy_ls_on() ? job_ctx_take() : NULL;
    if (holder) {
        ctx = &holder->ctx;
        job_ctx_reset(holder, size_bin);
    } else {
        spu_context_init(ctx, 0);
    }
#else
    spu_context_init(ctx, 0);
#endif
    uint8_t* ls = ctx->ls;

    /* ---- binary at LS 0 (PIC, so delta 0 keeps the lifted addresses) ---- */
    uint32_t bin_kept = 0;   /* mnc: bytes of it that are still there from this thread's last job, see job_bin_keep */
#ifndef _WIN32
    if (holder) holder->bin_kept = bin_kept = job_bin_keep(holder, image_id, ea_bin, size_bin);
    memcpy(ls, vm_base + ea_bin, bin_kept < JOB_BIN_KERNEL ? bin_kept : JOB_BIN_KERNEL);
#endif
    memcpy(ls + bin_kept, vm_base + ea_bin + bin_kept, size_bin - bin_kept);

    /* ---- regions, following _cellSpursCheckJob's own arithmetic --------- */
    uint32_t p         = ALIGN1024(size_bin);
    /* Same rule as the scratch pointer: these are REGION BASES and stay valid
     * when the region is empty. NULL invites the job to dereference 0 -- and
     * since the job binary loads at LS 0, reading through a null base returns
     * the job's OWN INSTRUCTION WORDS. That is exactly what Tokyo Jungle's
     * wedged jobs were doing: each spun DMAing to the word at offset 0x64 of
     * its own image, which is why the addresses were misaligned and looked
     * like floats -- they were opcodes. */
    uint32_t io_ls     = p;                p += ALIGN1024(size_io);
    /* mnc: jm2 hands an in-out job with sizeOut == 0 a NULL oBuffer, and job startup code keys
     * "write the ioBuffer back in place" on that NULL. Midnight Club LA's 0x6EA2 job read its
     * user data one u64 off with a non-NULL oBuffer, DMAed to LS 0 and never set its completion
     * flag. Kept narrow (in-out and no output only) so other titles' empty regions keep a base. */
    uint32_t out_ls    = (use_io && !size_out) ? 0u : p;
    p += ALIGN1024(size_out);
    uint32_t ss_size   = ALIGN1024(size_scr + size_stk);
    /* The scratch pointer is the BASE OF THE SCRATCH+STACK BLOCK, and it is
     * valid even when sizeScratch is 0 -- a zero-length buffer still has an
     * address. Handing the job a NULL here meant it dereferenced 0 and read
     * ITS OWN CODE as data: every wedged job in Tokyo Jungle was loading a
     * word from LS 0x64 and using that SPU instruction word as a DMA address,
     * which is why the addresses looked like misaligned floats. */
    uint32_t s_ls      = p;
    uint32_t stack_top = p + ss_size;
    p += ss_size;

    /* ---- cache-hinted read-only inputs ---------------------------------- */
    uint32_t dma_base   = job_ea + JH_SIZE;          /* input list ... */
    uint32_t cache_base = dma_base + n_dma * 8u;     /* ... then cache list */
    uint32_t cache_ls[4] = { 0, 0, 0, 0 };
    for (uint32_t i = 0; i < n_cache; i++) {
        uint64_t e   = g64(cache_base + i * 8u);
        uint32_t sz  = (uint32_t)(e >> 32);
        uint32_t eal = (uint32_t)e;
        if (!sz || !eal) continue;
        if (p + sz > SPU_LS_SIZE) break;
        cache_ls[i] = p;
        memcpy(ls + p, vm_base + eal, sz);
        p += ALIGN1024(sz);
    }

    /* mnc: MNC_JOB_DUMP=<image id>:<count> (diagnostic): print the descriptor's
     * DMA and cache lists, with the first 64 bytes of every input, for the
     * first <count> runs of that image -- to read the inputs of Midnight Club
     * LA's Edge geometry job (0x91DB), which culls every draw. */
    {
        static int dump_image = -2;
        static int dump_left;
        if (dump_image == -2) {
            const char* e = ps3_env_once("MNC_JOB_DUMP");
            const char* colon = e ? strchr(e, ':') : NULL;
            dump_left = colon ? atoi(colon + 1) : 0;
            dump_image = e ? atoi(e) : -1;
        }
        /* MNC_JOB_DUMP_GATE=<file>: hold the dump until that file exists. */
        static unsigned dump_polls;
        static int dump_gate_open = -1;
        if (dump_image == image_id && dump_gate_open != 1 &&
            (__atomic_fetch_add(&dump_polls, 1u, __ATOMIC_RELAXED) & 255u) == 0) {
            const char* gate_path = ps3_env_once("MNC_JOB_DUMP_GATE");
            FILE* gate_file = gate_path ? fopen(gate_path, "rb") : NULL;
            dump_gate_open = (!gate_path || gate_file) ? 1 : 0;
            if (gate_file) fclose(gate_file);
        }
        if (dump_image == image_id && dump_gate_open == 1 && __atomic_sub_fetch(&dump_left, 1, __ATOMIC_RELAXED) >= 0) {
            fprintf(stderr, "[jobdump] job 0x%08X img=%d n_dma=%u n_cache=%u io=%u out=%u scr=%u stk=%u\n",
                    job_ea, image_id, n_dma, n_cache, size_io, size_out, size_scr, size_stk);
            for (uint32_t list = 0; list < 2; list++) {
                const uint32_t count = list ? n_cache : n_dma;
                const uint32_t base = list ? cache_base : dma_base;
                for (uint32_t i = 0; i < count; i++) {
                    const uint64_t entry = g64(base + i * 8u);
                    const uint32_t entry_size = list ? (uint32_t)(entry >> 32) : (uint32_t)((entry >> 32) & 0x7FFFu);
                    const uint32_t entry_ea = (uint32_t)entry;
                    fprintf(stderr, "[jobdump]  %s[%u] ea=0x%08X size=%u:", list ? "cache" : "dma", i, entry_ea, entry_size);
                    for (uint32_t k = 0; k < 128u && k < entry_size && entry_ea; k += 4u)
                        fprintf(stderr, " %08X", ((uint32_t)vm_base[entry_ea + k] << 24) | ((uint32_t)vm_base[entry_ea + k + 1] << 16) |
                                                 ((uint32_t)vm_base[entry_ea + k + 2] << 8) | vm_base[entry_ea + k + 3]);
                    fprintf(stderr, "\n");
                }
            }
            fprintf(stderr, "[jobdump]  desc:");
            for (uint32_t k = 0; k < 0x80u; k += 4u) fprintf(stderr, " %08X", g32(job_ea + k));
            fprintf(stderr, "\n");
        }
    }

    /* ---- input DMA list -> ioBuffer, each entry 16-byte aligned ---------- */
    uint32_t io_cur = io_ls, io_used = 0;
    for (uint32_t i = 0; i < n_dma; i++) {
        uint64_t e   = g64(dma_base + i * 8u);
        uint32_t sz  = (uint32_t)((e >> 32) & 0x7FFFu);
        uint32_t eal = (uint32_t)e;
        if (!sz || !eal) continue;
        if (!io_ls || io_cur + sz > SPU_LS_SIZE) break;
        memcpy(ls + io_cur, vm_base + eal, sz);
        io_cur  += (sz + 15u) & ~15u;
        io_used += (sz + 15u) & ~15u;
    }

    /* ---- context + descriptor, parked above the job's memory region ------
     * jm2 keeps these in its own bss (outside job memory); we load the job at
     * LS 0, so the top of LS is the equivalent free space. */
    uint32_t desc_ls = SPU_LS_SIZE - 0x400;     /* descriptors are <= 1024 B */
    uint32_t ctx_ls  = desc_ls - 0x40;          /* CellSpursJobContext2, 48 B */
    uint32_t dsz     = job_desc_size ? job_desc_size : 256u;
    if (dsz > 0x400) dsz = 0x400;
    if (p > ctx_ls)
        fprintf(stderr, "[spurs-job] job 0x%08X: WARNING regions reach 0x%X, "
                        "past the context at 0x%X\n", job_ea, p, ctx_ls);
    memcpy(ls + desc_ls, vm_base + job_ea, dsz);

    ls32(ls, ctx_ls + JC_IO_BUFFER, io_ls);
    for (int i = 0; i < 4; i++)
        ls32(ls, ctx_ls + JC_CACHE_BUFFER + (uint32_t)i * 4u, cache_ls[i]);
    /* sizeJobDescriptor:4 is the first bitfield of a big-endian u32, so it
     * occupies the TOP 4 bits. 0 means 64 bytes, otherwise n*128. */
    /* The low 28 bits are not padding to a "JOBCRT Ver13" crt (WWS/Edge jobs,
     * Twisted Metal's JobQueue jobs): jm2 parks an LS pointer to its kernel
     * block there, and the crt returns 0x80410A11 and STOPs before main when
     * it is 0 -- so the job never runs and never clears its completion
     * counter. Hand it the free 16 bytes after the context (zeroed); the crt
     * only stashes the pointer and clears the field again. */
    uint32_t jm_iface = memcmp(ls + 0x30, "JOBCRT Ver13", 12) == 0 ? ctx_ls + 0x30 : 0;
    /* The same crt also reads the SPURS kernel context with ABSOLUTE loads
     * (lqa): spuNum at 0x1C8 (cellSpursGetCurrentSpuId), the trace buffer at
     * 0x210, a trace-enable byte at 0x175. On hardware the kernel owns
     * 0x100-0x2FF; here the job is loaded at 0, so those reads returned the
     * job's own instruction words and it indexed per-SPU tables with an opcode
     * and halted. The lifted code never reads those bytes as data, so overlay
     * the kernel's view: SPU 0, our DMA tag, tracing off. */
    if (jm_iface) {
        memset(ls + 0x170, 0, 0x10);
        memset(ls + 0x1C0, 0, 0x10);
        ls32(ls, 0x1C8, g_spurs_job_spu_num);
        ls32(ls, 0x1CC, JOB_DMA_TAG);
        memset(ls + 0x210, 0, 0x10);
    }
    /* mnc: other jobs read the same kernel context: the CellSpurs EA at LS 0x1C0
     * (be u64). Give them the chain's instance there, so a job that kicks a chain
     * from the SPU atomically updates the real CellSpurs line instead of an
     * address made of its own instruction words (that GETLLAR/PUTLLC never
     * succeeds). Data only -- the lifted code never executes from LS. */
    if (!jm_iface && spurs_job_reads_kernel_ctx(image_id, ls, size_bin)) {
        if (g_spurs_job_spurs_ea) {
            ls32(ls, 0x1C0, 0);
            ls32(ls, 0x1C4, g_spurs_job_spurs_ea);
        }
        /* mnc: and the spuNum / DMA tag words at 0x1C8 / 0x1CC, as the kernel
         * holds them on hardware. Midnight Club LA's Edge geometry job (0x91DB)
         * picks its per-SPU output ring by spuNum (ring info line = base + 0x80
         * + spuNum * 0x80, GETLLAR at SPU 0x3950). Left as the job's own
         * instruction word (0x7C000ED0) the line it read was all zero, every
         * ring allocation failed, and every command-buffer hole the job owns
         * was filled with NOPs: no world, car body or shadow casters drawn. */
        ls32(ls, 0x1C8, g_spurs_job_spu_num);
        ls32(ls, 0x1CC, JOB_DMA_TAG);
    }
    ls32(ls, ctx_ls + JC_SIZE_JOB_DESC,
         ((dsz == 64 ? 0u : (dsz / 128u) & 0xFu) << 28) | jm_iface);
    ls16(ls, ctx_ls + JC_NUM_IO_BUFFER,    (uint16_t)n_dma);
    ls16(ls, ctx_ls + JC_NUM_CACHE_BUFFER, (uint16_t)n_cache);
    ls32(ls, ctx_ls + JC_O_BUFFER, out_ls);
    ls32(ls, ctx_ls + JC_S_BUFFER, s_ls);
    ls32(ls, ctx_ls + JC_DMA_TAG,  JOB_DMA_TAG);
    ls32(ls, ctx_ls + JC_EA_JOB_DESCRIPTOR,     0);
    ls32(ls, ctx_ls + JC_EA_JOB_DESCRIPTOR + 4, job_ea);

    { static int _n = 0;
      if (PS3_LOG_FIRST(_n, 4))
          fprintf(stderr,
              "[spurs-job] job 0x%08X: bin 0x%08X+%u -> LS 0 | io=0x%05X(%u, %u dma, %u used)"
              " out=0x%05X(%u) scratch=0x%05X(%u) stack_top=0x%05X(%u) cache=%u"
              " ctx=0x%05X desc=0x%05X(%u)\n",
              job_ea, ea_bin, size_bin, io_ls, size_io, n_dma, io_used,
              out_ls, size_out, s_ls, size_scr, stack_top, size_stk, n_cache,
              ctx_ls, desc_ls, dsz); }

    /* SPURS_JOB_DESCDUMP=1: hexdump the guest job descriptor. The SPU derives
     * its DMA and atomic EAs from these words, so when a job spins on a
     * lock-line address that is not backed, this is what to read first. */
    { static int _d = 0;
      if (ps3_env_once("SPURS_JOB_DESCDUMP") && PS3_LOG_FIRST(_d, 4)) {
          fprintf(stderr, "[spurs-job] desc @0x%08X (%u bytes):", job_ea, dsz);
          for (uint32_t o = 0; o < dsz && o < 128; o += 4) {
              if ((o & 31) == 0) fprintf(stderr, "\n    +%02X:", o);
              fprintf(stderr, " %08X", g32(job_ea + o));
          }
          fprintf(stderr, "\n");
          /* SPURS_JOB_DESCDUMP=2: follow plausible guest EAs in the job user
           * data (past JH_SIZE) and dump what they point at. The job reads its
           * parameters from there, so a wild DMA/atomic address usually
           * originates in one of these blocks. */
          if (atoi(ps3_env_once("SPURS_JOB_DESCDUMP")) >= 2) {
              for (uint32_t o = JH_SIZE; o < dsz && o < 128; o += 4) {
                  uint32_t v = g32(job_ea + o);
                  if (v < 0x10000u || v >= 0xD0000000u) continue;
                  fprintf(stderr, "[spurs-job]   user+0x%02X -> 0x%08X:", o, v);
                  for (uint32_t q = 0; q < 8; q++)
                      fprintf(stderr, " %08X", g32(v + q * 4));
                  fprintf(stderr, "\n");
              }
          }
      } }

    /* LBP job protocol probe (SPURS_JOB_DUMP): the game's one shared job binary
     * ("JOBCRT Ver13" crt + main @0x1570) reads a be u64 EA out of the
     * descriptor's USER DATA at +0x30, GETs a 128-byte command block from it,
     * then jump-tables on the command TYPE (word1 of the block, cases 0..5).
     * The header's input-DMA-list/io fields are legitimately zero for it. Dump
     * the user data + that command block so the bail path is attributable. */
    uint32_t dump_cmd = 0;
    if (ps3_env_once("SPURS_JOB_DUMP")) {
        uint64_t ud  = g64(job_ea + JH_SIZE);        /* desc+0x30 */
        uint32_t cmd = (uint32_t)ud;                 /* low word = EA */
        fprintf(stderr, "[spurs-job] job 0x%08X userdata: %016llX %016llX %016llX %016llX\n",
                job_ea, (unsigned long long)ud,
                (unsigned long long)g64(job_ea + JH_SIZE + 8),
                (unsigned long long)g64(job_ea + JH_SIZE + 16),
                (unsigned long long)g64(job_ea + JH_SIZE + 24));
        if (cmd && cmd < 0x50000000u) {
            dump_cmd = cmd;
            fprintf(stderr, "[spurs-job]   cmdblock @0x%08X:", cmd);
            for (int o = 0; o < 64; o += 4) {
                if ((o & 15) == 0) fprintf(stderr, "\n      +%02X:", o);
                fprintf(stderr, " %08X", g32(cmd + o));
            }
            fprintf(stderr, "\n");
            /* cmdblock+0x1C points at a 2048-byte WORK-ITEM table the type-0/1
             * handler GETs (pc=0x1A78) before entering its per-item worker with
             * count = cmdblock+0x24. Dump its head: all-zero means the game
             * never filled the items (upstream/ordering); real entries mean the
             * SPU worker mishandles them. */
            uint32_t tbl = g32(cmd + 0x1C);
            if (tbl && tbl < 0x50000000u) {
                fprintf(stderr, "[spurs-job]   worktable @0x%08X (n=%u):", tbl, g32(cmd + 0x24));
                for (int o = 0; o < 96; o += 4) {
                    if ((o & 15) == 0) fprintf(stderr, "\n      +%02X:", o);
                    fprintf(stderr, " %08X", g32(tbl + o));
                }
                fprintf(stderr, "\n");
            }
        }
        fflush(stderr);
    }

    /* ---- enter the job -------------------------------------------------- */
    ctx->image_id = image_id;   /* mnc: ctx and its LS were set up and staged above */
    /* mnc: the decrementer runs from job to job on an SPU, so a job finds some number in it. A context that never wrote
     * its own begins at 0 with the first read and counts down from there: that read gives 0 or, a tick later, 0xFFFFFFFF.
     * The jobs of Midnight Club LA's task manager end by writing one word made of the SPU's number, ~end >> 2 and
     * ~start >> 1, and "not 0" in it means done. On SPU 0 every fourth of them had 0 in the start's place, so only the
     * end's told that it was done, and that is 0 for the clock's first 4 ticks. With a clock held there as a test, the
     * main thread waits for a job that is done, for good, as it was seen to on a Steam Deck.
     * mnc: guess, that the clock of the Deck stood still that long by itself; the shortest of these jobs take 70 ticks.
     * From here the count takes 27 s to 0. */
    ctx->decrementer = JOB_DECREMENTER_START;
    /* SPU stack grows down. A function saves its link register in its
     * caller's frame, at 16($sp), so the entry's first store lands 16 bytes
     * above $sp. The cache buffers start right at stack_top: with $sp at
     * stack_top - 16 that save overwrote the first quadword of
     * cacheBuffer[0] (Twisted Metal's Edge jobs read their viewport there and
     * got width = height = 0). Leave the caller's 32-byte frame inside the
     * stack. */
    uint32_t sp = (stack_top - 32u) & ~15u;
    uint32_t stk_base = s_ls + size_scr;
    ctx->gpr[1]._u32[0] = sp;
    /* SPU ABI: word 1 of $sp holds available stack bytes for -mstack-check
     * guards (ai $sp,$sp,-N; xswd $t,$sp; heqi $t,-1). Leaving it 0 causes
     * jobs compiled with stack checks to HALT-ASSERT on their first frame. */
    ctx->gpr[1]._u32[1] = (sp > stk_base) ? (sp - stk_base) : 0u;
    /* Link register: where the job returns when it is done. The job manager
     * would pass an address inside itself; 0 makes the job re-enter its own
     * entry at LS 0 and run a bogus second lap. */
    ctx->gpr[0]._u32[0] = 0x3FF00u;                   /* SPU_JOB_RETURN_LS */
    ctx->gpr[3]._u32[0] = ctx_ls;                     /* CellSpursJobContext2* */
    ctx->gpr[4]._u32[0] = desc_ls;                    /* CellSpursJob256*      */

    { static int _n = 0;
      if (PS3_LOG_FIRST(_n, 4))
          fprintf(stderr, "[spurs-job] ENTER r3=%08X r4=%08X r1=%08X entry-fn image=%d\n",
                  ctx->gpr[3]._u32[0], ctx->gpr[4]._u32[0], ctx->gpr[1]._u32[0],
                  image_id); }
    /* NOTE: after its work the job's runtime jumps to LS 0 ("return to the
     * jm2 kernel" -- real layout has the kernel at 0, jobs above; we load the
     * job at 0). That second lap re-enters the job's crt with dead registers
     * and trips its parameter guard, which HALTS -- ending the run. So the
     * HALT-ASSERT heqi 0x1650 seen once per jm2 job is NORMAL COMPLETION
     * noise, not a failure: the job's real work finished before the jump. */
    /* mnc: SPURS_JOB_DONECHK=<img>:<hexoff> -- debug for jobs that return
     * without writing their completion word (Midnight Club's 0x7D4D job leaves
     * desc+0xF8 at 0 now and then and the render thread waits on it forever).
     * Logs every MFC command of the run; dumps them when the u64 at
     * job_ea+off is still 0 after the job returned. */
    static int s_dc_img = -2; static uint32_t s_dc_off;
    if (s_dc_img == -2) { const char* e = ps3_env_once("SPURS_JOB_DONECHK"); int im = -1;
        if (e) { im = atoi(e); const char* c = strchr(e, ':'); s_dc_off = c ? (uint32_t)strtoul(c + 1, 0, 16) : 0xF8; }
        s_dc_img = im; }
    int dc_on = (s_dc_img == image_id);
    extern SPU_THREAD_LOCAL int g_spu_cmdlog_on;
    extern void spu_cmdlog_reset(void);
    extern unsigned spu_cmdlog_count(void);
    extern void spu_cmdlog_dump(FILE*, unsigned);
    /* mnc: the job runs in the staged store itself now, so keep the staged
     * descriptor for the DONECHK dump (it prints the descriptor "as staged"). */
    uint8_t dc_desc[0x100];
    if (dc_on) { memcpy(dc_desc, ls + desc_ls, sizeof(dc_desc)); spu_cmdlog_reset(); g_spu_cmdlog_on = 1; }
#ifndef _WIN32
    /* mnc: SPU_JOBSPLIT, see job_split_account. A caller that armed the hook keeps it. */
    const int split_on = job_split_on() && !g_spu_first_llar_hook;
    long long split_start_ns = 0;
    if (split_on) {
        t_job_split_llar_ns = 0;
        g_spu_first_llar_arg = NULL;
        g_spu_first_llar_hook = job_split_first_llar;
        split_start_ns = job_split_now_ns();
    }
#endif
    if (mnc_job_interp_wanted(image_id)) {   /* mnc: diagnostic, see above */
        static int logged;
        if (!__atomic_exchange_n(&logged, 1, __ATOMIC_RELAXED))
            fprintf(stderr, "[spurs-job] img=%d: running through the interpreter (MNC_SPU_JOB_INTERP)\n", image_id);
        struct timespec interp_t0, interp_t1;
        clock_gettime(CLOCK_MONOTONIC, &interp_t0);
        ctx->image_id = -1;
        spu_run_with_halt(mnc_job_interp_entry, ctx);
        ctx->image_id = image_id;
        clock_gettime(CLOCK_MONOTONIC, &interp_t1);
        { static unsigned n_timed;
          if (__atomic_fetch_add(&n_timed, 1u, __ATOMIC_RELAXED) < 40u)
              fprintf(stderr, "[spurs-job] img=%d interpreted run: %.1f ms, stop=0x%X pc=0x%05X\n", image_id,
                      (double)(interp_t1.tv_sec - interp_t0.tv_sec) * 1e3 + (double)(interp_t1.tv_nsec - interp_t0.tv_nsec) / 1e6,
                      ctx->stop_code, ctx->pc); }
    } else
        spu_run_with_halt(entry, ctx);
#ifndef _WIN32
    if (split_on) {
        g_spu_first_llar_hook = NULL;
        job_split_account(image_id, split_start_ns, job_split_now_ns());
    }
#endif
    g_spurs_job_exit_stop = ctx->stop_code;   /* mnc */
    g_spurs_job_exit_pc = ctx->pc;
    g_spurs_job_exit_dma[0] = ctx->mfc_eal;
    g_spurs_job_exit_dma[1] = ctx->mfc_lsa;
    g_spurs_job_exit_dma[2] = ctx->mfc_size;
    memcpy(&g_spurs_job_exit_dma_data, ctx->ls + (ctx->mfc_lsa & SPU_LS_MASK & ~7u), sizeof(g_spurs_job_exit_dma_data));
    /* mnc: let the job-chain code see guards this job released (see above). */
    if (g_spurs_job_after_hook) g_spurs_job_after_hook();
    if (dc_on) {
        static unsigned long long s_runs, s_fails;
        g_spu_cmdlog_on = 0;
        __atomic_add_fetch(&s_runs, 1, __ATOMIC_RELAXED);
        if (g64(job_ea + s_dc_off) == 0) {
            unsigned long long nf = __atomic_add_fetch(&s_fails, 1, __ATOMIC_RELAXED);
            if (nf <= 16) {
                fprintf(stderr, "[donechk] job 0x%08X img=%d NO COMPLETION (+0x%X==0) run#%llu fail#%llu "
                        "status=0x%X stop=0x%X pc=0x%05X r0=0x%05X r1=0x%05X r3=%08X ncmd=%u\n",
                        job_ea, image_id, s_dc_off, s_runs, nf, ctx->status, ctx->stop_code, ctx->pc,
                        ctx->gpr[0]._u32[0], ctx->gpr[1]._u32[0], ctx->gpr[3]._u32[0], spu_cmdlog_count());
                fprintf(stderr, "[donechk]   desc:");
                for (uint32_t o = 0; o < 0x100; o += 4) {
                    if ((o & 31) == 0) fprintf(stderr, "\n    +%02X:", o);
                    fprintf(stderr, " %08X", g32(job_ea + o));
                }
                fprintf(stderr, "\n[donechk]   desc as staged in LS:");
                for (uint32_t o = 0; o < 0x100; o += 4) {
                    if ((o & 31) == 0) fprintf(stderr, "\n    +%02X:", o);
                    const uint8_t* q = dc_desc + o;   /* mnc: staged copy */
                    fprintf(stderr, " %02X%02X%02X%02X", q[0], q[1], q[2], q[3]);
                }
                fprintf(stderr, "\n");
                spu_cmdlog_dump(stderr, 512);
                fflush(stderr);
            }
        } else {
            static int s_okdump = 0;
            if (s_okdump < 2 && s_runs > 1000) { s_okdump++;
                fprintf(stderr, "[donechk] job 0x%08X img=%d OK run#%llu ncmd=%u +0x%X=%016llX\n",
                        job_ea, image_id, s_runs, spu_cmdlog_count(), s_dc_off,
                        (unsigned long long)g64(job_ea + s_dc_off));
                spu_cmdlog_dump(stderr, 512);
                fflush(stderr); }
        }
    }

    /* Capture the job's outbound mailbox. These are LS POINTERS TO STRINGS for
     * the SPU printf service, NOT query results -- value 0x83C0 from the sound
     * job points at " compressor, 1/n..." inside its own image. An earlier
     * comment here claimed they carried the title's bus counts; they do not,
     * and feeding them into the completion event turned 0x40000000 into a 1 GB
     * allocation request. Kept because the printf service needs them. */
    /* mnc: only a job that posted an outbound mailbox has anything for the
     * printf service to read, so only that job's store is kept. Copying all
     * 256 KB after every job cost as much as the copies above. */
    const int posted_mbox = spu_channel_has_data(&ctx->ch_out_mbox) ||
                            spu_channel_has_data(&ctx->ch_out_intr_mbox);
    if (posted_mbox)
        memcpy(s_job_ls, ctx->ls, SPU_LS_SIZE);   /* keep the store readable */
    /* TEMP SPURS_JOB_LSWORD=<img>:<lsa>: after a job of that image, print the
     * LS word at lsa and every other LS offset holding the same value. */
    { static int img = -2; static uint32_t lsa; static int n = 0;
      if (img == -2) { const char* e = ps3_env_once("SPURS_JOB_LSWORD"); img = -1;
          if (e) { img = atoi(e); const char* c = strchr(e, ':'); lsa = c ? (uint32_t)strtoul(c + 1, 0, 16) : 0; } }
      if (img == image_id && n++ < 3) {
          const uint8_t* q = ctx->ls + (lsa & 0x3FFFC);
          uint32_t v = ((uint32_t)q[0] << 24) | ((uint32_t)q[1] << 16) | ((uint32_t)q[2] << 8) | q[3];
          fprintf(stderr, "[lsword] img=%d job=0x%08X LS[0x%05X]=0x%08X io=0x%05X also at:", image_id, job_ea, lsa, v, io_ls);
          for (uint32_t o = 0; o + 4 <= SPU_LS_SIZE; o += 4) {
              const uint8_t* p = ctx->ls + o;
              if (o != (lsa & 0x3FFFC) && ((uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]) == v)
                  fprintf(stderr, " 0x%05X", o);
          }
          fprintf(stderr, "\n");
      } }
    if (posted_mbox) s_job_ls_valid = 1;   /* mnc: see the copy above */

    g_spurs_job_mbox      = spu_channel_has_data(&ctx->ch_out_mbox)
                          ? ctx->ch_out_mbox.value : 0;
    g_spurs_job_mbox_intr = spu_channel_has_data(&ctx->ch_out_intr_mbox)
                          ? ctx->ch_out_intr_mbox.value : 0;
    g_spurs_job_mbox_valid = g_spurs_job_mbox || g_spurs_job_mbox_intr;
    { uint32_t _cb = g32(job_ea + 0x4C);
      g_spurs_job_cmd = _cb ? (g32(_cb) >> 16) : 0; }
    { static int s_t = -1; if (s_t < 0) s_t = ps3_env_once("SPURS_JOB_MBOX") ? 1 : 0;
      static int n = 0;
      if (s_t && PS3_LOG_FIRST(n, 16) && g_spurs_job_mbox_valid)
          fprintf(stderr, "[spurs-job] job 0x%08X posted mbox=0x%08X intr=0x%08X\n",
                  job_ea, g_spurs_job_mbox, g_spurs_job_mbox_intr); }

    if (ps3_env_once("SPURS_JOB_DUMP")) {
        fprintf(stderr, "[spurs-job] job 0x%08X exit: status=0x%X stop=0x%X pc=0x%05X\n",
                job_ea, ctx->status, ctx->stop_code, ctx->pc);
        /* Post-run view of the same command block: the game polls result/status
         * fields the job writes back -- a before/after diff shows whether the
         * handler delivered its completion or the PPU waits on stale state. */
        if (dump_cmd) {
            fprintf(stderr, "[spurs-job]   cmdblock @0x%08X AFTER:", dump_cmd);
            for (int o = 0; o < 64; o += 4) {
                if ((o & 15) == 0) fprintf(stderr, "\n      +%02X:", o);
                fprintf(stderr, " %08X", g32(dump_cmd + o));
            }
            fprintf(stderr, "\n");
        }
        fflush(stderr);
    }

#ifndef _WIN32
    if (holder && !g_spu_job_end_full) {
        /* mnc: no global lock at the end of a job that needs none. The kept context keeps its DMA engine, and
         * a job that has reserved nothing is in no list (coh_listed is this thread's own mark; job_ctx_reset
         * has cleared it). */
        spu_mfc_reset(ctx);
        if (ctx->coh_listed || ctx->coh_live_counted) spu_coh_unregister(ctx);
        job_bin_done(holder, image_id, ea_bin, size_bin);
        if (job_bin_keep_on()) job_bin_report(image_id, ea_bin, size_bin);
        job_ctx_done(holder, image_id, p);
        return 0;
    }
#endif
    spu_mfc_release(ctx);
    spu_coh_unregister(ctx);   /* stack local: out of the reserver set */
    /* mnc: a second spu_mfc_release stood here; the slot is already gone, and
     * each call takes the registry's writer lock. */
#ifndef _WIN32
    if (holder) { job_bin_done(holder, image_id, ea_bin, size_bin); job_ctx_done(holder, image_id, p); }
#endif
    /* mnc: ls is ctx->ls now (stack), nothing to free */
    return 0;
}
