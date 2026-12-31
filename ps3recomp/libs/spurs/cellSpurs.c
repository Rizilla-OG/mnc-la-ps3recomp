/*
 * ps3recomp - cellSpurs HLE implementation
 *
 * Provides the SPURS management API so games can call SPU task/workload
 * functions without crashing.  Full SPU execution requires recompiling
 * SPU programs; this layer provides the scheduling and management APIs.
 *
 * Tasks and workloads are tracked.  If a game provides PPU fallback
 * callbacks, those can be invoked through the task submission path.
 */

#include "cellSpurs.h"
#include "../../runtime/platform/win32_compat.h"
#include "../../runtime/ps3_log.h"
#include "spu_workload.h"   /* SPU image -> lifted-entry dispatch (runtime/spu) */
#include "spu_coherency.h"  /* spu_coh_watch: the request-line store wake */
#include "spurs_taskset.h"  /* REAL BE CellSpursTaskset layout builders (fork Option-B) */
#include "../../runtime/ppu/ppu_memory.h"   /* vm_base (guest mem) */
#include "ps3emu/ps3_hold.h"     /* mnc: SPURS_AB=slow */
#include "ps3emu/ps3_tprof.h"    /* PS3_TPROF: in-process samples of the SPU workers */
#include "ps3emu/ps3_frame_trace.h"   /* mnc */
#include <stdio.h>
#include <stdlib.h>   /* getenv -- an implicit decl returns int, truncating the pointer */
#include <string.h>
#include <stdint.h>
#include "ps3emu/log_first.h"
#include "ps3emu/nid.h"         /* ps3_compute_nid: context-handler registration */

/* Bridge the real (BE) taskset EA + selected taskId from CreateTask to the image-22
 * SPU dispatch (spu_workload.c), so spurs_pm_build_context can build the leaf's
 * SpursTasksetContext from the real taskset. Set right before dispatch_async (the PPU
 * create path is sequential here). Gated by YDKJ_REAL_TASKSET in the dispatch. */
uint32_t g_ydkj_real_taskset_ea = 0;
uint32_t g_ydkj_real_taskid     = 0;
uint32_t g_ydkj_real_spurs_ea   = 0;   /* real CellSpurs instance EA (for the taskset-policy handoff) */

/* Generic HLE adapter passes GUEST addresses; translate pointer args. CellSpurs
 * is treated opaquely by the game (passed back as a handle), so translating the
 * pointer is enough here. */
#define GUEST_PTR(p, T) ((T)((p) ? (void*)(vm_base + (uint32_t)(uintptr_t)(p)) : (void*)0))

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#include <sched.h>   /* mnc: sched_yield in jg_wait */
#ifdef __linux__
#include <sys/prctl.h>   /* mnc: spurs_queue_pop_pause */
#endif
#include <time.h>
#endif
#include "ps3emu/thread_name.h"

/* ---------------------------------------------------------------------------
 * Internal workload tracking
 * -----------------------------------------------------------------------*/

typedef struct {
    int         in_use;
    const void* pm;            /* policy-module image EA (guest) */
    u32         sizePm;
    u64         data;          /* workload data (e.g. joblist EA) */
    u32         spurs_ea;      /* owning CellSpurs instance EA */
    u8          priority[CELL_SPURS_MAX_SPU];
    u32         minContention;
    u32         maxContention;
    u32         readyCount;
    int         started;       /* its SPU program has been dispatched        */
} SpursWorkload;

typedef struct {
    int         in_use;
    u32         id;
    int         active;
    int         completed;
    s32         exitCode;
    void*       entryPoint;
    u64         argA;
} SpursTask;

/* Global workload table (per-SPURS instance in a real system, simplified).
 * A CellSpurs2 instance has 32 workloads, a CellSpurs one 16. */
#define SPURS_MAX_WID 32
static SpursWorkload s_workloads[SPURS_MAX_WID];
static SpursTask     s_tasks[CELL_SPURS_MAX_TASK];
static u32           s_next_task_id = 0;

/* ---------------------------------------------------------------------------
 * Event flag sync side table
 *
 * The CellSpursEventFlag itself is 128 bytes of GAME-owned guest memory in
 * the REAL big-endian kernel layout (see EF_* offsets below) — the SPU side
 * (lifted task-library code) reads/writes it with DMA + atomics, so the PPU
 * HLE must operate on the same guest bytes, never a host struct. This side
 * table (keyed by guest EA) only adds the host mutex + condvar used to block
 * and wake PPU waiters.
 * -----------------------------------------------------------------------*/
#define MAX_EVENT_FLAGS 64

typedef struct {
    uint32_t            ea;      /* guest EA of the 128-byte flag */
#ifdef _WIN32
    CRITICAL_SECTION    cs;
    CONDITION_VARIABLE  cv;
#else
    pthread_mutex_t     mtx;
    pthread_cond_t      cond;
#endif
    int                 initialized;
} EventFlagSync;

static EventFlagSync s_ef_sync[MAX_EVENT_FLAGS];

/* PPU threads inside cellSpursEventFlagWait. The SPU sets a flag with
 * GETLLAR/PUTLLC on the guest struct, which never touched the waiter's
 * condition variable, so every wait ran out its 2 ms poll: FMOD's mixer waits
 * on its SPU task once or twice per 5.3 ms audio block, fell behind, and
 * GH3's songs played ~60% silence (heard as static). */
static volatile long s_ef_ppu_waiters;
static void ef_line_committed(uint32_t line)
{
    if (!s_ef_ppu_waiters) return;
    for (int i = 0; i < MAX_EVENT_FLAGS; i++) {
        EventFlagSync* s = &s_ef_sync[i];
        if (!s->initialized || (s->ea & ~127u) != line) continue;
        /* Take the waiter's lock so the wake cannot fall between its check of
         * the flag and its sleep. Caller holds no lock-line lock. */
#ifdef _WIN32
        EnterCriticalSection(&s->cs); WakeAllConditionVariable(&s->cv); LeaveCriticalSection(&s->cs);
#else
        pthread_mutex_lock(&s->mtx); pthread_cond_broadcast(&s->cond); pthread_mutex_unlock(&s->mtx);
#endif
    }
}

static EventFlagSync* ef_sync_find(uint32_t ea)
{
    for (int i = 0; i < MAX_EVENT_FLAGS; i++) {
        if (s_ef_sync[i].initialized && s_ef_sync[i].ea == ea)
            return &s_ef_sync[i];
    }
    return NULL;
}

static void spurs_commit_hook(uint32_t line);
static void spurs_line_committed(uint32_t line);
/* libs/video/rsx_commands.c: an RSX semaphore release into main memory. */
extern void (*g_rsx_main_release_hook)(uint32_t line);
static EventFlagSync* ef_sync_alloc(uint32_t ea)
{
    for (int i = 0; i < MAX_EVENT_FLAGS; i++) {
        if (!s_ef_sync[i].initialized) {
            s_ef_sync[i].ea = ea;
            { extern void (*g_spu_line_commit_hook)(uint32_t);
              g_spu_line_commit_hook = spurs_commit_hook;
              g_rsx_main_release_hook = spurs_line_committed; }
#ifdef _WIN32
            InitializeCriticalSection(&s_ef_sync[i].cs);
            InitializeConditionVariable(&s_ef_sync[i].cv);
#else
            pthread_mutex_init(&s_ef_sync[i].mtx, NULL);
            pthread_cond_init(&s_ef_sync[i].cond, NULL);
#endif
            s_ef_sync[i].initialized = 1;
            return &s_ef_sync[i];
        }
    }
    return NULL;
}

/* Lenient lookup: a flag touched before we saw its Initialize (alternate init
 * paths, e.g. taskset2) still gets a sync slot instead of an error. */
static EventFlagSync* ef_sync_get(uint32_t ea)
{
    EventFlagSync* s = ef_sync_find(ea);
    if (!s) {
        s = ef_sync_alloc(ea);
        if (s)
            fprintf(stderr, "[cellSpurs] event flag 0x%08X used before Initialize "
                            "-- sync slot auto-allocated\n", ea);
    }
    return s;
}

static void ef_sync_free(EventFlagSync* sync)
{
    if (!sync) return;
#ifdef _WIN32
    DeleteCriticalSection(&sync->cs);
    /* CONDITION_VARIABLE has no destroy on Windows */
#else
    pthread_mutex_destroy(&sync->mtx);
    pthread_cond_destroy(&sync->cond);
#endif
    sync->ea = 0;
    sync->initialized = 0;
}

static inline void ef_lock(EventFlagSync* s)
{
#ifdef _WIN32
    EnterCriticalSection(&s->cs);
#else
    pthread_mutex_lock(&s->mtx);
#endif
}

static inline void ef_unlock(EventFlagSync* s)
{
#ifdef _WIN32
    LeaveCriticalSection(&s->cs);
#else
    pthread_mutex_unlock(&s->mtx);
#endif
}

/* Returns 1 if signaled, 0 if it timed out after `ms`. */
static inline int ef_wait_timed(EventFlagSync* s, unsigned ms)
{
#ifdef _WIN32
    return SleepConditionVariableCS(&s->cv, &s->cs, ms) ? 1 : 0;
#else
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000; ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    return pthread_cond_timedwait(&s->cond, &s->mtx, &ts) == 0 ? 1 : 0;
#endif
}

static inline void ef_broadcast(EventFlagSync* s)
{
#ifdef _WIN32
    WakeAllConditionVariable(&s->cv);
#else
    pthread_cond_broadcast(&s->cond);
#endif
}

/* ---------------------------------------------------------------------------
 * REAL CellSpursEventFlag guest layout (128 bytes, big-endian; RPCS3
 * cellSpurs.h is the reference). The SPU task library manipulates this exact
 * layout with GETLLAR/PUTLLC, so every PPU-side access goes through vm_*.
 * -----------------------------------------------------------------------*/
#define EF_EVENTS            0x00u  /* be u16: the event bits */
#define EF_SPU_PENDING_RECV  0x02u  /* be u16: slot bits with met conditions */
#define EF_PPU_WAIT_MASK     0x04u  /* be u16: blocked PPU thread's mask */
#define EF_PPU_WAIT_SLOTMODE 0x06u  /* u8: hi4 = wait slot, lo4 = wait mode */
#define EF_PPU_PENDING_RECV  0x07u  /* u8: 1 when the PPU waiter's cond met */
#define EF_SPU_USED_SLOTS    0x08u  /* be u16: wait slots in use (bit 0x8000>>s) */
#define EF_SPU_WAIT_MODE     0x0Au  /* be u16: per-slot mode (1 = AND) */
#define EF_SPU_PORT          0x0Cu  /* u8 */
#define EF_IS_IWL            0x0Du  /* u8: addr is a wkl instead of taskset */
#define EF_DIRECTION         0x0Eu  /* u8: CELL_SPURS_EVENT_FLAG_* direction */
#define EF_CLEAR_MODE        0x0Fu  /* u8: 0 = AUTO, 1 = MANUAL */
#define EF_SPU_WAIT_MASK_ARR 0x10u  /* be u16 [16]: per-slot wait masks */
#define EF_PENDING_RECV_EVT  0x30u  /* be u16 [16]: events handed to waiters */
#define EF_WAITING_TASK_ID   0x50u  /* u8 [16]: waiting task ids */
#define EF_WAITING_WKL_ID    0x60u  /* u8 [16]: waiting workload ids */
#define EF_ADDR              0x70u  /* be u64: taskset EA (isIwl=0) */
#define EF_EVENT_PORT_ID     0x78u  /* be u32 */
#define EF_EVENT_QUEUE_ID    0x7Cu  /* be u32 */
#define EF_GUEST_SIZE        0x80u

/* Layer-2 hook: wake an SPU task that registered a wait slot and slept via
 * the taskset syscall. Implemented in runtime/spu (task park/wake); the
 * event-flag core only reports WHO must wake. */
extern void spu_taskset_signal_task(uint32_t taskset_ea, uint32_t taskId);

/* Core Set protocol on the guest struct (sync lock held). Mirrors the real
 * kernel/RPCS3 semantics: satisfy registered SPU-task wait slots (slot s uses
 * bit 0x8000>>s in the used/pending/mode words), hand each its received
 * events, auto-clear consumed bits, then signal the tasks. PPU waiters are
 * poll-based here (ef_wait_timed ticks re-check EF_EVENTS), so no PPU
 * wait-slot registration is needed — and deliberately NOT written, so the
 * SPU-side lifted Set code takes its "no PPU waiter" path and simply ORs
 * bits that our poll then observes. */
/* The flag struct is ONE 128-byte line the SPU task library updates with
 * GETLLAR/PUTLLC. A PPU read-modify-write of it must hold the lock-line lock
 * for its whole span, or a PUTLLC landing between the read and the write is
 * silently undone: an SPU wait registered there is lost, nothing ever signals
 * the task, and its PPU partner blocks for good (GH3: FMOD's mixer deadlocked
 * at boot in 1 run of ~4). Raw accesses inside: vm_write16 would take the
 * same (non-recursive) lock. The end notifies reserving SPUs, under the lock
 * as spu_coh_notify_write expects. */
extern void spu_lockline_lock(void);
extern void spu_lockline_unlock(void);
extern int  spu_coh_is_reserved(uint32_t);
extern void spu_coh_notify_write(uint32_t);
static inline u16 ef_r16(uint32_t a) { const uint8_t* p = vm_base + a; return (u16)((p[0] << 8) | p[1]); }
static inline void ef_w16(uint32_t a, u16 v) { uint8_t* p = vm_base + a; p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
/* A plain store, for use under spu_lockline_lock: vm_write32 takes that lock
 * itself when an SPU holds a reservation on the line, and it is not recursive. */
static inline void ef_w32(uint32_t a, u32 v)
{
    uint8_t* p = vm_base + a;
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static inline void ef_line_end(uint32_t ea)
{
    if (spu_coh_is_reserved(ea & ~127u)) spu_coh_notify_write(ea & ~127u);
    spu_lockline_unlock();
}

static void spurs_ef_set_locked(uint32_t ea, u16 bits)
{
    spu_lockline_lock();
    u16 events        = ef_r16(ea + EF_EVENTS);
    u16 used          = (u16)(ef_r16(ea + EF_SPU_USED_SLOTS) &
                              ~ef_r16(ea + EF_SPU_PENDING_RECV));
    u16 waitmode      = ef_r16(ea + EF_SPU_WAIT_MODE);
    u16 eventsToClear = 0;
    u16 pendingRecv   = 0;

    for (int s = 0; s < CELL_SPURS_EVENT_FLAG_MAX_WAIT_SLOTS; s++) {
        u16 bit = (u16)(0x8000u >> s);
        if (!(used & bit)) continue;
        u16 mask = ef_r16(ea + EF_SPU_WAIT_MASK_ARR + 2u * s);
        u16 rel  = (u16)((events | bits) & mask);
        int mode_and = (waitmode & bit) != 0;
        if ((mask & ~rel) == 0 || (!mode_and && rel != 0)) {
            eventsToClear |= rel;
            pendingRecv   |= bit;
            ef_w16(ea + EF_PENDING_RECV_EVT + 2u * s, rel);
        }
    }

    events = (u16)(events | bits);
    if (pendingRecv) {
        ef_w16(ea + EF_SPU_PENDING_RECV,
               (u16)(ef_r16(ea + EF_SPU_PENDING_RECV) | pendingRecv));
        if (vm_read8(ea + EF_CLEAR_MODE) == CELL_SPURS_EVENT_FLAG_CLEAR_AUTO)
            events = (u16)(events & ~eventsToClear);
    }
    ef_w16(ea + EF_EVENTS, events);
    ef_line_end(ea);   /* before signalling: signal_task takes its own locks */

    for (int s = 0; s < CELL_SPURS_EVENT_FLAG_MAX_WAIT_SLOTS; s++) {
        if (pendingRecv & (0x8000u >> s)) {
            uint32_t taskset_ea = (uint32_t)vm_read64(ea + EF_ADDR);
            u32 taskId = vm_read8(ea + EF_WAITING_TASK_ID + s);
            if (ps3_log_verbose())
                fprintf(stderr, "[cellSpurs] EventFlagSet 0x%08X satisfies SPU task "
                        "slot %d (taskset=0x%08X task=%u)\n", ea, s, taskset_ea, taskId);
            spu_taskset_signal_task(taskset_ea, taskId);
        }
    }

    /* SPURS_EF_WAKE_PARKED: a task that parked in WAIT_SIGNAL WITHOUT registering
     * a wait slot in this flag is unreachable by the loop above, which only
     * signals slots present in `used`. YDKJ CRI tasks do exactly that, so a
     * PPU->SPU Set (direction 2) delivered nothing and they slept forever. Same
     * failure class canersaka documented for SPURS queues in Yakuza Dead Souls:
     * the HLE woke only its host condvar, which lifted SPU tasks never wait on.
     * Signalling a task that was not waiting on THIS flag is safe -- signals are
     * latched in guest state and every wait loop re-checks its own predicate. */
    /* Record the bits this Set owes the task waiting on (flag - 0x80),
     * unconditionally. Gating this on EF_DIRECTION made delivery depend on
     * Initialize having already run, and the CRI flags are Set before that --
     * so the post silently never happened. An unclaimed post is harmless: it is
     * only ever consumed by a task that names this exact object in its wait. */
    if (ea > 0x80u) {
        uint32_t obj = ea - 0x80u;
        /* Write NOW *and* record for consume time. The two orderings are both
         * real and neither alone is enough: if the task has not read yet the
         * immediate write is what it sees, and if it is parked (or took the
         * latched-wake path and never parked at all) the WAIT_SIGNAL handler
         * replays it just before returning. Writing the same bits twice is
         * idempotent, so covering both costs nothing and removes the race that
         * made this fire in only 1 of 4 runs. */
        { static int s_od = -1;
          if (s_od < 0) s_od = getenv("SPURS_EF_OBJ_DELIVER") ? 1 : 0;
          if (s_od) {
              vm_write16(obj + EF_EVENTS, bits);
              for (uint32_t s = 0; s < 16; s++)
                  vm_write16(obj + EF_PENDING_RECV_EVT + 2u * s, bits);
          } }
        { extern void spu_ef_bits_post(uint32_t, uint16_t);
          spu_ef_bits_post(obj, bits); }
    }
    if (!pendingRecv) {
        static int s_wp = -1;
        if (s_wp < 0) s_wp = getenv("SPURS_EF_WAKE_PARKED") ? 1 : 0;

        if (s_wp && vm_read8(ea + EF_DIRECTION) == 2) {
            uint32_t taskset_ea = (uint32_t)vm_read64(ea + EF_ADDR);
            /* The task waiting for THIS flag parked on object (flag - 0x80):
             * YDKJ CRI obj 0x006B4500/4780/4A00 <-> flag 0x006B4580/4800/4A80.
             * Fall back to any parked task of the taskset if none matches. */
            extern int spu_taskset_signal_parked_obj(uint32_t, uint32_t);

            int woke = spu_taskset_signal_parked_obj(taskset_ea, ea - 0x80u);
            if (!woke) woke = spu_taskset_signal_parked_obj(taskset_ea, 0);
            if (!woke) {   /* nobody parked yet -- do not lose the wakeup */
                extern void spu_taskset_latch_wake(uint32_t);
                spu_taskset_latch_wake(taskset_ea);
            }
            static int _n = 0;
            if (woke && PS3_LOG_FIRST(_n, 12))
                fprintf(stderr, "[cellSpurs] EventFlagSet 0x%08X woke %d parked "
                                "task(s) on taskset 0x%08X (no wait slot)\n",
                        ea, woke, taskset_ea);
        }
    }
}

/* SPU-side entry (Layer 2): a task's flag Set arriving via the taskset
 * syscall or a runtime bridge. Same protocol, takes the lock itself. */
void spurs_ef_set_from_spu(uint32_t flag_ea, uint16_t bits)
{
    EventFlagSync* sync = ef_sync_get(flag_ea);
    if (!sync) return;
    ef_lock(sync);
    spurs_ef_set_locked(flag_ea, (u16)bits);
    ef_broadcast(sync);
    ef_unlock(sync);
}

/* =========================================================================
 * SPURS core
 *
 * The CellSpurs instance (0x2000 bytes of GAME-owned guest memory) is real
 * shared state: the game's engine pokes it with INLINED atomics (readyCount
 * stores, signal bits) and the policy modules DMA it from the SPU side. So
 * it must hold the REAL big-endian kernel layout — never a host struct.
 * Verified offsets (RPCS3 cellSpurs.h contract):
 *   +0x00 wklReadyCount1[16] (u8/wid)   +0x80 wklState1[16] (u8: 2=runnable)
 *   +0x10 wklIdleSpuCount[16]           +0x90 wklStatus1[16]
 *   +0x20 wklCurrentContention[16]      +0xA0 wklEvent1[16]
 *   +0x40 wklMinContention[16]          +0xB0 wklEnabled (be u32, bit 31-wid)
 *   +0x50 wklMaxContention[16]          +0xBD sysSrvMsgUpdateWorkload (u8)
 *   +0x60 wklFlag (16B, flag u32 @+0x6C) +0xB00 wklInfo1[16] (32B each:
 *   +0x70 wklSignal1 (be u16)                  addr u64, arg u64, size u32,
 *   +0x76 nSpus (u8)                           uniqueId u8, prio[8] @+0x18)
 *   +0x77 wklFlagReceiver (u8, 0xFF = none)
 * Our own bookkeeping lives in a host side-table keyed by instance EA.
 * A host "kernel" thread per instance polls readyCount/signal and runs the
 * workload's policy module (spurs_policy.c) — the virtual SPU.
 * =====================================================================*/
enum {
    SPURS_WKL_READY1   = 0x00,
    SPURS_WKL_IDLE2    = 0x10,
    SPURS_WKL_CURCONT  = 0x20,
    SPURS_WKL_MINCONT  = 0x40,
    SPURS_WKL_MAXCONT  = 0x50,
    SPURS_WKL_FLAG     = 0x60,
    SPURS_WKL_FLAG_WORD = 0x6C,   /* CellSpursWorkloadFlag.flag */
    SPURS_WKL_FLAG_RECV = 0x77,   /* wklFlagReceiver */
    SPURS_WKL_SIGNAL1  = 0x70,
    SPURS_NSPUS        = 0x76,
    SPURS_WKL_STATE1   = 0x80,
    SPURS_WKL_ENABLED  = 0xB0,
    SPURS_SYSSRV_MSG   = 0xBD,
    SPURS_WKL_INFO1    = 0xB00,
    SPURS_WKL_INFO_SZ  = 0x20,
    /* CellSpurs2's second workload set (wid 16-31), and the flag that says
     * it is there. */
    SPURS_FLAGS1       = 0x74,   /* u8 */
    SPURS_SF1_32_WORKLOADS = 0x40,
    SPURS_WKL_SIGNAL2  = 0x78,   /* be u16, bit 15-(wid-16) */
    SPURS_WKL_STATE2   = 0xC0,
    SPURS_WKL_INFO2    = 0x1000,
    /* CELL_SPURS_SIZE = 4096 (SDK cell/spurs/types.h). The 8192-byte variant
     * is CellSpurs2, which only cellSpursInitializeWithAttribute2 is handed:
     * clearing 0x2000 for a CellSpurs overran LBP's 4KB heap block and
     * corrupted the allocator (abort in the job pump's first object
     * destruction). */
    SPURS_INST_SIZE    = 0x1000,
    SPURS_INST2_SIZE   = 0x2000,
};

#define MAX_SPURS_INST 4
struct SpursInst;
struct SpursPmSlot {
    struct SpursInst* instance;
    u32 spu_num, wid, ea, pm_size;
    spu_lifted_entry_fn fn;
    int image_id, busy;
    const uint8_t* pm;
    u64 data;
    HANDLE thread;
    /* PS3RECOMP_SPURS_WORKER_WAKE=1: this worker's own wake, so a dispatch
     * wakes only the slot it filled (spurs_worker_cv). */
    CONDITION_VARIABLE wake;
};
static struct SpursInst {
    u32 ea, nspus;
    char prefix[16];
    int kernel_live, stopping, starting;
    int kick;   /* an SPU committed the request line since the coordinator last looked */
    SRWLOCK lock;
    CONDITION_VARIABLE wake;
    HANDLE coordinator;
    struct SpursPmSlot slots[6];
    u8 active[SPURS_MAX_WID], idle[SPURS_MAX_WID];
    u8 is2;   /* CellSpurs2: 32 workloads */
    u32 cursor, pass_no;
    /* PS3RECOMP_SPURS_STORE_WAKE=1: a coherence watch on the request line
     * while the scheduler runs (spurs_request_line_written). */
    spu_coh_watch request_watch;
    int request_watched;
    /* mnc: the request line as the coordinator's current or last pass found it,
     * and whether the scheduler has left the line alone since
     * (spurs_line_committed). */
    u8 line_seen[128];
    int line_seen_valid;
} s_inst[MAX_SPURS_INST];
static SRWLOCK s_inst_directory_lock = SRWLOCK_INIT;

/* An SPU raises a workload request the way the PPU does, with an atomic on the
 * instance's first line (the ready counts, the workload flag and the signal
 * bits all live there). The PUTLLC woke nobody, so the coordinator found the
 * request only on its next timed pass, up to a millisecond later, with idle
 * SPUs meanwhile. Wake it on every committed write to that line; a write that
 * raised nothing costs one pass that only looks at requested workloads.
 *
 * kick is set before the wake, so a commit that lands while the coordinator is
 * mid-pass is seen when it next reaches the top of its loop. The hook does not
 * take si->lock (an SPU must not wait out a coordinator pass), which leaves one
 * window: a commit between the coordinator's kick check and its entry into the
 * wait signals nobody. That request is then served by the 1 ms timed pass, the
 * existing behaviour, so the window costs latency and never loses the request.
 * Called with no lock-line lock held. */
/* mnc: a commit that leaves the line as the coordinator last read it wakes
 * nobody. MC:LA's render job (EBOOT job 0x7D4D) Runs its geometry chain from
 * the SPU once for every job it adds, some 40,000 times a second: each is a
 * PUTLLC on this line that sets the chain's signal bit, which
 * jc_spurs_line_committed takes straight back because a host thread walks that
 * chain. The coordinator had nothing to serve, yet every one of them cost the
 * render job a futex wake (7% of its thread, which is what limits the frame
 * rate for half of each frame) and the coordinator an empty pass.
 *
 * The coordinator copies the line at the top of each pass, before it reads any
 * request from it (line_seen). A commit that finds the line equal to that copy
 * has put nothing there that the pass did not see or will not see. The
 * scheduler drops the copy whenever it writes the line itself (a dispatch
 * consumes the request, a worker's end changes the contention), so a request
 * raised again after it was served never compares equal to the copy from
 * before it was served. Anything this still misses waits for the 1 ms timed
 * pass, like the window described above.
 * PS3RECOMP_SPURS_LINE_SEEN=0 wakes on every commit, as before. */
static volatile int s_spurs_line_seen_off;
static void jc_spurs_line_committed(uint32_t line_ea);
static void spurs_line_committed(uint32_t line)
{
    for (int i = 0; i < MAX_SPURS_INST; i++) {
        struct SpursInst* si = &s_inst[i];
        const u32 ea = __atomic_load_n(&si->ea, __ATOMIC_ACQUIRE);
        if (!ea || (ea & ~127u) != line || !__atomic_load_n(&si->kernel_live, __ATOMIC_ACQUIRE))
            continue;
        if (!s_spurs_line_seen_off && __atomic_load_n(&si->line_seen_valid, __ATOMIC_ACQUIRE) &&
            !memcmp(vm_base + line, si->line_seen, sizeof si->line_seen))
            continue;
        __atomic_store_n(&si->kick, 1, __ATOMIC_RELEASE);
        WakeAllConditionVariable(&si->wake);
    }
}
static void spurs_commit_hook(uint32_t line)
{
    ef_line_committed(line);
    /* mnc: a chain's Run from an SPU is taken off the line first, so that
     * the compare in spurs_line_committed sees the line without it. The
     * runtime calls the same function again after a PUTLLC; by then the bit
     * is gone and it does nothing. */
    if (!s_spurs_line_seen_off) jc_spurs_line_committed(line);
    spurs_line_committed(line);
}
/* PS3RECOMP_SPURS_STORE_WAKE=1 (default off; read before an instance's
 * threads start). A PPU raises a ready count, signal or workload flag with a
 * plain store or a store-conditional on the request line. Neither commits
 * through an SPU atomic, so neither reaches spurs_line_committed: the request
 * waits for the coordinator's next timed pass (about 1 ms) with every SPU idle.
 * With the switch on, the scheduler keeps a coherence watch (spu_coh_watch_add)
 * on the request line while it runs, and every real write to the line -- a PPU
 * store or CAS, an MFC put, an SPU atomic, a host store through the coherent
 * paths -- calls this, under the lock-line lock. It only sets the kick and
 * wakes the coordinator, which re-reads the guest bytes as on any pass: a wake
 * hint, no guest state. Writes the scheduler makes itself (the consumed
 * request, the current contention) are skipped through a thread-local flag,
 * so a dispatch doesn't schedule a second, empty pass. */
static int s_spurs_store_wake = -1;
static volatile int s_spurs_store_wake_all;    /* mnc: SPURS_AB=swake: nonzero = SPU atomic stores wake here too, as before */
static SPU_THREAD_LOCAL int t_spurs_scheduler_write;
static void spurs_request_line_written(void* opaque)
{
    struct SpursInst* si = (struct SpursInst*)opaque;
    if (t_spurs_scheduler_write) return;
    /* mnc: an SPU's atomic store is followed by the line commit hooks (spurs_commit_hook). They
     * first let a job chain take its own run signal and then wake the coordinator only if the
     * line still differs from what it last saw. Waking it from here as well made every chain
     * kick of Midnight Club LA's render job a futex wake under the lock-line lock: the
     * coordinator woke, took that lock, found nothing and slept again, a quarter of a core,
     * and the render job spent 7% of its time in the wake. */
    { extern SPU_THREAD_LOCAL int g_spu_atomic_commit;
      if (g_spu_atomic_commit && !s_spurs_store_wake_all) return; }
    /* A pending kick has its wake already: the coordinator either sleeps with
     * that wake on its way or checks the kick before it sleeps again. */
    if (!__atomic_exchange_n(&si->kick, 1, __ATOMIC_ACQ_REL))
        WakeAllConditionVariable(&si->wake);
}
static void spurs_request_watch(struct SpursInst* si, int on)
{
    spu_lockline_lock();
    if (on && !si->request_watched)
        spu_coh_watch_add(&si->request_watch, si->ea, spurs_request_line_written, si);
    else if (!on && si->request_watched)
        spu_coh_watch_remove(&si->request_watch);
    si->request_watched = on;
    spu_lockline_unlock();
}
static SRWLOCK s_workload_registry_lock = SRWLOCK_INIT;

static s32 spurs_scheduler_start(struct SpursInst* si);
static s32 spurs_scheduler_stop(struct SpursInst* si, u32 ea);
static void spurs_scheduler_retire(u32 ea);
static void spurs_scheduler_forget(u32 wid);

/* Where a workload's instance fields are. A CellSpurs2 keeps the second 16
 * workloads in fields of their own: readyCount in the idle-SPU bytes at 0x10,
 * state at 0xC0, the signal bits in the be u16 at 0x78, info at 0x1000. Its
 * current and maximum contention bytes each hold two 4-bit counts, wid & 15
 * in the low nibble and wid | 16 in the high one. This is libspurs' layout,
 * which both other God of War: Ascension ports arrived at as well; that title
 * adds 18 workloads, and the last two (EDGE2, RsxSync) were refused. */
static u32 wkl_ready_off(u32 wid)
{
    return wid < 16 ? SPURS_WKL_READY1 + wid : SPURS_WKL_IDLE2 + (wid - 16);
}
static u32 wkl_state_off(u32 wid)
{
    return wid < 16 ? SPURS_WKL_STATE1 + wid : SPURS_WKL_STATE2 + (wid - 16);
}
static u32 wkl_info_off(u32 wid)
{
    return wid < 16 ? SPURS_WKL_INFO1 + wid * SPURS_WKL_INFO_SZ
                    : SPURS_WKL_INFO2 + (wid - 16) * SPURS_WKL_INFO_SZ;
}
static u32 wkl_signal_off(u32 wid) { return wid < 16 ? SPURS_WKL_SIGNAL1 : SPURS_WKL_SIGNAL2; }
static u16 wkl_signal_bit(u32 wid) { return (u16)(0x8000u >> (wid & 15)); }
/* Current (SPURS_WKL_CURCONT) or maximum (SPURS_WKL_MAXCONT) contention. */
static u8 wkl_count_get(u32 ea, u32 field, u32 wid, int is2)
{
    u8 b = vm_base[ea + field + (wid & 15)];
    if (!is2) return b;
    return wid < 16 ? (u8)(b & 0x0F) : (u8)(b >> 4);
}
static void wkl_count_set(u32 ea, u32 field, u32 wid, int is2, u32 v)
{
    u8* b = &vm_base[ea + field + (wid & 15)];
    if (!is2) *b = (u8)v;
    else if (wid < 16) *b = (u8)((*b & 0xF0) | (v & 0x0F));
    else *b = (u8)((*b & 0x0F) | ((v & 0x0F) << 4));
}

/* Pseudo ids of a SPURS instance's SPU threads: instance index and SPU number under a tag byte. */
#define SPURS_SPU_TID_BASE 0x70000000u
#define SPURS_SPU_TID(inst, spu) (SPURS_SPU_TID_BASE | ((u32)(inst) << 4) | (u32)(spu))

static struct SpursInst* spurs_inst_find(u32 ea)
{
    for (int i = 0; i < MAX_SPURS_INST; i++)
        if (__atomic_load_n(&s_inst[i].ea, __ATOMIC_ACQUIRE) == ea) return &s_inst[i];
    return NULL;
}

/* Lock a live instance before changing admission. The global table retains
 * its existing ID convention; its allocation lock prevents cross-instance reuse. */
static s32 spurs_api_lock(u32 ea, struct SpursInst** out)
{
    struct SpursInst* si = spurs_inst_find(ea);
    if (!si) return CELL_SPURS_CORE_ERROR_STAT;
    AcquireSRWLockExclusive(&si->lock);
    if (si->ea != ea || !si->kernel_live || si->stopping || si->starting) {
        ReleaseSRWLockExclusive(&si->lock);
        return CELL_SPURS_CORE_ERROR_BUSY;
    }
    AcquireSRWLockExclusive(&s_workload_registry_lock);
    *out = si;
    return CELL_OK;
}
static void spurs_api_unlock(struct SpursInst* si)
{
    ReleaseSRWLockExclusive(&s_workload_registry_lock);
    WakeAllConditionVariable(&si->wake);
    ReleaseSRWLockExclusive(&si->lock);
}

static DWORD WINAPI spurs_kernel_thread(LPVOID p);
static int spurs_guest_range_valid(u32 ea, u32 bytes);

static s32 spurs_initialize_common(u32 spurs_ea, u32 nspus, const char* prefix,
                                   u32 inst_size)
{
    if (!nspus || nspus > 6) return CELL_SPURS_CORE_ERROR_INVAL;
    AcquireSRWLockExclusive(&s_inst_directory_lock);
    struct SpursInst* si = spurs_inst_find(spurs_ea);
    if (!si) {
        for (int i = 0; i < MAX_SPURS_INST; i++)
            if (!__atomic_load_n(&s_inst[i].ea, __ATOMIC_ACQUIRE)) { si = &s_inst[i]; break; }
    }
    if (!si) { ReleaseSRWLockExclusive(&s_inst_directory_lock); return CELL_SPURS_CORE_ERROR_NOMEM; }

    AcquireSRWLockExclusive(&si->lock);
    if (si->kernel_live || si->stopping || si->starting) {
        ReleaseSRWLockExclusive(&si->lock);
        ReleaseSRWLockExclusive(&s_inst_directory_lock);
        return CELL_SPURS_CORE_ERROR_BUSY;
    }
    si->starting = 1;
    si->kernel_live = 1; /* reserve this lifecycle before publishing guest memory */
    __atomic_store_n(&si->ea, spurs_ea, __ATOMIC_RELEASE);
    ReleaseSRWLockExclusive(&si->lock);
    ReleaseSRWLockExclusive(&s_inst_directory_lock);
    si->nspus = (nspus > 0 && nspus <= CELL_SPURS_MAX_SPU) ? nspus : 1;
    memset(si->prefix, 0, sizeof(si->prefix));
    if (prefix) memcpy(si->prefix, prefix, 15);

    /* Real BE instance: zero it, then the few live fields. (The global
     * workload table is NOT wiped here — the title may init several SPURS
     * instances before adding workloads to any of them.) */
    memset(vm_base + spurs_ea, 0, inst_size);
    *(vm_base + spurs_ea + SPURS_NSPUS) = (u8)si->nspus;
    vm_write64(spurs_ea + SPURS_WKL_FLAG, 0xFFFFFFFFFFFFFFFFull); /* no receiver */
    vm_write32(spurs_ea + SPURS_WKL_FLAG_WORD, 0xFFFFFFFFu);      /* flag not raised */
    *(vm_base + spurs_ea + SPURS_WKL_FLAG_RECV) = 0xFF;
    /* SPU code tests SF1_32_WORKLOADS before it looks a wid >= 16 up. */
    si->is2 = inst_size == SPURS_INST2_SIZE;
    if (si->is2) *(vm_base + spurs_ea + SPURS_FLAGS1) |= SPURS_SF1_32_WORKLOADS;

    s32 start_rc = spurs_scheduler_start(si);
    AcquireSRWLockExclusive(&si->lock);
    si->starting = 0;
    if (start_rc) __atomic_store_n(&si->ea, 0, __ATOMIC_RELEASE);
    ReleaseSRWLockExclusive(&si->lock);
    if (start_rc) return start_rc;
    printf("[cellSpurs] Initialize%s \"%s\" ea=0x%08X nSpus=%u (real BE instance + kernel poll)\n",
           inst_size == SPURS_INST2_SIZE ? "2" : "", si->prefix, spurs_ea, si->nspus);
    return CELL_OK;
}

s32 cellSpursInitialize(CellSpurs* spurs, s32 nSpus, s32 spuPriority,
                        s32 ppuPriority, u8 exitIfNoWork)
{
    (void)spuPriority; (void)ppuPriority; (void)exitIfNoWork;
    if (!spurs)
        return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    return spurs_initialize_common((u32)(uintptr_t)spurs, (u32)nSpus, NULL, SPURS_INST_SIZE);
}

s32 cellSpursInitializeWithAttribute(CellSpurs* spurs,
                                     const CellSpursAttribute* attr)
{
    if (!spurs || !attr)
        return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    u32 spurs_ea = (u32)(uintptr_t)spurs;
    attr = GUEST_PTR(attr, const CellSpursAttribute*);
    return spurs_initialize_common(spurs_ea, attr->nSpus, (const char*)attr->prefix,
                                   SPURS_INST_SIZE);
}

/* The CellSpurs2 form (8192 bytes), with 32 workload slots instead of 16
 * (wkl_ready_off and its neighbours). */
s32 cellSpursInitializeWithAttribute2(CellSpurs* spurs,
                                      const CellSpursAttribute* attr)
{
    if (!spurs || !attr)
        return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    u32 spurs_ea = (u32)(uintptr_t)spurs;
    if (spurs_ea & 0x7Fu) return CELL_SPURS_CORE_ERROR_ALIGN;
    if (!spurs_guest_range_valid(spurs_ea, SPURS_INST2_SIZE)) return CELL_SPURS_CORE_ERROR_INVAL;
    attr = GUEST_PTR(attr, const CellSpursAttribute*);
    return spurs_initialize_common(spurs_ea, attr->nSpus, (const char*)attr->prefix,
                                   SPURS_INST2_SIZE);
}

static void spurs_cancel_attached_queues(u32 spurs_ea);  /* defined with the queue table */

s32 cellSpursFinalize(CellSpurs* spurs)
{
    if (!spurs)
        return CELL_SPURS_CORE_ERROR_NULL_POINTER;

    struct SpursInst* si = spurs_inst_find((u32)(uintptr_t)spurs);
    if (!si) return CELL_SPURS_CORE_ERROR_STAT;
    s32 rc = spurs_scheduler_stop(si, (u32)(uintptr_t)spurs);
    if (rc) return rc; /* BUSY changes neither admission nor attached queues. */
    u32 ea = si->ea;
    spurs_policy_release_instance(ea);
    spurs_scheduler_retire(ea);
    spurs_cancel_attached_queues(ea);
    AcquireSRWLockExclusive(&si->lock);
    __atomic_store_n(&si->ea, 0, __ATOMIC_RELEASE);
    si->stopping = 0;
    ReleaseSRWLockExclusive(&si->lock);
    return CELL_OK;
}

s32 cellSpursAttributeInitialize(CellSpursAttribute* attr, s32 nSpus,
                                 s32 spuPriority, s32 ppuPriority,
                                 u8 exitIfNoWork)
{
    (void)ppuPriority; (void)exitIfNoWork;

    if (!attr)
        return CELL_SPURS_CORE_ERROR_NULL_POINTER;

    /* `attr` is a GUEST address (generic HLE adapter passes r3 raw). */
    attr = GUEST_PTR(attr, CellSpursAttribute*);
    memset(attr, 0, sizeof(CellSpursAttribute));
    attr->nSpus = (nSpus > 0 && nSpus <= CELL_SPURS_MAX_SPU)
                  ? (u32)nSpus : 1;

    for (int i = 0; i < CELL_SPURS_MAX_SPU; i++)
        attr->spuPriority[i] = spuPriority;

    printf("[cellSpurs] AttributeInitialize(nSpus=%d)\n", nSpus);
    return CELL_OK;
}

/* The SDK's cellSpursAttributeInitialize() is an inline wrapper over this
 * internal export (NID 0x95180230), whose arguments are (attr, revision,
 * sdkVersion, nSpus, spuPriority, ppuPriority, exitIfNoWork). Reading them with
 * the public five-argument prototype took the revision (2) as nSpus, the SDK
 * version as spuPriority and the real nSpus as ppuPriority. */
s32 _cellSpursAttributeInitialize(CellSpursAttribute* attr, u32 revision,
                                  u32 sdkVersion, s32 nSpus, s32 spuPriority,
                                  s32 ppuPriority, u8 exitIfNoWork)
{
    (void)revision;
    (void)sdkVersion;
    return cellSpursAttributeInitialize(attr, nSpus, spuPriority,
                                        ppuPriority, exitIfNoWork);
}

s32 cellSpursAttributeSetNamePrefix(CellSpursAttribute* attr,
                                    const char* prefix, u32 size)
{
    if (!attr)
        return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    attr = GUEST_PTR(attr, CellSpursAttribute*);
    const char* prefix_h = GUEST_PTR(prefix, const char*);

    if (prefix_h && size > 0) {
        u32 copyLen = size < sizeof(attr->prefix) ? size : sizeof(attr->prefix) - 1;
        memcpy(attr->prefix, prefix_h, copyLen);
        attr->prefix[copyLen] = '\0';
        attr->prefixSize = copyLen;
    }

    return CELL_OK;
}

s32 cellSpursAttributeSetSpuThreadGroupType(CellSpursAttribute* attr,
                                            s32 type)
{
    (void)type;
    if (!attr) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    return CELL_OK;
}

s32 cellSpursAttributeEnableSpuPrintfIfAvailable(CellSpursAttribute* attr)
{
    if (!attr) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    return CELL_OK;
}

/* (attr, const u8 priority[8], u32 maxSpu, const bool isPreemptible[8]).
 * The system workload is the firmware's own service work (exception and trace
 * handling); the runtime has none to run, so enabling it changes nothing. */
s32 cellSpursAttributeEnableSystemWorkload(u64 attr_ea, u64 priority_ea, u32 maxSpu,
                                           u64 preemptible_ea)
{
    (void)maxSpu; (void)preemptible_ea;
    if (!attr_ea || !priority_ea) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    if (attr_ea & 7u) return CELL_SPURS_CORE_ERROR_ALIGN;
    return CELL_OK;
}

s32 cellSpursGetNumSpuThread(const CellSpurs* spurs, u32* nThreads)
{
    if (!spurs || !nThreads)
        return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    struct SpursInst* si = spurs_inst_find((u32)(uintptr_t)spurs);
    u32* nThreads_h = GUEST_PTR(nThreads, u32*);

    if (!si)
        return CELL_SPURS_CORE_ERROR_STAT;

    /* out-param is guest BE */
    vm_write32((u32)(uintptr_t)nThreads, si->nspus);
    (void)nThreads_h;
    return CELL_OK;
}

/* The instance keeps maxContention in one byte and no workload can occupy more
 * than CELL_SPURS_MAX_SPU SPUs, so larger values clamp: a bare (u8) cast turned
 * 256 into 0. */
static u32 spurs_clamp_contention(u32 c)
{
    return c > CELL_SPURS_MAX_SPU ? CELL_SPURS_MAX_SPU : c;
}

s32 cellSpursSetMaxContention(CellSpurs* spurs, CellSpursWorkloadId wid,
                              u32 maxContention)
{
    if (!spurs) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    if (wid >= SPURS_MAX_WID) return CELL_SPURS_CORE_ERROR_INVAL;
    struct SpursInst* si;
    s32 rc = spurs_api_lock((u32)(uintptr_t)spurs, &si);
    if (rc) return rc;
    if (!s_workloads[wid].in_use || s_workloads[wid].spurs_ea != si->ea) {
        spurs_api_unlock(si); return CELL_SPURS_CORE_ERROR_SRCH;
    }

    maxContention = spurs_clamp_contention(maxContention);
    s_workloads[wid].maxContention = maxContention;
    wkl_count_set(si->ea, SPURS_WKL_MAXCONT, wid, si->is2, maxContention);
    spurs_api_unlock(si);
    return CELL_OK;
}

s32 cellSpursSetPriorities(CellSpurs* spurs, CellSpursWorkloadId wid,
                           const u8* priorities)
{
    if (!spurs || !priorities) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    const u8* priorities_h = GUEST_PTR(priorities, const u8*);
    if (wid >= SPURS_MAX_WID) return CELL_SPURS_CORE_ERROR_INVAL;
    struct SpursInst* si;
    s32 rc = spurs_api_lock((u32)(uintptr_t)spurs, &si);
    if (rc) return rc;
    if (!s_workloads[wid].in_use || s_workloads[wid].spurs_ea != si->ea) {
        spurs_api_unlock(si); return CELL_SPURS_CORE_ERROR_SRCH;
    }

    memcpy(s_workloads[wid].priority, priorities_h, CELL_SPURS_MAX_SPU);
    for (u32 sn = 0; sn < CELL_SPURS_MAX_SPU; sn++)
        vm_write8(si->ea + wkl_info_off(wid) + 0x18 + sn, priorities_h[sn]);
    spurs_api_unlock(si);
    return CELL_OK;
}

/* The lv2 event queues the app attached to SPURS, and the port we handed back.
 * A title may attach more than one (Tokyo Jungle attaches two), so keep them
 * all -- storing a single id let the second attach hide the first. */
#define MAX_SPURS_QUEUES 8
#define SPURS_EVENT_PORT 0u
extern int sys_event_queue_push_by_id(uint32_t queue_id, uint64_t source,
                                      uint64_t data1, uint64_t data2, uint64_t data3);
extern void sys_event_queue_cancel_by_id(uint32_t queue_id);
extern void sys_event_queue_uncancel_by_id(uint32_t queue_id);

static u32 s_spurs_event_queue[MAX_SPURS_QUEUES];
/* WHICH SPURS instance attached each queue. A title with more than one instance
 * -- Tokyo Jungle boots one for its data install and keeps a second for audio --
 * finalises them separately, and cancelling every queue on any Finalize kills
 * the surviving instance's queues too. That reads to the title as "the SPU
 * stopped answering": its sound engine's receives fail with ECANCELED and it
 * tears itself down. Cancel only the queues the instance being finalised owns. */
static u32 s_spurs_event_queue_owner[MAX_SPURS_QUEUES];
static int s_spurs_event_queue_n = 0;
static SRWLOCK s_spurs_queue_lock = SRWLOCK_INIT;
static u32 s_spurs_port_queue[64];

/* Release anyone blocked on the completion queues SPURS attached; see
 * cellSpursFinalize. */
static void spurs_cancel_attached_queues(u32 spurs_ea)
{
    AcquireSRWLockExclusive(&s_spurs_queue_lock);
    int keep = 0;
    for (int i = 0; i < s_spurs_event_queue_n; i++) {
        /* owner 0 means "attached before we tracked owners" -- cancel those on
         * any finalize, which is the old behaviour and the safe default. */
        u32 owner = s_spurs_event_queue_owner[i];
        if (spurs_ea == 0 || owner == 0 || owner == spurs_ea) {
            u32 q = s_spurs_event_queue[i];
            for (u32 p = 0; p < 64; p++)
                if (s_spurs_port_queue[p] == q) s_spurs_port_queue[p] = 0;
            sys_event_queue_cancel_by_id(q);
        } else {
            s_spurs_event_queue[keep]       = s_spurs_event_queue[i];
            s_spurs_event_queue_owner[keep] = owner;
            keep++;
        }
    }
    s_spurs_event_queue_n = keep;
    ReleaseSRWLockExclusive(&s_spurs_queue_lock);
}

/* SPU user-event port -> lv2 queue, for SPU code running under SPURS.
 *
 * A SPURS task signals the PPU with send_event(port, ...) exactly as a raw SPU
 * thread does, but there is no lv2 SPU thread group to hold the port binding,
 * so the lv2 delivery path had nowhere to look and dropped the event -- and
 * with it the ack the SPU then blocks on in SPU_RdInMbox. Havok's SPU task
 * stalls on the first physics step that way (port 2), and the PPU step waits
 * for it forever. */
uint32_t spurs_port_queue(uint32_t port)
{
    AcquireSRWLockShared(&s_spurs_queue_lock);
    u32 q = port < 64 ? s_spurs_port_queue[port] : 0;
    ReleaseSRWLockShared(&s_spurs_queue_lock);
    return q;
}

s32 cellSpursAttachLv2EventQueue(CellSpurs* spurs, u32 queue, u8* port,
                                 s32 isDynamic)
{
    if (!spurs || !port) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    AcquireSRWLockExclusive(&s_spurs_queue_lock);
    /* KEEP the queue id. SPURS signals the application through the queue it
     * attaches here, and this discarded it -- so nothing SPURS ever did could
     * wake a thread sitting in sys_event_queue_receive on it. Tokyo Jungle
     * kicks its job chain and then blocks on exactly that receive. */
    if (queue && s_spurs_event_queue_n < MAX_SPURS_QUEUES) {
        /* A previous cellSpursFinalize may have cancelled this queue. Attaching
         * gives it a producer again, so lift that -- otherwise a title that
         * tears its audio down and brings it back finds every receive failing. */
        sys_event_queue_uncancel_by_id(queue);
        int dup = 0;
        for (int i = 0; i < s_spurs_event_queue_n; i++)
            if (s_spurs_event_queue[i] == queue) dup = 1;
        if (!dup) { s_spurs_event_queue_owner[s_spurs_event_queue_n] = (u32)(uintptr_t)spurs;
                    s_spurs_event_queue[s_spurs_event_queue_n++] = queue; }
    }

    u8* port_h = GUEST_PTR(port, u8*);

    /* Static: the caller names the port in *port. Dynamic: pick a free one,
     * 0x10..0x3F first (the low ports are the ones titles ask for by number),
     * and hand it back. This used to write 0 either way, so every attach
     * landed on port 0 and the SPU's real port number routed nowhere. */
    u32 p = *port_h;
    if (isDynamic) {
        p = 64;
        for (u32 i = 0x10; i < 64 && p == 64; i++) if (!s_spurs_port_queue[i]) p = i;
        for (u32 i = 0; i < 0x10 && p == 64; i++) if (!s_spurs_port_queue[i]) p = i;
        if (p == 64) { ReleaseSRWLockExclusive(&s_spurs_queue_lock); return CELL_SPURS_CORE_ERROR_BUSY; }
        *port_h = (u8)p;
    } else if (p >= 64) {
        ReleaseSRWLockExclusive(&s_spurs_queue_lock);
        return CELL_SPURS_CORE_ERROR_INVAL;
    } else if (s_spurs_port_queue[p]) {
        ReleaseSRWLockExclusive(&s_spurs_queue_lock);
        return CELL_SPURS_CORE_ERROR_BUSY;
    }
    s_spurs_port_queue[p] = queue;
    printf("[cellSpurs] AttachLv2EventQueue(queue=%u) port=%u%s\n", queue, p,
           isDynamic ? " (dynamic)" : "");
    ReleaseSRWLockExclusive(&s_spurs_queue_lock);
    return CELL_OK;
}

s32 cellSpursDetachLv2EventQueue(CellSpurs* spurs, u8 port)
{
    if (!spurs) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    AcquireSRWLockExclusive(&s_spurs_queue_lock);
    if (port < 64) s_spurs_port_queue[port] = 0;
    ReleaseSRWLockExclusive(&s_spurs_queue_lock);
    printf("[cellSpurs] DetachLv2EventQueue(port=%u)\n", port);
    return CELL_OK;
}

/* Validate guest backing before forming a host pointer. A zero VM size is
 * the existing full-address-space convention; mapped native-VA ports can
 * use a null base with a nonzero VM size. */
static int spurs_guest_range_valid(u32 ea, u32 bytes)
{
    extern u32 ppu_vm_size;
    u64 end = (u64)ea + bytes;
    uintptr_t base = (uintptr_t)vm_base;
    return bytes && (vm_base || ppu_vm_size) && end <= 0x100000000ull &&
           (!ppu_vm_size || end <= ppu_vm_size) && base <= UINTPTR_MAX - ea &&
           base + ea <= UINTPTR_MAX - (bytes - 1u);
}

/* =========================================================================
 * Taskset
 * =====================================================================*/

static s32 spurs_create_taskset(CellSpurs* spurs, CellSpursTaskset* taskset,
                                u64 args, const u8* priority, u32 maxContention,
                                u32 taskset_size)
{
    (void)args; (void)priority; (void)maxContention;

    /* Capture the GUEST EAs (raw register values) BEFORE host translation -- the real
     * BE taskset builder writes to guest memory at these EAs. */
    uint32_t taskset_ea = (uint32_t)(uintptr_t)taskset;
    uint32_t spurs_ea   = (uint32_t)(uintptr_t)spurs;

    /* Args arrive as guest effective addresses (ps3_hle_call passes raw guest
     * register values); translate to host before dereferencing. */
    if (!spurs_ea || !taskset_ea) {
        fprintf(stderr, "[cellSpurs] CreateTaskset REJECT null (spurs=0x%08X taskset=0x%08X)\n",
                spurs_ea, taskset_ea);
        return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    }

    if (!spurs_inst_find(spurs_ea)) {
        fprintf(stderr, "[cellSpurs] CreateTaskset REJECT unregistered spurs=0x%08X (taskset=0x%08X)\n",
                spurs_ea, taskset_ea);
        return CELL_SPURS_CORE_ERROR_STAT;
    }

    if (!spurs_guest_range_valid(taskset_ea, taskset_size))
        return (s32)0x8041090Du; /* host backing safety, before writes */
    taskset = GUEST_PTR(taskset, CellSpursTaskset*);
    memset(taskset, 0, taskset_size);

    /* Write the REAL big-endian CellSpursTaskset layout (fork Option-B) so the lifted
     * SPU leaf + spurs_pm_build_context read valid data (the native writes above are
     * little-endian = garbage to the SPU). Overwrites 0x00-0x80 with BE fields. */
    spurs_taskset_init(taskset_ea, spurs_ea, args, /*wid*/0,
                       taskset_size, /*evf1*/0, /*evf2*/0);
    g_ydkj_real_taskset_ea = taskset_ea;

    g_ydkj_real_spurs_ea = spurs_ea;   /* capture for the taskset-policy handoff (LS[0x1C0]) */
    /* Known to the runtime from now on, so tasks an SPU creates in it start
     * (spu_taskset_line_committed). */
    extern void spu_taskset_register(uint32_t ea);
    spu_taskset_register(taskset_ea);
    printf("[cellSpurs] CreateTaskset() ea=0x%08X spurs=0x%08X (real BE layout)\n", taskset_ea, spurs_ea);
    return CELL_OK;
}

s32 cellSpursCreateTaskset(CellSpurs* spurs, CellSpursTaskset* taskset,
                           u64 args, const u8* priority, u32 maxContention)
{
    return spurs_create_taskset(spurs, taskset, args, priority, maxContention,
                                CSTS_STRUCT_END);
}

s32 cellSpursCreateTasksetWithAttribute(CellSpurs* spurs,
                                        CellSpursTaskset* taskset,
                                        const CellSpursTasksetAttribute* attr)
{
    u32 attr_ea = (u32)(uintptr_t)attr;
    if (!attr_ea) return (s32)0x80410911u;
    if (attr_ea & 7u) return (s32)0x80410910u;
    if (!spurs_guest_range_valid(attr_ea, sizeof(*attr))) return (s32)0x8041090Du;
    const CellSpursTasksetAttribute* attr_h = GUEST_PTR(attr, const CellSpursTasksetAttribute*);
    u32 size = attr_h->tasksetSize;
    if (size != 0x1900u && size != 0x2900u) return (s32)0x80410902u;
    return spurs_create_taskset(spurs, taskset, attr_h->args, NULL, 0, size);
}

/* CellSpursTasksetAttribute2 (128 bytes, big-endian in guest memory):
 * +0x00 revision u32, +0x04 name char*, +0x08 args u64, +0x10 priority u8[8],
 * +0x18 maxContention u32, +0x1C enableClearLs s32, +0x20 taskNameBuffer. */
enum {
    TS2ATTR_SIZE        = 0x80,
    TS2ATTR_REVISION    = 0x00,
    TS2ATTR_ARGS        = 0x08,
    TS2ATTR_PRIORITY    = 0x10,
    TS2ATTR_MAX_CONT    = 0x18,
    TS2ATTR_NAME_BUF    = 0x20,
    SPURS_TASKSET2_SIZE = 0x2900,   /* CellSpursTaskset2 */
};

s32 _cellSpursTasksetAttribute2Initialize(u64 attr_ea, u32 revision)
{
    if (!attr_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    if (!spurs_guest_range_valid((u32)attr_ea, TS2ATTR_SIZE)) return (s32)0x8041090Du;
    memset(vm_base + (u32)attr_ea, 0, TS2ATTR_SIZE);
    vm_write32((u32)attr_ea + TS2ATTR_REVISION, revision);
    memset(vm_base + (u32)attr_ea + TS2ATTR_PRIORITY, 1, 8);
    vm_write32((u32)attr_ea + TS2ATTR_MAX_CONT, 8);
    return CELL_OK;
}

/* (spurs, CellSpursTaskset2* taskset, const CellSpursTasksetAttribute2* attr);
 * a null attr means the defaults above. */
s32 cellSpursCreateTaskset2(CellSpurs* spurs, CellSpursTaskset* taskset, u64 attr_ea)
{
    u64 args = 0;
    u32 maxContention = 8;
    if (attr_ea) {
        if (!spurs_guest_range_valid((u32)attr_ea, TS2ATTR_SIZE)) return (s32)0x8041090Du;
        args = vm_read64((u32)attr_ea + TS2ATTR_ARGS);
        maxContention = vm_read32((u32)attr_ea + TS2ATTR_MAX_CONT);
        if (vm_read32((u32)attr_ea + TS2ATTR_NAME_BUF) & 0xFu) return CELL_SPURS_TASK_ERROR_ALIGN;
    }
    if (((u32)(uintptr_t)taskset) & 0x7Fu) return CELL_SPURS_TASK_ERROR_ALIGN;
    s32 rc = spurs_create_taskset(spurs, taskset, args, NULL, maxContention, SPURS_TASKSET2_SIZE);
    if (rc == CELL_OK) {
        u32 ts_ea = (u32)(uintptr_t)taskset;
        /* Only a Taskset2 has the task exit-code array (+0x1980) that the SPU
         * side of cellSpursJoinTask2 reads; the runtime fills it on task exit
         * for the tasksets registered here. */
        extern void spu_taskset2_register(uint32_t ea);
        spu_taskset2_register(ts_ea);
        /* A Taskset2 also carries two lv2 event flags (ids at +0x1898 and
         * +0x189C), and the SPU task library refuses to create a task in a
         * taskset whose flags are 0 (CELL_SPURS_TASK_ERROR_PERM). God of War:
         * Ascension's tasks start their next phase that way, from the SPU. */
        extern int64_t sys_event_flag_create_host(uint32_t id_out, uint64_t init_pattern);
        sys_event_flag_create_host(ts_ea + CSTS_EVENT_FLAG_ID1, 0);
        sys_event_flag_create_host(ts_ea + CSTS_EVENT_FLAG_ID2, 0);
    }
    return rc;
}

s32 cellSpursDestroyTaskset(CellSpursTaskset* taskset)
{
    taskset = GUEST_PTR(taskset, CellSpursTaskset*);
    if (!taskset)
        return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    printf("[cellSpurs] DestroyTaskset()\n");
    return CELL_OK;
}

s32 cellSpursShutdownTaskset(CellSpursTaskset* taskset)
{
    taskset = GUEST_PTR(taskset, CellSpursTaskset*);
    if (!taskset)
        return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    printf("[cellSpurs] ShutdownTaskset()\n");
    return CELL_OK;
}

s32 cellSpursJoinTaskset(CellSpursTaskset* taskset)
{
    taskset = GUEST_PTR(taskset, CellSpursTaskset*);
    if (!taskset)
        return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    printf("[cellSpurs] JoinTaskset()\n");
    /* In a full implementation, wait for all tasks to complete */
    return CELL_OK;
}

s32 cellSpursTasksetAttributeInitialize(CellSpursTasksetAttribute* attr)
{
    if (!attr) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    attr = GUEST_PTR(attr, CellSpursTasksetAttribute*);
    memset(attr, 0, sizeof(CellSpursTasksetAttribute));
    attr->revision = 1;
    attr->tasksetSize = CSTS_STRUCT_END;
    return CELL_OK;
}

s32 cellSpursTasksetAttributeSetName(CellSpursTasksetAttribute* attr,
                                      const char* name)
{
    (void)name;
    if (!attr) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    return CELL_OK;
}

/* =========================================================================
 * Task
 * =====================================================================*/

/* Real SDK ABI (verified against RPCS3 cellSpurs.cpp:370):
 *   cellSpursCreateTask(taskset, taskId, elf, context, sizeContext,
 *                       CellSpursTaskLsPattern* lsPattern,
 *                       CellSpursTaskArgument*  argument)
 * -- SEVEN args (r3..r9), not six. The old 6-arg form treated r8 as an opaque
 * `attr` and never read r9 (the argument), so the task's 16-byte work-descriptor
 * argument was dropped and TaskInfo.args stayed 0. LBP's audio task DMAs its work
 * from an EA computed out of r3 = that argument (spu_0003 task main @0x17e70:
 * `wrch $ch18, f(r3.word3)`), so a zero argument makes it GET from EA 0 and
 * stall. lsPattern/argument arrive as guest EAs (generic adapter forwards r3..r10). */
s32 cellSpursCreateTask(CellSpursTaskset* taskset, CellSpursTaskId* taskId,
                        void* elf, void* context, u32 sizeContext,
                        u32 lsPattern_ea, u32 argument_ea)
{
    (void)context; (void)sizeContext;

    /* Read the 16-byte CellSpursTaskArgument + optional LS pattern from guest mem. */
    uint32_t task_arg[4] = {0,0,0,0};
    uint32_t task_lsp[4] = {0,0,0,0};
    if (argument_ea)  for (int _i=0;_i<4;_i++) task_arg[_i] = vm_read32(argument_ea + _i*4);
    if (lsPattern_ea) for (int _i=0;_i<4;_i++) task_lsp[_i] = vm_read32(lsPattern_ea + _i*4);

    /* Capture guest EAs BEFORE host translation (the real BE taskset builder + the
     * SPU DMA use guest EAs). */
    uint32_t taskset_ea = (uint32_t)(uintptr_t)taskset;
    uint32_t elf_ea     = (uint32_t)(uintptr_t)elf;
    uint32_t context_ea = (uint32_t)(uintptr_t)context;

    /* taskId/taskset are guest EAs; translate before deref. elf/context stay
     * guest EAs (handled below — elf is translated for load, context kept EA). */
    taskset = GUEST_PTR(taskset, CellSpursTaskset*);
    CellSpursTaskId* taskId_h = GUEST_PTR(taskId, CellSpursTaskId*);

    if (!taskset) {
        fprintf(stderr, "[cellSpurs] CreateTask REJECT null taskset (elf=0x%08X)\n", elf_ea);
        return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    }

    if (!g_ydkj_real_taskset_ea) { /* real-BE init flag (native ->initialized clobbered by BE layout) */
        fprintf(stderr, "[cellSpurs] CreateTask REJECT no-init (taskset=0x%08X elf=0x%08X)\n",
                taskset_ea, elf_ea);
        return CELL_SPURS_TASK_ERROR_STAT;
    }

    /* Find a free task slot IN THIS TASKSET: the first task id whose bit in the
     * taskset's enabled bitset (+0x30, 128 bits, task 0 = MSB) is clear. Task
     * exit clears that bit (spu_taskset_task_exited), so ids recycle the way
     * real SPURS recycles them. The old scan of the global s_tasks[] never
     * freed a slot unless the task was joined; Havok creates a task per step
     * and never joins, so after 128 steps CreateTask failed and the physics
     * step waited forever for a task that was never started.
     * ponytail: s_tasks[] is shared by every taskset and now only records the
     * last task per slot id -- enough for JoinTask2's lookup; key it by
     * (taskset, id) if a title joins tasks in two tasksets at once. */
    /* The search and the enabled bit are one atomic step: a task exiting between
     * a plain read and the later bit set got its enabled bit back with no task
     * behind it, so cellSpursJoinTask2 on that id never returned. */
    u32 free_slot = spurs_taskset_take_slot(taskset_ea, CELL_SPURS_MAX_TASK);
    if (free_slot < CELL_SPURS_MAX_TASK) {
        u32 i = free_slot;
        {
            s_tasks[i].in_use = 1;
            s_tasks[i].id = s_next_task_id++;
            s_tasks[i].active = 1;
            s_tasks[i].completed = 0;
            s_tasks[i].exitCode = 0;
            s_tasks[i].entryPoint = elf;

            /* The guest reads this out-param BIG-ENDIAN, and a native store
             * put it in host order: task 1 came back to the game as 0x01000000,
             * which it then handed to _cellSpursSendSignal. No task by that id
             * exists, the signal was dropped, and the SPU task sat in
             * WAIT_SIGNAL while the PPU waited on the event flag it would have
             * set -- a two-sided deadlock from one missing byte swap.
             *
             * Hand back the SLOT INDEX, not the global counter: `i` is what
             * spurs_taskset_add_task() sets as the taskset's bitset bit and
             * what spu_taskset_signal_task() looks up, so the id the guest
             * signals with has to be the same number. */
            if (taskId) vm_write32((u32)(uintptr_t)taskId, i);
            (void)taskId_h;

            /* Register the task in the REAL BE taskset: writes task_info[slot]
             * (args/elf/context/ls_pattern) + sets enabled+ready bits so the PM's
             * SELECT_TASK picks it. Slot index i = the SPURS taskId (bitset bit). */
            { extern void spu_taskset_mark_running(uint32_t, uint32_t);
              spu_taskset_mark_running(taskset_ea, i); }
            { extern void spu_taskset2_set_exit(uint32_t, uint32_t, int, uint32_t);
              spu_taskset2_set_exit(taskset_ea, i, 0, 0); }   /* fresh entry for a recycled id */
            spurs_taskset_add_task(taskset_ea, i, (uint64_t)elf_ea,
                                   (uint64_t)context_ea, task_arg, task_lsp);
            /* Bridge to the image-22 dispatch so build_context uses this taskset+task. */
            g_ydkj_real_taskset_ea = taskset_ea;
            g_ydkj_real_taskid     = i;

            { static int _n = 0; if (PS3_LOG_FIRST(_n, 400))   /* mnc: the first ones only */
            printf("[cellSpurs] CreateTask(id=%u, entry=%p, arg=%08X %08X %08X %08X"
                   " ctx=0x%08X lsp=%08X %08X %08X %08X)\n",
                   s_tasks[i].id, elf, task_arg[0], task_arg[1], task_arg[2], task_arg[3],
                   context_ea, task_lsp[0], task_lsp[1], task_lsp[2], task_lsp[3]); }

            /* One-shot: dump the memory the task argument points at, to find the
             * pointer that reads back 0 (the task GETs from EA 0 -> some field of
             * its work descriptor is null in our run). Each of the 4 arg words that
             * looks like a valid guest EA gets 64 bytes dumped as BE u32s. */
            if (getenv("SPURS_TASKSET_TRACE")) {
                for (int a = 0; a < 4; a++) {
                    uint32_t p = task_arg[a];
                    if (p < 0x10000 || p >= 0x50000000u) continue;   /* not a plausible EA */
                    fprintf(stderr, "[argdump] arg[%d]=0x%08X ->", a, p);
                    for (int o = 0; o < 64; o += 4)
                        fprintf(stderr, " %08X", vm_read32(p + o));
                    fprintf(stderr, "\n");
                }
                /* Full heap object (arg[2], the audio engine object): the count the
                 * PPU validated is at +0xC8 (16-aligned, <=0x160 = stream count); the
                 * task's per-stream buffer pointers live at +0x124 (=arg[1]). Dump
                 * +0x00..+0x160 so we can see: 0 streams (task should yield) vs N
                 * streams with null data buffers (fill gap). */
                uint32_t ho = task_arg[2];
                if (ho >= 0x10000 && ho < 0x50000000u) {
                    fprintf(stderr, "[heapobj] 0x%08X count@+0xC8=0x%08X\n", ho, vm_read32(ho + 0xC8));
                    for (int o = 0; o < 0x160; o += 16)
                        fprintf(stderr, "  +%03X: %08X %08X %08X %08X\n", o,
                                vm_read32(ho+o), vm_read32(ho+o+4), vm_read32(ho+o+8), vm_read32(ho+o+12));
                }
                /* The descriptor block the SPU task actually DMAs + reads its buffer
                 * pointers from: v10[336..] at v10+1344 = arg[3]-64 (arg[3]=v10+1408).
                 * v10[344]=a1[141], v10[345]=a1[140] (the FMOD DSP buffers). If those
                 * words are 0 here, they are the null source (task GETs from EA 0). */
                uint32_t d = task_arg[3];
                if (d >= 0x10040 && d < 0x50000000u) {
                    uint32_t db = d - 64;   /* 0x0094F6C0 = v10+1344 */
                    fprintf(stderr, "[descblk] v10+1344=0x%08X (a1[141]@+0x20, a1[140]@+0x24):\n", db);
                    for (int o = 0; o < 0x40; o += 16)
                        fprintf(stderr, "  +%02X: %08X %08X %08X %08X\n", o,
                                vm_read32(db+o), vm_read32(db+o+4), vm_read32(db+o+8), vm_read32(db+o+12));
                }
                /* a1 (the FMOD object) = taskId_ea - 628 (sub_48420C passes the taskId
                 * out-param as (_DWORD)a1+628 for task 0). a1[140]/a1[141] (= a1+0x230/
                 * +0x234) are the null DSP-buffer fields. Log the EAs so the next run
                 * can YDKJ_WWATCH=<a1+0x230> to catch who should write it (or prove no
                 * one does). Only for task 0 (offset 628); task 1 uses +688. */
                uint32_t a1 = (uint32_t)(uintptr_t)taskId - 628u;
                if (a1 < 0x50000000u)
                    fprintf(stderr, "[a1obj] a1=0x%08X  a1+0x230(dsp0)=0x%08X val=0x%08X  "
                            "a1+0x234(dsp1)=0x%08X val=0x%08X\n", a1,
                            a1+0x230, vm_read32(a1+0x230), a1+0x234, vm_read32(a1+0x234));
                fflush(stderr);
            }

            /* Run the task's SPU program if a lifted build is registered for it.
             * The registry maps the task ELF (by content fingerprint) to its
             * pre-lifted native entry; dispatch loads the ELF into a local store
             * and runs it with the task arg in r3. INERT until the title
             * registers its lifted SPU set: an unregistered image MISSes and
             * returns 0, preserving the prior "track only" behaviour.
             *
             * NOTE: dispatch is synchronous (runs to completion inline). That
             * suits create+join task patterns; a workload/taskset whose SPU job
             * waits on concurrent PPU-side signals will want the async lv2
             * SPU-thread path instead — wired when a title exercises it. */
            if (elf) {
                /* elf/context are guest effective addresses; translate the image
                 * pointer to host memory for fingerprint+load, but keep context
                 * as the guest EA (the SPU job's DMA uses guest EAs / r3). */
                const uint8_t* host_elf = GUEST_PTR(elf, const uint8_t*);
                size_t sz = spu_elf_image_size(host_elf, 2u * 1024 * 1024);
                if (sz)
                    /* Async: SPURS tasks are persistent workers — running them
                     * inline would block this PPU thread forever (deadlock). */
                    spu_workload_dispatch_async(host_elf, (uint32_t)sz,
                                                (uint32_t)(uintptr_t)context);
            }
            return CELL_OK;
        }
    }

    fprintf(stderr, "[cellSpurs] CreateTask: taskset 0x%08X has no free task id (all 128 enabled)\n",
            taskset_ea);
    return CELL_SPURS_TASK_ERROR_NOMEM;
}

/* The SDK's versioned task-attribute initializer. ABI (8 GPR args):
 *   r3=attr r4=revision r5=sdkVersion r6=eaElf r7=eaContext r8=sizeContext
 *   r9=lsPattern r10=argument
 * Stash the task ELF EA + context so cellSpursCreateTaskWithAttribute can
 * dispatch the SPU job. */
s32 _cellSpursTaskAttributeInitialize(CellSpursTaskAttribute* attr, u32 revision,
                                      u32 sdkVersion, u64 eaElf, u64 eaContext,
                                      u32 sizeContext, const void* lsPattern,
                                      const void* argument)
{
    (void)sdkVersion;
    if (!attr) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    attr = GUEST_PTR(attr, CellSpursTaskAttribute*);
    memset(attr, 0, sizeof(CellSpursTaskAttribute));
    attr->revision    = revision;
    attr->sizeContext = sizeContext;
    attr->eaContext   = eaContext;
    attr->eaElf       = eaElf;
    /* lsPattern/argument are guest EAs of 16-byte blocks; carry them so
     * CreateTaskWithAttribute writes them into the TaskInfo. The SPU task
     * library refuses blocking waits for a task whose argument is zero or
     * whose lsPattern doesn't cover its stack (0x8041090F). */
    attr->lsPattern_ea = (u32)(uintptr_t)lsPattern;
    attr->argument_ea  = (u32)(uintptr_t)argument;

    /* SPURS_TASKATTR_R8: some callers use a SIX-argument form, passing only
     * r3..r8 -- r9/r10 then hold caller leftovers, not arguments. YDKJ is one:
     * func_00331DA4 sets r3..r8 and nothing else, so our 8-parameter prototype
     * reads lsPattern=r9 (a size, 0x0003D400) and argument=r10 (0x2E, the ASCII
     * terminator its hex-string parser stopped on). r8 is the real 16-byte
     * CellSpursTaskArgument -- proven by its contents matching the quadword the
     * SPU task later receives in r3. A zero/garbage argument makes the SPU task
     * library refuse every blocking wait (0x8041090F), which is exactly how the
     * CRI tasks end up parked in WAIT_SIGNAL forever.
     * CONFIRMED by a second, independently lifted title: Jackbox Party Pack
     * calls the same NID with the same shape -- r3=attr, r4=1, r5=0x00330000,
     * r6=eaElf, r7=sp+0x180, r8=sp+0x170 (two adjacent 16-byte blocks), and
     * r9/r10 never written. Two unrelated callers agreeing settles it, so this
     * is now the default; SPURS_TASKATTR_LEGACY=1 restores the old 8-arg read. */
    { static int s_r8 = -1;
      if (s_r8 < 0) s_r8 = getenv("SPURS_TASKATTR_LEGACY") ? 0 : 1;
      if (s_r8) {
          attr->argument_ea  = (u32)sizeContext;   /* r8 */
          attr->lsPattern_ea = 0;                  /* r9 was a leftover */
          printf("[cellSpurs] TaskAttr R8-form: argument_ea=0x%08X (was 0x%08X)\n",
                 attr->argument_ea, (u32)(uintptr_t)argument);
      } }
    /* SPURS_TASKATTR_DESC: a THIRD caller shape, found in Saints Row 2. Its
     * taskset builder (func_009F56E0) does not pass eaContext/sizeContext/
     * lsPattern as separate arguments at all -- r7 points at a 3-word
     * DESCRIPTOR it fills immediately before the call, and r8 is the argument:
     *
     *   009F58D0  addi r7, r1, 128     ; r7 = sp+0x80  -> the descriptor
     *   009F58D4  addi r8, r1, 176     ; r8 = sp+0xB0  -> CellSpursTaskArgument
     *   009F58E8  stw  r9,  0x80(r1)   ;   [0] context EA
     *   009F58EC  stw  r11, 0x84(r1)   ;   [1] context size, straight out of
     *                                  ;       cellSpursTaskGetContextSaveAreaSize
     *   009F58F0  stw  r25, 0x88(r1)   ;   [2] CellSpursTaskLsPattern*
     *
     * Read the 8-argument way, sizeContext comes out as r8 -- a STACK ADDRESS,
     * not a size (the log shows szctx=267382952 = 0x0FEFF0A8) -- and lsPattern
     * comes out of r9, which this caller never sets, so it is 0. Those are
     * exactly the conditions the SPU task library refuses to run a blocking
     * task under, and the tasks then park in WAIT_SIGNAL forever doing 0 ms of
     * work apiece, which is the symptom this title shows. Off by default: the
     * R8-form above is right for YDKJ and Jackbox and they are unaffected. */
    /* Auto-detect the descriptor form for the six-argument callers that pass
     * r8 = 0. MLB The Show 16's Bink task is one: r7 = a three-word descriptor
     * on the PPU stack, r8 = 0. The R8 branch above then leaves sizeContext
     * and lsPattern zero, which the SPU task library cannot run a blocking
     * wait with -- the Bink SPU task parks in WAIT_SIGNAL (live log:
     * `TaskAttr R8-form: argument_ea=0x00000000`, `szctx=0 lsp=0`) and no
     * movie ever decodes. Only r8 == 0 is treated as a candidate, so the
     * YDKJ/Jackbox R8 form (r8 = CellSpursTaskArgument*) is untouched; the
     * descriptor words are validated before use so a genuine zero-size
     * six-argument context is not misread. SPURS_TASKATTR_DESC forces the
     * old always-descriptor behaviour for other callers (Saints Row 2). */
    { static int s_desc = -1;
      if (s_desc < 0) s_desc = getenv("SPURS_TASKATTR_DESC") ? 1 : 0;
      int desc_auto = 0;
      if (!s_desc && sizeContext == 0 && eaContext != 0) {
          uint32_t d = (uint32_t)eaContext;          /* r7 */
          extern u32 ppu_vm_size;
          if (d >= 0x10000u && d < 0x30000000u &&
              (!ppu_vm_size || (uint64_t)d + 12 <= ppu_vm_size)) {
              /* Heap EAs here are 0x10..0x2F (e.g. 0x16xxxxxx), not < 0x10000000.
               * d[2] (lsPattern) is allowed to be 0: spurs_pm_build_context
               * installs a full-coverage pattern for every task anyway. */
              uint32_t c = vm_read32(d), sz = vm_read32(d + 4), lsp = vm_read32(d + 8);
              if (c >= 0x10000u && c < 0x30000000u && sz >= 0x100u && sz <= 0x100000u &&
                  (lsp == 0 || (lsp >= 0x10000u && lsp < 0x30000000u)))
                  desc_auto = 1;
          }
      }
      if (s_desc || desc_auto) {
          uint32_t d = (uint32_t)eaContext;          /* r7 */
          attr->eaContext    = vm_read32(d + 0);
          attr->sizeContext  = vm_read32(d + 4);
          attr->lsPattern_ea = vm_read32(d + 8);
          attr->argument_ea  = (u32)sizeContext;     /* r8 */
          printf("[cellSpurs] TaskAttr DESC-form%s: desc=0x%08X -> ctx=0x%08X size=%u lsp=0x%08X arg=0x%08X\n",
                 s_desc ? "" : " (auto)", d, (u32)attr->eaContext, attr->sizeContext,
                 attr->lsPattern_ea, attr->argument_ea);
      } }
    printf("[cellSpurs] _TaskAttributeInitialize(eaElf=0x%08X ctx=0x%08X szctx=%u lsp=0x%08X arg=0x%08X)\n",
           (u32)eaElf, (u32)attr->eaContext, attr->sizeContext,
           attr->lsPattern_ea, attr->argument_ea);
    return CELL_OK;
}

/* Create a task from a pre-initialized attribute (carries ELF EA + context).
 * Forwards to cellSpursCreateTask, which translates taskset/taskId and runs the
 * SPU image through spu_workload_dispatch. */
s32 cellSpursCreateTaskWithAttribute(CellSpursTaskset* taskset,
                                     CellSpursTaskId* taskId,
                                     CellSpursTaskAttribute* attr)
{
    if (!attr) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    CellSpursTaskAttribute* attr_h = GUEST_PTR(attr, CellSpursTaskAttribute*);
    /* Dump the raw attribute: our struct doesn't model lsPattern/argument, and
     * a wait-capable task NEEDS its context size + ls pattern carried through
     * (a no-context task may not block -- SPU task-lib waits then fail with
     * ERROR_STAT). Learn the real field offsets from the bytes. */
    { uint32_t aea = (uint32_t)(uintptr_t)attr;
      static int _n = 0; if (PS3_LOG_FIRST(_n, 6)) {
        fprintf(stderr, "[cellSpurs] CreateTaskWithAttr attr=0x%08X raw:", aea);
        for (int o = 0; o < 0x40; o += 4) fprintf(stderr, " %08X", vm_read32(aea + o));
        fprintf(stderr, "\n"); } }
    /* taskset/taskId forwarded raw (callee translates); elf/context are guest
     * EAs, as are lsPattern/argument (stored by _cellSpursTaskAttributeInitialize;
     * dropping them left the TaskInfo with a zero argument + zero lsPattern and
     * the SPU task library then refuses every blocking wait with 0x8041090F --
     * LBP's binkspu movie-IO task spun forever on that). */
    return cellSpursCreateTask(taskset, taskId,
                               (void*)(uintptr_t)(u32)attr_h->eaElf,
                               (void*)(uintptr_t)(u32)attr_h->eaContext,
                               attr_h->sizeContext,
                               attr_h->lsPattern_ea, attr_h->argument_ea);
}

/* CellSpursTaskAttribute2 (256 bytes, big-endian in guest memory):
 * +0x00 revision u32, +0x04 sizeContext u32, +0x08 eaContext u64,
 * +0x10 lsPattern (16 bytes), +0x20 name char*. */
enum {
    TASK2ATTR_REVISION = 0x00,
    TASK2ATTR_SIZE_CTX = 0x04,
    TASK2ATTR_EA_CTX   = 0x08,
    TASK2ATTR_LS_PAT   = 0x10,
    TASK2ATTR_NAME     = 0x20,
};

s32 _cellSpursTaskAttribute2Initialize(u64 attr_ea, u32 revision)
{
    if (!attr_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    if (!spurs_guest_range_valid((u32)attr_ea, 0x24)) return (s32)0x8041090Du;
    vm_write32((u32)attr_ea + TASK2ATTR_REVISION, revision);
    vm_write32((u32)attr_ea + TASK2ATTR_SIZE_CTX, 0);
    vm_write64((u32)attr_ea + TASK2ATTR_EA_CTX, 0);
    memset(vm_base + (u32)attr_ea + TASK2ATTR_LS_PAT, 0, 16);
    vm_write32((u32)attr_ea + TASK2ATTR_NAME, 0);
    return CELL_OK;
}

/* (CellSpursTaskset2* taskset, CellSpursTaskId* id, const void* elf,
 *  const CellSpursTaskArgument* argument, const CellSpursTaskAttribute2* attr)
 *
 * Creates and starts the task like cellSpursCreateTask, with the context and
 * LS pattern taken from the attribute. No signal goes with it: God of War:
 * Ascension's post-process tasks wait for one from the job that hands them a
 * frame, and a signal at creation made each run a batch from an empty control
 * block and write its label to EA 0. */
s32 cellSpursCreateTask2(CellSpursTaskset* taskset, u64 id_ea, u64 elf_ea,
                         u64 argument_ea, u64 attr_ea)
{
    if (!taskset || !id_ea || !elf_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    u32 context_ea = 0, size_context = 0, ls_pattern_ea = 0;
    if (attr_ea) {
        if (!spurs_guest_range_valid((u32)attr_ea, 0x24)) return (s32)0x8041090Du;
        size_context  = vm_read32((u32)attr_ea + TASK2ATTR_SIZE_CTX);
        context_ea    = (u32)vm_read64((u32)attr_ea + TASK2ATTR_EA_CTX);
        ls_pattern_ea = (u32)attr_ea + TASK2ATTR_LS_PAT;
    }
    s32 rc = cellSpursCreateTask(taskset, (CellSpursTaskId*)(uintptr_t)(u32)id_ea,
                                 (void*)(uintptr_t)(u32)elf_ea,
                                 (void*)(uintptr_t)context_ea, size_context,
                                 ls_pattern_ea, (u32)argument_ea);
    return rc;
}

/* The SDK's versioned taskset-attribute initializer. Only argTaskset and the
 * size are carried to creation: the taskset argument reaches every task in r4,
 * and a task that reads its setup through it (MLB The Show 16's Bink task DMAs
 * its event flag address from there) otherwise gets 0. */
s32 _cellSpursTasksetAttributeInitialize(CellSpursTasksetAttribute* attr,
                                         u32 revision, u32 sdkVersion, u64 argTaskset,
                                         u64 priority, u32 maxContention)
{
    (void)sdkVersion; (void)priority; (void)maxContention;
    if (!attr) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    attr = GUEST_PTR(attr, CellSpursTasksetAttribute*);
    memset(attr, 0, sizeof(CellSpursTasksetAttribute));
    attr->revision = revision ? revision : 1;
    attr->args = argTaskset;
    attr->tasksetSize = CSTS_STRUCT_END;
    printf("[cellSpurs] _TasksetAttributeInitialize(rev=%u)\n", revision);
    return CELL_OK;
}

s32 cellSpursJoinTask(CellSpursTaskset* taskset, CellSpursTaskId taskId,
                      s32* exitCode)
{
    (void)taskset;
    s32* exitCode_h = GUEST_PTR(exitCode, s32*);

    printf("[cellSpurs] JoinTask(id=%u)\n", taskId);

    /* Find the task and mark as completed */
    for (u32 i = 0; i < CELL_SPURS_MAX_TASK; i++) {
        if (s_tasks[i].in_use && s_tasks[i].id == taskId) {
            s_tasks[i].completed = 1;
            s_tasks[i].active = 0;
            if (exitCode_h)
                *exitCode_h = s_tasks[i].exitCode;
            s_tasks[i].in_use = 0;
            return CELL_OK;
        }
    }

    return CELL_SPURS_TASK_ERROR_SRCH;
}

s32 cellSpursSendSignal(CellSpursTaskset* taskset, CellSpursTaskId taskId)
{
    /* Capture the guest taskset EA before host translation -- the WAIT_SIGNAL
     * waiter (spu_taskset_wait_signal) keys on the guest EA + taskId. */
    uint32_t taskset_ea = (uint32_t)(uintptr_t)taskset;

    printf("[cellSpurs] SendSignal(taskset=0x%08X id=%u)\n", taskset_ea, taskId);

    /* Deliver the signal for real: set the task's bit in the guest taskset's
     * SIGNALLED bitset and wake its blocked host thread. (Was a documented
     * no-op from the pre-SPU-execution era -- a dropped signal deadlocked any
     * task parked in WAIT_SIGNAL waiting for it.) */
    if (taskset_ea) spu_taskset_signal_task(taskset_ea, taskId);
    return CELL_OK;
}

s32 cellSpursTaskAttributeInitialize(CellSpursTaskAttribute* attr)
{
    if (!attr) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    attr = GUEST_PTR(attr, CellSpursTaskAttribute*);
    memset(attr, 0, sizeof(CellSpursTaskAttribute));
    attr->revision = 1;
    return CELL_OK;
}

/* NID: 0x34552FA6. Initialization only; task attachment and completion are
 * separate APIs. Use the firmware's task-domain errors here rather than the
 * legacy module-wide error aliases in cellSpurs.h. */
s32 cellSpursTaskExitCodeInitialize(CellSpursTaskExitCode* exitCode)
{
    u32 ea = (u32)(uintptr_t)exitCode;
    if (!ea) return (s32)0x80410911u;
    if (ea & 0x7Fu) return (s32)0x80410910u;

    /* A zero size denotes the existing fully backed 32-bit VM convention.
     * Native-VA ports may have a null base with a nonzero mapped size. Check
     * before forming a host address, so malformed EAs cannot wrap or write
     * outside a bounded arena. FAULT is a host-backing safety failure. */
    extern u32 ppu_vm_size;
    u64 end = (u64)ea + 0x80u;
    uintptr_t base = (uintptr_t)vm_base;
    if ((!vm_base && !ppu_vm_size) ||
        end > 0x100000000ull ||
        (ppu_vm_size && end > ppu_vm_size) ||
        base > UINTPTR_MAX - ea || base + ea > UINTPTR_MAX - 0x7Fu)
        return (s32)0x8041090Du;

    memset((void*)(base + ea), 0, 0x80u);
    return CELL_OK;
}

/* =========================================================================
 * Workload
 * =====================================================================*/

s32 cellSpursAddWorkload(CellSpurs* spurs, CellSpursWorkloadId* wid,
                         const void* pm, u32 sizePm, u64 data,
                         const u8* priority, u32 minContention,
                         u32 maxContention)
{
    if (!spurs || !wid)
        return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    maxContention = spurs_clamp_contention(maxContention);
    /* spurs/wid/priority are guest EAs; pm stays a guest EA (it's the SPU
     * program address consumed later by the workload dispatch). */
    uint32_t spurs_ea = (uint32_t)(uintptr_t)spurs;
    struct SpursInst* si;
    s32 lock_rc = spurs_api_lock(spurs_ea, &si);
    if (lock_rc) return lock_rc;
    const u8* priority_h = GUEST_PTR(priority, const u8*);


    const u32 nwid = si->is2 ? SPURS_MAX_WID : 16u;
    for (u32 i = 0; i < nwid; i++) {
        if (!s_workloads[i].in_use) {
            spurs_scheduler_forget(i);
            si->idle[i] = 0;
            spu_lockline_lock();
            __atomic_store_n(&si->line_seen_valid, 0, __ATOMIC_RELEASE);   /* mnc: see spurs_line_committed */
            vm_base[spurs_ea + wkl_ready_off(i)] = 0;
            wkl_count_set(spurs_ea, SPURS_WKL_CURCONT, i, si->is2, 0);
            ef_w16(spurs_ea + wkl_signal_off(i),
                   (u16)(vm_read16(spurs_ea + wkl_signal_off(i)) & ~wkl_signal_bit(i)));
            ef_line_end(spurs_ea);
            s_workloads[i].in_use = 1;
            s_workloads[i].pm = pm;
            s_workloads[i].sizePm = sizePm;
            s_workloads[i].data = data;
            s_workloads[i].spurs_ea = spurs_ea;
            s_workloads[i].minContention = minContention;
            s_workloads[i].maxContention = maxContention;
            s_workloads[i].readyCount = 0;

            if (priority_h)
                memcpy(s_workloads[i].priority, priority_h, CELL_SPURS_MAX_SPU);
            else
                memset(s_workloads[i].priority, 1, CELL_SPURS_MAX_SPU);

            /* Publish the workload in the REAL BE instance so the game's
             * inlined kernel protocol (readyCount stores, signal bits, state
             * reads) and the policy module's own instance DMAs see it. */
            u32 info = spurs_ea + wkl_info_off(i);
            vm_write64(info + 0x00, (u64)(uintptr_t)pm);        /* addr */
            vm_write64(info + 0x08, data);                       /* arg  */
            vm_write32(info + 0x10, sizePm);                     /* size */
            vm_write32(info + 0x14, i << 24);                    /* uniqueId */
            for (int b = 0; b < 8; b++)
                *(vm_base + info + 0x18 + b) = priority_h ? priority_h[b] : 1;
            *(vm_base + spurs_ea + wkl_state_off(i)) = 2;        /* runnable */
            if (i < 16)   /* minimum contention has no second set */
                *(vm_base + spurs_ea + SPURS_WKL_MINCONT + i) = (u8)(minContention ? minContention : 1);
            wkl_count_set(spurs_ea, SPURS_WKL_MAXCONT, i, si->is2, maxContention ? maxContention : 1);
            vm_write32(spurs_ea + SPURS_WKL_ENABLED,
                       vm_read32(spurs_ea + SPURS_WKL_ENABLED) | (0x80000000u >> i));
            *(vm_base + spurs_ea + SPURS_SYSSRV_MSG) = 0xFF;

            /* wid out-param is guest BE */
            vm_write32((u32)(uintptr_t)wid, i);
            printf("[cellSpurs] AddWorkload(wid=%u, pm=%p, size=%u)\n",
                   i, pm, sizePm);
            spurs_api_unlock(si);
            return CELL_OK;
        }
    }

    spurs_api_unlock(si);
    return CELL_SPURS_CORE_ERROR_NOMEM;
}

/* Real (BE) CellSpursWorkloadAttribute offsets (libspurs layout; the game's
 * inlined SDK code writes the struct directly in guest memory, so it must be
 * read back big-endian at these offsets -- never through a native host struct
 * (see the BIG-ENDIAN WARNING in spurs_taskset.h). */
enum {
    WKATTR_REVISION   = 0x00,   /* be u32 */
    WKATTR_SDKVERSION = 0x04,   /* be u32 */
    WKATTR_PM         = 0x08,   /* be u32: policy-module image EA */
    WKATTR_SIZE       = 0x0C,   /* be u32: policy-module size */
    WKATTR_DATA       = 0x10,   /* be u64: workload data (jobchain/queue EA) */
    WKATTR_PRIORITY   = 0x18,   /* u8[8] */
    WKATTR_MIN_CONT   = 0x20,   /* be u32 */
    WKATTR_MAX_CONT   = 0x24,   /* be u32 */
    WKATTR_NAME_CLASS = 0x28,   /* be u32: char* EA */
    WKATTR_NAME_INST  = 0x2C,   /* be u32: char* EA */
    WKATTR_HOOK       = 0x30,   /* be u32 */
    WKATTR_HOOK_ARG   = 0x34,   /* be u32 */
};

static volatile u32 s_pmwatch_ea = 0, s_pmwatch_sz = 0;
static DWORD WINAPI pm_write_watch(LPVOID unused)
{
    (void)unused;
    u32 ea = s_pmwatch_ea, sz = s_pmwatch_sz;
    u32 last_exe = vm_read32(ea + 0xAF4), last_hot = vm_read32(ea + 0x7E4); /* 0x14f4, 0x11e4 */
    for (int t = 0; t < 6000; t++) {          /* ~60s at 10ms */
        u32 exe = vm_read32(ea + 0xAF4), hot = vm_read32(ea + 0x7E4);
        if ((exe != last_exe && exe != 0) || (hot != last_hot && hot != 0xFFFFFFFFu)) {
            fprintf(stderr, "[pm-watch] PM ASSEMBLED at ~%dms: exe@0x14f4 %08X->%08X hot@0x11e4 %08X->%08X\n",
                    t * 10, last_exe, exe, last_hot, hot);
            FILE* pf = fopen("lbp_spu/pm_wwsjob_complete.bin", "wb");
            if (pf) { fwrite(vm_base + ea, 1, sz, pf); fclose(pf);
                fprintf(stderr, "[pm-watch] wrote lbp_spu/pm_wwsjob_complete.bin (0x%X bytes)\n", sz); }
            return 0;
        }
        Sleep(10);
    }
    fprintf(stderr, "[pm-watch] PM NEVER assembled in 60s (exe@0x14f4=%08X hot@0x11e4=%08X) "
            "-> assembly is HLE'd/external\n", vm_read32(ea + 0xAF4), vm_read32(ea + 0x7E4));
    return 0;
}

s32 cellSpursAddWorkloadWithAttribute(CellSpurs* spurs,
                                       CellSpursWorkloadId* wid,
                                       const CellSpursWorkloadAttribute* attr)
{
    if (!attr) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    uint32_t attr_ea = (uint32_t)(uintptr_t)attr;

    /* Decode the REAL BE attribute from guest memory. */
    u32 pm_ea = vm_read32(attr_ea + WKATTR_PM);
    u32 pm_sz = vm_read32(attr_ea + WKATTR_SIZE);
    u64 data  = vm_read64(attr_ea + WKATTR_DATA);
    u32 minc  = vm_read32(attr_ea + WKATTR_MIN_CONT);
    u32 maxc  = vm_read32(attr_ea + WKATTR_MAX_CONT);
    u32 nmcls = vm_read32(attr_ea + WKATTR_NAME_CLASS);
    u32 nmins = vm_read32(attr_ea + WKATTR_NAME_INST);

    {   /* Layout ground truth: dump the raw attr words for the first few calls
         * (if the decode above prints nonsense, these bytes are the arbiter). */
        static int _n = 0;
        if (_n < 3) {
            printf("[cellSpurs] AddWorkloadWA attr=0x%08X raw:", attr_ea);
            for (int o = 0; o < 0x40; o += 4) {
                if ((o & 15) == 0) printf("\n    +%02X:", o);
                printf(" %08X", vm_read32(attr_ea + o));
            }
            printf("\n");
        } else if (_n == 3) {
            printf("[cellSpurs] AddWorkloadWA raw dumps suppressed from here\n");
        }
        printf("[cellSpurs] AddWorkloadWA: pm=0x%08X size=%u data=0x%016llX minC=%u maxC=%u name=%s/%s\n",
               pm_ea, pm_sz, (unsigned long long)data, minc, maxc,
               nmcls ? (const char*)(vm_base + nmcls) : "-",
               nmins ? (const char*)(vm_base + nmins) : "-");
        if (_n == 0 && pm_ea && pm_ea < 0x10000000u) {
            printf("[cellSpurs] PM@0x%08X first 96B:", pm_ea);
            for (int o = 0; o < 96; o += 4) {
                if ((o & 15) == 0) printf("\n    +%02X:", o);
                printf(" %08X", vm_read32(pm_ea + o));
            }
            printf("\n");
        }
        /* PM-COMPLETENESS PROBE (SPURS_PM_DUMP): the wwsjob job-manager PM is
         * ASSEMBLED at runtime -- the embedded ELF (LS 0xA00) has zero HOLES at
         * LS 0xAEE..0x11B0 and the executeStage lives at LS 0x14f4, both filled
         * by SPURS setup. Report whether OUR runtime's PM has that code or the
         * holes, and (once) write the whole image out so we can re-lift it. */
        if (getenv("SPURS_PM_DUMP") && pm_ea && pm_sz >= 0x2200 && pm_sz <= 0x4000) {
            u32 exe = vm_read32(pm_ea + 0xAF4);          /* LS 0x14f4 executeStage */
            int zeros = 0; for (u32 o = 0xEE; o < 0x7B0; o += 4)
                if (vm_read32(pm_ea + o) == 0) zeros += 4;
            fprintf(stderr, "[pm-dump] wid-PM ea=0x%08X sz=0x%X exe@+0xAF4=%08X (want 24F880ED) "
                    "holeZeros=%d/1730 -> %s\n", pm_ea, pm_sz, exe, zeros,
                    (exe == 0x24F880EDu ? "COMPLETE (we assemble it)"
                                        : zeros > 1000 ? "HOLEY (assembly skipped)" : "PARTIAL"));
            static int _dumped = 0;
            if (!_dumped) { _dumped = 1;
                FILE* pf = fopen("lbp_spu/pm_wwsjob_runtime.bin", "wb");
                if (pf) { fwrite(vm_base + pm_ea, 1, pm_sz, pf); fclose(pf);
                    fprintf(stderr, "[pm-dump] wrote lbp_spu/pm_wwsjob_runtime.bin (0x%X bytes)\n", pm_sz); }
                /* WRITE-WATCH: spawn a poller that reports if/when the PM's
                 * placeholder hot-loop (LS 0x11e4, currently 0xFFFFFFFF) and
                 * executeStage (LS 0x14f4, currently 0) get real code written by
                 * PPU code at runtime -> tells us whether our recompiled game
                 * assembles the PM (dump it) or the assembly is HLE'd away. */
                s_pmwatch_ea = pm_ea; s_pmwatch_sz = pm_sz;
                CreateThread(NULL, 1u << 18, pm_write_watch, NULL, 0, NULL);
            }
        }
        _n++;
    }

    /* Forward the BE-decoded values (priority as guest EA of the 8-byte table). */
    return cellSpursAddWorkload(spurs, wid, (const void*)(uintptr_t)pm_ea,
                               pm_sz, data,
                               (const u8*)(uintptr_t)(attr_ea + WKATTR_PRIORITY),
                               minc, maxc);
}

/* cellSpursGetWorkloadFlag(spurs, CellSpursWorkloadFlag** flag): the flag the
 * PPU stores 0 into to make the receiver workload ready. */
s32 cellSpursGetWorkloadFlag(u64 spurs_ea, u64 flag_pp)
{
    if (!spurs_ea || !flag_pp) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    vm_write32((u32)flag_pp, (u32)spurs_ea + SPURS_WKL_FLAG);
    return CELL_OK;
}

/* _cellSpursWorkloadFlagReceiver(spurs, wid, is_set): name (or stop naming)
 * the workload a raised flag makes ready. One receiver at a time. */
s32 _cellSpursWorkloadFlagReceiver(u64 spurs_ea, u32 wid, u32 is_set)
{
    u32 ea = (u32)spurs_ea;
    if (!ea) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    if (ea & 0x7Fu) return CELL_SPURS_CORE_ERROR_ALIGN;
    const struct SpursInst* si = spurs_inst_find(ea);
    if (wid >= (si && si->is2 ? SPURS_MAX_WID : 16u)) return CELL_SPURS_CORE_ERROR_INVAL;
    if (!(vm_read32(ea + SPURS_WKL_ENABLED) & (0x80000000u >> wid)))
        return CELL_SPURS_CORE_ERROR_SRCH;
    s32 rc = CELL_OK;
    spu_lockline_lock();
    u8 receiver = vm_read8(ea + SPURS_WKL_FLAG_RECV);
    if (is_set ? receiver != 0xFF : receiver != wid) {
        rc = is_set ? CELL_SPURS_CORE_ERROR_BUSY : CELL_SPURS_CORE_ERROR_PERM;
    } else {
        ef_w32(ea + SPURS_WKL_FLAG_WORD, 0xFFFFFFFFu);
        *(vm_base + ea + SPURS_WKL_FLAG_RECV) = is_set ? (u8)wid : 0xFF;
    }
    ef_line_end(ea);
    printf("[cellSpurs] WorkloadFlagReceiver(spurs=0x%08X wid=%u set=%u) -> 0x%08X\n",
           ea, wid, is_set, (u32)rc);
    return rc;
}

/* The SDK-versioned workload-attribute initializer (the import the game links;
 * NID differs from the non-underscore inline wrapper). Args arrive raw in
 * r3..r10; writes the REAL BE layout so AddWorkloadWithAttribute round-trips. */
s32 _cellSpursWorkloadAttributeInitialize(u64 attr_ea, u32 revision, u32 sdkVersion,
                                          u64 pm_ea, u32 size, u64 data,
                                          u64 prio_ea, u32 minContention)
{
    if (!attr_ea) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    vm_write32((u32)attr_ea + WKATTR_REVISION,   revision);
    vm_write32((u32)attr_ea + WKATTR_SDKVERSION, sdkVersion);
    vm_write32((u32)attr_ea + WKATTR_PM,         (u32)pm_ea);
    vm_write32((u32)attr_ea + WKATTR_SIZE,       size);
    vm_write64((u32)attr_ea + WKATTR_DATA,       data);
    for (int i = 0; i < 8; i++)
        *(vm_base + (u32)attr_ea + WKATTR_PRIORITY + i) =
            prio_ea ? *(vm_base + (u32)prio_ea + i) : 0;
    vm_write32((u32)attr_ea + WKATTR_MIN_CONT, minContention);
    vm_write32((u32)attr_ea + WKATTR_MAX_CONT, 1);   /* 9th arg is beyond the 8-GPR adapter */
    vm_write32((u32)attr_ea + WKATTR_NAME_CLASS, 0);
    vm_write32((u32)attr_ea + WKATTR_NAME_INST,  0);
    vm_write32((u32)attr_ea + WKATTR_HOOK,     0);
    vm_write32((u32)attr_ea + WKATTR_HOOK_ARG, 0);
    printf("[cellSpurs] _WorkloadAttributeInitialize(attr=0x%08X pm=0x%08X size=%u data=0x%llX minC=%u)\n",
           (u32)attr_ea, (u32)pm_ea, size, (unsigned long long)data, minContention);
    return CELL_OK;
}

/* The ninth argument, maxContention, is on the guest stack, so the generic 8-GPR
 * adapter can't see it and the version above stores 1. That ran every WWS job
 * list on one SPU at a time: MLB The Show 16 sizes its mesh vertex rings for
 * several SPUs sharing a list, and with one they overflowed every frame and the
 * jobs waited on the GPU for ring space it could not free. */
#include "../../runtime/ppu/ppu_context.h"
static void hle_workload_attribute_initialize(ppu_context* ctx)
{
    s32 rc = _cellSpursWorkloadAttributeInitialize(ctx->gpr[3], (u32)ctx->gpr[4], (u32)ctx->gpr[5],
                                                   ctx->gpr[6], (u32)ctx->gpr[7], ctx->gpr[8],
                                                   ctx->gpr[9], (u32)ctx->gpr[10]);
    if (rc == CELL_OK) {
        u32 maxc = (u32)vm_read64((u32)ctx->gpr[1] + 112u);   /* first stack argument slot */
        vm_write32((u32)ctx->gpr[3] + WKATTR_MAX_CONT, maxc);
    }
    ctx->gpr[3] = (u64)(s64)rc;
}

extern void ps3_hle_register_ctx(uint32_t nid, const char* name, void (*fn)(ppu_context*));
void cellSpurs_register_ctx_handlers(void)
{
    ps3_hle_register_ctx(ps3_compute_nid("_cellSpursWorkloadAttributeInitialize"),
                         "_cellSpursWorkloadAttributeInitialize", hle_workload_attribute_initialize);
}

s32 cellSpursWorkloadAttributeSetName(u64 attr_ea, u64 nameClass_ea, u64 nameInstance_ea)
{
    if (!attr_ea) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    vm_write32((u32)attr_ea + WKATTR_NAME_CLASS, (u32)nameClass_ea);
    vm_write32((u32)attr_ea + WKATTR_NAME_INST,  (u32)nameInstance_ea);
    printf("[cellSpurs] WorkloadAttributeSetName(attr=0x%08X, \"%s\", \"%s\")\n",
           (u32)attr_ea,
           nameClass_ea ? (const char*)(vm_base + (u32)nameClass_ea) : "-",
           nameInstance_ea ? (const char*)(vm_base + (u32)nameInstance_ea) : "-");
    return CELL_OK;
}

s32 cellSpursRemoveWorkload(CellSpurs* spurs, CellSpursWorkloadId wid)
{
    if (!spurs) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    if (wid >= SPURS_MAX_WID) return CELL_SPURS_CORE_ERROR_INVAL;
    struct SpursInst* si;
    s32 rc = spurs_api_lock((u32)(uintptr_t)spurs, &si);
    if (rc) return rc;
    if (!s_workloads[wid].in_use || s_workloads[wid].spurs_ea != si->ea) {
        spurs_api_unlock(si); return CELL_SPURS_CORE_ERROR_SRCH;
    }

    if (si->active[wid] || spurs_policy_release_workload(si->ea, wid)) {
        spurs_api_unlock(si); return CELL_SPURS_POLICY_MODULE_ERROR_BUSY;
    }
    s_workloads[wid].in_use = 0;
    vm_write8(si->ea + wkl_state_off(wid), 3);
    vm_write32(si->ea + SPURS_WKL_ENABLED,
               vm_read32(si->ea + SPURS_WKL_ENABLED) & ~(0x80000000u >> wid));
    spurs_scheduler_forget(wid);
    printf("[cellSpurs] RemoveWorkload(wid=%u)\n", wid);
    spurs_api_unlock(si);
    return CELL_OK;
}

s32 cellSpursWorkloadAttributeInitialize(CellSpursWorkloadAttribute* attr,
                                         u32 revision, u32 sdkVersion,
                                         const void* pm, u32 sizePm,
                                         u64 data, const u8* priority,
                                         u32 minContention,
                                         u32 maxContention)
{
    if (!attr) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    attr = GUEST_PTR(attr, CellSpursWorkloadAttribute*);
    const u8* priority_h = GUEST_PTR(priority, const u8*);

    memset(attr, 0, sizeof(CellSpursWorkloadAttribute));
    attr->revision = revision;
    attr->sdkVersion = sdkVersion;
    attr->pm = (u64)(uintptr_t)pm;   /* pm kept as guest EA */
    attr->sizePm = sizePm;
    attr->data = data;
    attr->minContention = minContention;
    attr->maxContention = maxContention;

    if (priority_h)
        memcpy(attr->priority, priority_h, CELL_SPURS_MAX_SPU);

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * The SPURS "kernel": a coordinator plus the configured virtual-SPU workers.
 *
 * The game kicks work by storing a nonzero wklReadyCount1[wid] byte or a
 * wklSignal1 bit into the instance — mostly with INLINED atomics (LBP never
 * calls an API for it beyond cellSpursReadyCountStore). The kernel thread
 * polls those real BE fields, consumes one ready unit (decrement / clear the
 * signal bit), and runs the workload's policy module to completion via
 * spu_run_policy_module. Work that arrives without a kick is found by idle
 * probes (spurs_idle_max).
 *
 * SPURS_IDLE_PROBE=0 admits the way the real kernel does instead: no probes,
 * and the ready count is not spent on admission. It is the number of SPUs the
 * workload asks for; the workload stays runnable while the count exceeds its
 * contention, and its own policy module stores it back to zero when it runs out
 * of work. Signal bits and the workload flag are consumed on admission either
 * way. Resistance 3's WWS job manager needs it: it asks once with a count of 1,
 * clears it when the list is drained, and asserts (IsListFinished) when it
 * finds its workload still contended by a probe.
 * -----------------------------------------------------------------------*/
typedef struct {
    spu_lifted_entry_fn fn;
    int                 image_id;
    int                 resolved;   /* 0=not tried, 1=found, -1=missing */
} WklPm;
static WklPm s_wkl_pm[SPURS_MAX_WID];

static WklPm* spurs_resolve_pm(u32 wid)
{
    WklPm* r = &s_wkl_pm[wid];
    if (r->resolved) return r->resolved > 0 ? r : NULL;
    SpursWorkload* w = &s_workloads[wid];
    uint64_t fp = spu_workload_fingerprint(vm_base + (uint32_t)(uintptr_t)w->pm,
                                           w->sizePm);
    r->fn = spu_workload_find_img(fp, &r->image_id);
    r->resolved = r->fn ? 1 : -1;
    if (r->fn)
        printf("[cellSpurs] wid=%u PM resolved (fp=0x%016llX image=%d)\n",
               wid, (unsigned long long)fp, r->image_id);
    else {
        printf("[cellSpurs] wid=%u PM NOT LIFTED (fp=0x%016llX size=%u) -- workload will not run\n",
               wid, (unsigned long long)fp, w->sizePm);
        /* SPU_DUMP_MISS=<dir>: write the PM exactly as fingerprinted, like the
         * two miss paths in spu_workload.c. This path refused the workload
         * before either of those ran, so an unlifted PM was never captured. */
        const char* dir = getenv("SPU_DUMP_MISS");
        if (dir && *dir) {
            char path[512];
            snprintf(path, sizeof(path), "%s/spujob_%016llX_%u.bin",
                     dir, (unsigned long long)fp, w->sizePm);
            FILE* f = fopen(path, "wb");
            if (f) {
                fwrite(vm_base + (uint32_t)(uintptr_t)w->pm, 1, w->sizePm, f);
                fclose(f);
                printf("[cellSpurs] wid=%u PM dumped to %s\n", wid, path);
            }
        }
    }
    return r->fn ? r : NULL;
}

/* SPURS_IDLE_PROBE=0: real-kernel admission (see above). Only a ready count
 * above the workload's contention, a signal bit or the workload flag admits a
 * policy module; the count is left as the guest wrote it. */
static int spurs_real_admission(void)
{
    static int s_on = -1;
    if (s_on < 0) {
        const char* e = getenv("SPURS_IDLE_PROBE");
        s_on = e && *e == '0';
    }
    return s_on;
}

/* SPURS_IDLE_MAX=<n> (default 4, 0..8): cap of the idle back-off, as log2 of
 * the pass cadence. A module run that finds no work doubles its workload's probe
 * interval up to every 2^n-th kernel pass. Work that arrives without a kick is
 * found only by those probes, and a chain of such workloads, each backed off,
 * pays up to 2^n passes per link. 0 probes every enabled workload every pass. */
static u32 spurs_idle_max(void)
{
    static int s_max = -1;
    if (s_max < 0) {
        const char* e = getenv("SPURS_IDLE_MAX");
        int v = e && *e ? atoi(e) : 4;
        s_max = v < 0 ? 0 : v > 8 ? 8 : v;
    }
    return (u32)s_max;
}

/* One persistent worker for each configured virtual SPU. A waiting policy
 * occupies only its own slot; a later runnable producer can use another slot.
 * Admission and lifecycle state are serialized per instance. Guest execution
 * never runs under that lock, and only a genuine return releases contention. */
/* PS3RECOMP_SPURS_WORKER_WAKE=1 (default off; read before an instance's
 * threads start): each policy-module worker sleeps on its own condition
 * variable and a dispatch wakes only the worker it filled. Off, the
 * coordinator and every worker share the instance's variable, and each
 * dispatch, module return and request-line commit wakes all of them: the idle
 * workers then queue for the instance lock in front of the one worker that was
 * given work, find nothing, and sleep again. The instance's variable keeps
 * waking the coordinator either way. Admission is unchanged. */
static int s_spurs_worker_wake = -1;
static unsigned long long s_spurs_idle_worker_wakes;   /* atomic: woke with nothing to run */
static void spurs_worker_wake_option_read(void)
{
    if (s_spurs_worker_wake >= 0) return;
    const char* e = getenv("PS3RECOMP_SPURS_WORKER_WAKE");
    s_spurs_worker_wake = e && !strcmp(e, "1");
}
static CONDITION_VARIABLE* spurs_worker_cv(struct SpursInst* si, struct SpursPmSlot* slot)
{
    return s_spurs_worker_wake > 0 ? &slot->wake : &si->wake;
}
/* Stop, or a start that failed: every worker and the coordinator. */
static void spurs_wake_all(struct SpursInst* si)
{
    WakeAllConditionVariable(&si->wake);
    for (u32 sn = 0; sn < si->nspus && sn < 6u; sn++) WakeAllConditionVariable(&si->slots[sn].wake);
}

static DWORD WINAPI spurs_pm_worker(LPVOID p)
{
    struct SpursPmSlot* slot = (struct SpursPmSlot*)p;
    ps3_thread_name("spurs pm");
    struct SpursInst* si = slot->instance;
#ifdef _WIN32
    { ULONG g = 256 * 1024; SetThreadStackGuarantee(&g); }
#endif
    ps3_tprof_thread('S', (uint32_t)slot->spu_num);
    AcquireSRWLockExclusive(&si->lock);
    for (;;) {
        while (!slot->busy && !si->stopping) {
            SleepConditionVariableSRW(spurs_worker_cv(si, slot), &si->lock, INFINITE, 0);
            if (!slot->busy && !si->stopping)
                __atomic_fetch_add(&s_spurs_idle_worker_wakes, 1ull, __ATOMIC_RELAXED);
        }
        if (si->stopping && !slot->busy) break;
        t_spurs_scheduler_write = 0;   /* the module's own writes are requests */
        ReleaseSRWLockExclusive(&si->lock);
        spu_run_policy_module(slot->fn, slot->image_id, slot->pm, slot->pm_size,
                              slot->data, slot->wid, slot->ea, slot->spu_num);
        extern SPU_THREAD_LOCAL volatile unsigned g_spurs_pm_polls;
        unsigned polls = g_spurs_pm_polls;
        AcquireSRWLockExclusive(&si->lock);
        t_spurs_scheduler_write = 1;   /* the bookkeeping below */
        u32 wid = slot->wid;
        if (si->active[wid]) si->active[wid]--;
        spu_lockline_lock();
        __atomic_store_n(&si->line_seen_valid, 0, __ATOMIC_RELEASE);   /* mnc: see spurs_line_committed */
        wkl_count_set(slot->ea, SPURS_WKL_CURCONT, wid, si->is2, si->active[wid]);
        ef_line_end(slot->ea);
        if (polls) si->idle[wid] = 0;
        else if (si->idle[wid] < spurs_idle_max()) si->idle[wid]++;
        slot->busy = 0;
        WakeAllConditionVariable(&si->wake);   /* the coordinator: contention changed */
    }
    ReleaseSRWLockExclusive(&si->lock);
    ps3_tprof_thread_exit();
    return 0;
}

static DWORD WINAPI spurs_kernel_thread(LPVOID p)
{
    struct SpursInst* si = (struct SpursInst*)p;
    ps3_thread_name("spurs kernel");
    t_spurs_scheduler_write = 1;   /* every write this thread makes is bookkeeping */
    int disabled = getenv("PS3_NO_SPURS_PM") != NULL;
    unsigned kick_run = 0;
    AcquireSRWLockExclusive(&si->lock);
    while (!si->stopping) {
        /* A request line committed during the last pass: look again now. Such a
         * pass serves only requested workloads and leaves pass_no alone, so the
         * idle back-off probes keep their cadence however often SPUs write the
         * line (a probed policy module that writes it cannot feed itself more
         * probes). Every 16th kick pass in a row is a full one, so a steady
         * stream of commits cannot starve the probes either. */
        int kick_pass = 0;
        if (__atomic_exchange_n(&si->kick, 0, __ATOMIC_ACQ_REL)) {
            kick_pass = ++kick_run < 16;
        } else {
            SleepConditionVariableSRW(&si->wake, &si->lock, 1, 0);
            /* This full pass reads the line after any commit that woke it. */
            (void)__atomic_exchange_n(&si->kick, 0, __ATOMIC_ACQ_REL);
        }
        if (!kick_pass) kick_run = 0;
        if (si->stopping) break;
        if (disabled) continue;
        u32 ea = si->ea;
        /* mnc: see spurs_line_committed. Under the lock-line lock, so the copy
         * is one committed state of the line, and before the pass reads it. */
        spu_lockline_lock();
        memcpy(si->line_seen, vm_base + (ea & ~127u), sizeof si->line_seen);
        __atomic_store_n(&si->line_seen_valid, 1, __ATOMIC_RELEASE);
        spu_lockline_unlock();
        AcquireSRWLockExclusive(&s_workload_registry_lock);
        if (!kick_pass) si->pass_no++;
        u32 enabled = vm_read32(ea + SPURS_WKL_ENABLED);
        for (u32 sn = 0; sn < si->nspus; sn++) {
            struct SpursPmSlot* slot = &si->slots[sn];
            if (slot->busy) continue;
            const u32 nwid = si->is2 ? SPURS_MAX_WID : 16u;
            for (u32 checked = 0; checked < nwid; checked++) {
                u32 wid = si->cursor % nwid;
                si->cursor = (wid + 1) % nwid;
                if (!(enabled & (0x80000000u >> wid)) ||
                    vm_read8(ea + wkl_state_off(wid)) != 2 ||
                    !s_workloads[wid].in_use || s_workloads[wid].spurs_ea != ea)
                    continue;
                if (!vm_read8(ea + wkl_info_off(wid) + 0x18 + sn))
                    continue; /* priority zero makes this physical lane ineligible */
                u32 maxcont = wkl_count_get(ea, SPURS_WKL_MAXCONT, wid, si->is2);
                if (!maxcont || si->active[wid] >= maxcont) continue;
                WklPm* pm = spurs_resolve_pm(wid);
                if (!pm) continue;
                u32 signal = vm_read16(ea + wkl_signal_off(wid));
                u32 ready = vm_read8(ea + wkl_ready_off(wid));
                /* The workload flag: the PPU stores 0 into it to make the
                 * receiver workload ready (cellSpursGetWorkloadFlag). */
                int flagged = vm_read8(ea + SPURS_WKL_FLAG_RECV) == wid &&
                              vm_read32(ea + SPURS_WKL_FLAG_WORD) == 0;
                const int real = spurs_real_admission();
                int kicked = (real ? ready > si->active[wid] : ready != 0) ||
                             (signal & wkl_signal_bit(wid)) || flagged;
                if (kicked) si->idle[wid] = 0;
                if (!kicked && (kick_pass || real || (si->pass_no & ((1u << si->idle[wid]) - 1))))
                    continue;
                spu_lockline_lock();
                __atomic_store_n(&si->line_seen_valid, 0, __ATOMIC_RELEASE);   /* mnc: see spurs_line_committed */
                ready = vm_read8(ea + wkl_ready_off(wid));
                signal = vm_read16(ea + wkl_signal_off(wid));
                if (ready && !real) vm_base[ea + wkl_ready_off(wid)] = (u8)(ready - 1);
                if (signal & wkl_signal_bit(wid))
                    ef_w16(ea + wkl_signal_off(wid), (u16)(signal & ~wkl_signal_bit(wid)));
                if (vm_read8(ea + SPURS_WKL_FLAG_RECV) == wid)
                    ef_w32(ea + SPURS_WKL_FLAG_WORD, 0xFFFFFFFFu);
                ef_line_end(ea);
                slot->fn = pm->fn; slot->image_id = pm->image_id;
                slot->pm = vm_base + (u32)(uintptr_t)s_workloads[wid].pm;
                slot->pm_size = s_workloads[wid].sizePm;
                slot->data = vm_read64(ea + wkl_info_off(wid) + 8);
                slot->wid = wid; slot->ea = ea;
                si->active[wid]++;
                spu_lockline_lock();
                wkl_count_set(ea, SPURS_WKL_CURCONT, wid, si->is2, si->active[wid]);
                ef_line_end(ea);
                slot->busy = 1;
                if (s_spurs_worker_wake > 0) WakeConditionVariable(&slot->wake);
                else                         WakeAllConditionVariable(&si->wake);
                break;
            }
        }
        ReleaseSRWLockExclusive(&s_workload_registry_lock);
    }
    ReleaseSRWLockExclusive(&si->lock);
    return 0;
}

static s32 spurs_scheduler_start(struct SpursInst* si)
{
    si->stopping = 0; si->cursor = si->pass_no = 0;
    __atomic_store_n(&si->kick, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&si->line_seen_valid, 0, __ATOMIC_RELAXED);   /* mnc: see spurs_line_committed */
    { const char* e = getenv("PS3RECOMP_SPURS_LINE_SEEN"); if (e && !strcmp(e, "0")) s_spurs_line_seen_off = 1; }
    { extern void (*g_spu_line_commit_hook)(uint32_t);
      g_spu_line_commit_hook = spurs_commit_hook;
      g_rsx_main_release_hook = spurs_line_committed; }
    memset(si->active, 0, sizeof(si->active));
    memset(si->idle, 0, sizeof(si->idle));
    spurs_worker_wake_option_read();
    for (u32 sn = 0; sn < si->nspus; sn++) {
        struct SpursPmSlot* slot = &si->slots[sn];
        const CONDITION_VARIABLE wake = slot->wake;   /* kept across restarts */
        memset(slot, 0, sizeof(*slot));
        slot->wake = wake;
        slot->instance = si; slot->spu_num = sn;
        slot->thread = CreateThread(NULL, 1u << 20, spurs_pm_worker, slot, 0, NULL);
        if (!slot->thread) goto failed;
    }
    si->coordinator = CreateThread(NULL, 1u << 20, spurs_kernel_thread, si, 0, NULL);
    if (!si->coordinator) goto failed;
    if (s_spurs_store_wake < 0) {
        const char* e = getenv("PS3RECOMP_SPURS_STORE_WAKE");
        s_spurs_store_wake = e && !strcmp(e, "1");
    }
    if (s_spurs_store_wake) spurs_request_watch(si, 1);
    return CELL_OK;
failed:
    AcquireSRWLockExclusive(&si->lock);
    si->stopping = 1; spurs_wake_all(si);
    ReleaseSRWLockExclusive(&si->lock);
    for (u32 sn = 0; sn < si->nspus; sn++) {
        HANDLE h = si->slots[sn].thread;
        if (h) { WaitForSingleObject(h, INFINITE); CloseHandle(h); si->slots[sn].thread = NULL; }
    }
    AcquireSRWLockExclusive(&si->lock);
    si->kernel_live = 0; si->stopping = 0;
    ReleaseSRWLockExclusive(&si->lock);
    return CELL_SPURS_CORE_ERROR_NOMEM;
}

static s32 spurs_scheduler_stop(struct SpursInst* si, u32 ea)
{
    AcquireSRWLockExclusive(&si->lock);
    if (si->ea != ea || !si->kernel_live) { ReleaseSRWLockExclusive(&si->lock); return CELL_SPURS_CORE_ERROR_STAT; }
    if (si->stopping || si->starting) { ReleaseSRWLockExclusive(&si->lock); return CELL_SPURS_CORE_ERROR_BUSY; }
    for (u32 wid = 0; wid < SPURS_MAX_WID; wid++)
        if (si->active[wid]) { ReleaseSRWLockExclusive(&si->lock); return CELL_SPURS_CORE_ERROR_BUSY; }
    si->stopping = 1; spurs_wake_all(si);
    ReleaseSRWLockExclusive(&si->lock);
    if (si->coordinator) { WaitForSingleObject(si->coordinator, INFINITE); CloseHandle(si->coordinator); si->coordinator = NULL; }
    for (u32 sn = 0; sn < si->nspus; sn++) {
        HANDLE h = si->slots[sn].thread;
        if (h) { WaitForSingleObject(h, INFINITE); CloseHandle(h); si->slots[sn].thread = NULL; }
    }
    spurs_request_watch(si, 0);   /* after the threads have joined */
    AcquireSRWLockExclusive(&si->lock);
    si->kernel_live = 0;
    ReleaseSRWLockExclusive(&si->lock);
    return CELL_OK;
}

static void spurs_scheduler_forget(u32 wid)
{
    memset(&s_wkl_pm[wid], 0, sizeof(s_wkl_pm[wid]));
}

static void spurs_scheduler_retire(u32 ea)
{
    AcquireSRWLockExclusive(&s_workload_registry_lock);
    for (u32 wid = 0; wid < SPURS_MAX_WID; wid++)
        if (s_workloads[wid].in_use && s_workloads[wid].spurs_ea == ea) {
            memset(&s_workloads[wid], 0, sizeof(s_workloads[wid]));
            spurs_scheduler_forget(wid);
        }
    ReleaseSRWLockExclusive(&s_workload_registry_lock);
}

s32 cellSpursReadyCountStore(CellSpurs* spurs, CellSpursWorkloadId wid,
                             u32 value)
{
    if (!spurs) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    if (wid >= SPURS_MAX_WID) return CELL_SPURS_CORE_ERROR_INVAL;
    struct SpursInst* si;
    s32 rc = spurs_api_lock((u32)(uintptr_t)spurs, &si);
    if (rc) return rc;
    if (!s_workloads[wid].in_use || s_workloads[wid].spurs_ea != si->ea) {
        spurs_api_unlock(si); return CELL_SPURS_CORE_ERROR_SRCH;
    }

    s_workloads[wid].readyCount = value;
    /* The real store: the instance byte the kernel (poll thread) watches. */
    vm_write8(si->ea + wkl_ready_off(wid), (u8)value);
    {   static int _n = 0;
        if (_n < 32)
            printf("[cellSpurs] ReadyCountStore(wid=%u, value=%u)\n", wid, value);
        else if (_n == 32)
            printf("[cellSpurs] ReadyCountStore further logs suppressed\n");
        _n++;
    }
    spurs_api_unlock(si);
    return CELL_OK;
}

static s32 spurs_ready_exchange(CellSpurs* spurs, CellSpursWorkloadId wid,
                                 u32* old, u32 compare, u32 value, int conditional)
{
    if (!spurs || !old) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    if (wid >= SPURS_MAX_WID) return CELL_SPURS_CORE_ERROR_INVAL;
    struct SpursInst* si;
    s32 rc = spurs_api_lock((u32)(uintptr_t)spurs, &si);
    if (rc) return rc;
    if (!s_workloads[wid].in_use || s_workloads[wid].spurs_ea != si->ea) {
        spurs_api_unlock(si); return CELL_SPURS_CORE_ERROR_SRCH;
    }
    spu_lockline_lock();
    u8 previous = vm_read8(si->ea + wkl_ready_off(wid));
    if (!conditional || previous == compare) {
        vm_base[si->ea + wkl_ready_off(wid)] = (u8)value;
        s_workloads[wid].readyCount = value;
        ef_line_end(si->ea);
    } else spu_lockline_unlock();
    vm_write32((u32)(uintptr_t)old, previous);
    spurs_api_unlock(si);
    return CELL_OK;
}

s32 cellSpursReadyCountSwap(CellSpurs* spurs, CellSpursWorkloadId wid,
                            u32* old, u32 value)
{ return spurs_ready_exchange(spurs, wid, old, 0, value, 0); }

s32 cellSpursReadyCountCompareAndSwap(CellSpurs* spurs, CellSpursWorkloadId wid,
                                      u32* old, u32 compare, u32 value)
{ return spurs_ready_exchange(spurs, wid, old, compare, value, 1); }

s32 cellSpursWakeUp(CellSpurs* spurs)
{
    if (!spurs) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    struct SpursInst* si;
    s32 rc = spurs_api_lock((u32)(uintptr_t)spurs, &si);
    if (rc) return rc;
    /* Work is admitted only by the coordinator, including explicit wakes. */
    memset(si->idle, 0, sizeof(si->idle));
    spurs_api_unlock(si);
    return CELL_OK;
}

/* =========================================================================
 * Event flags
 * =====================================================================*/

s32 cellSpursEventFlagInitialize(CellSpursTaskset* taskset,
                                 CellSpursEventFlag* eventFlag,
                                 u32 clearMode, u32 direction)
{
    /* All pointers are raw guest EAs; the flag lives in guest memory in the
     * REAL BE layout (the SPU task library DMAs this exact struct). */
    uint32_t eventFlag_ea = (uint32_t)(uintptr_t)eventFlag;
    uint32_t taskset_ea   = (uint32_t)(uintptr_t)taskset;

    if (!eventFlag_ea)
        return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    if (eventFlag_ea & 0x7F)
        return CELL_SPURS_TASK_ERROR_ALIGN;

    /* Re-initialization: recycle the sync slot. */
    EventFlagSync* old = ef_sync_find(eventFlag_ea);
    if (old) ef_sync_free(old);

    for (uint32_t o = 0; o < EF_GUEST_SIZE; o += 8)
        vm_write64(eventFlag_ea + o, 0);
    vm_write8(eventFlag_ea + EF_DIRECTION,  (uint8_t)direction);
    vm_write8(eventFlag_ea + EF_CLEAR_MODE, (uint8_t)clearMode);
    /* addr = the owning taskset (isIwl=0); SPU-side Set uses it to find whom
     * to signal, and our Set hook passes it to spu_taskset_signal_task. */
    vm_write8(eventFlag_ea + EF_IS_IWL, 0);
    vm_write64(eventFlag_ea + EF_ADDR, (uint64_t)taskset_ea);

    EventFlagSync* sync = ef_sync_alloc(eventFlag_ea);
    if (!sync) {
        printf("[cellSpurs] EventFlagInitialize: no free sync slots!\n");
        return CELL_SPURS_TASK_ERROR_NOMEM;
    }

    printf("[cellSpurs] EventFlagInitialize(clearMode=%u, direction=%u) flagEA=0x%08X taskset=0x%08X\n",
           clearMode, direction, eventFlag_ea, taskset_ea);
    return CELL_OK;
}

s32 cellSpursEventFlagAttachLv2EventQueue(CellSpursEventFlag* eventFlag)
{
    eventFlag = GUEST_PTR(eventFlag, CellSpursEventFlag*);
    if (!eventFlag) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    printf("[cellSpurs] EventFlagAttachLv2EventQueue()\n");
    return CELL_OK;
}

s32 cellSpursEventFlagDetachLv2EventQueue(CellSpursEventFlag* eventFlag)
{
    eventFlag = GUEST_PTR(eventFlag, CellSpursEventFlag*);
    if (!eventFlag) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    printf("[cellSpurs] EventFlagDetachLv2EventQueue()\n");
    return CELL_OK;
}

s32 cellSpursEventFlagSet(CellSpursEventFlag* eventFlag, u16 bits)
{
    uint32_t ea = (uint32_t)(uintptr_t)eventFlag;
    if (!ea)
        return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    EventFlagSync* sync = ef_sync_get(ea);
    if (!sync)
        return CELL_SPURS_TASK_ERROR_STAT;

    { static unsigned _n=0; if (_n++ < 40 || (_n%1000)==0)   /* unsigned: periodic, wrapping is defined */
        fprintf(stderr, "[cellSpurs] EventFlagSet#%u flagEA=0x%08X bits=0x%04X "
                "events=0x%04X used=0x%04X pend=0x%04X mode=0x%04X\n",
                _n, ea, (unsigned)bits,
                vm_read16(ea + EF_EVENTS), vm_read16(ea + EF_SPU_USED_SLOTS),
                vm_read16(ea + EF_SPU_PENDING_RECV), vm_read16(ea + EF_SPU_WAIT_MODE)); }

    ef_lock(sync);
    spurs_ef_set_locked(ea, bits);
    ef_broadcast(sync);
    ef_unlock(sync);

    return CELL_OK;
}

/* SPURS_EF_STATS=1: per flag, how many PPU waits completed in the last 5 s
 * and their mean / max duration -- one SPU task round trip each. */
static void ef_wait_stats(uint32_t ea, long long t0)
{
    static int on = -1; if (on < 0) on = getenv("SPURS_EF_STATS") ? 1 : 0;
    if (!on) return;
    static uint32_t fea[8]; static unsigned n[8]; static double sum[8], mx[8];
    static long long last; static SRWLOCK lk = SRWLOCK_INIT;
    LARGE_INTEGER now, f; QueryPerformanceCounter(&now); QueryPerformanceFrequency(&f);
    double us = (now.QuadPart - t0) * 1e6 / (double)f.QuadPart;
    AcquireSRWLockExclusive(&lk);
    for (int i = 0; i < 8; i++)
        if (fea[i] == ea || !fea[i]) { fea[i] = ea; n[i]++; sum[i] += us; if (us > mx[i]) mx[i] = us; break; }
    if (!last) last = now.QuadPart;
    if ((now.QuadPart - last) > 5 * f.QuadPart) {
        for (int i = 0; i < 8 && fea[i]; i++) {
            fprintf(stderr, "[ef-stats] flag=0x%08X waits=%.1f/s mean=%.0fus max=%.0fus%c",
                    fea[i], n[i] * (double)f.QuadPart / (now.QuadPart - last),
                    n[i] ? sum[i] / n[i] : 0.0, mx[i], 10);
            n[i] = 0; sum[i] = mx[i] = 0;
        }
        last = now.QuadPart;
    }
    ReleaseSRWLockExclusive(&lk);
}

s32 cellSpursEventFlagWait(CellSpursEventFlag* eventFlag, u16* bits,
                           u32 mode)
{
    uint32_t ea      = (uint32_t)(uintptr_t)eventFlag;
    uint32_t bits_ea = (uint32_t)(uintptr_t)bits;
    if (!ea || !bits_ea)
        return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    EventFlagSync* sync = ef_sync_get(ea);
    if (!sync)
        return CELL_SPURS_TASK_ERROR_STAT;

    u16 pattern = vm_read16(bits_ea);

    ef_lock(sync);

    /* Block until the requested bit pattern is satisfied in the GUEST struct
     * (BE events word at +0x00) — set by an SPU task (lifted code / taskset
     * syscall) or another PPU thread. Poll-based: ef_wait_timed ticks re-read
     * guest memory, so task-side PUTLLC stores are observed without needing
     * the real lv2-event-queue notification path.
     *
     * A wait the SPU never satisfies is a REAL deadlock and must present as
     * one — that is the signal naming the workload that is not executing.
     * SPURS_EF_FORCE=1 restores the old fake for A/B comparison only. */
    static int s_force = -1;
    if (s_force < 0) s_force = getenv("SPURS_EF_FORCE") ? 1 : 0;
    unsigned waits = 0;
    u16 current;
    __atomic_add_fetch(&s_ef_ppu_waiters, 1, __ATOMIC_SEQ_CST);
    LARGE_INTEGER ef_t0; QueryPerformanceCounter(&ef_t0);
    for (;;) {
        current = vm_read16(ea + EF_EVENTS);

        if (mode == CELL_SPURS_EVENT_FLAG_AND) {
            if ((current & pattern) == pattern)
                break;
        } else {
            /* OR mode: any requested bit set */
            if ((current & pattern) != 0)
                break;
        }

        if (!ef_wait_timed(sync, 2)) {
            /* Report the stall once per second, naming what would have to run. */
            if (++waits % 500 == 0) {
                static int _n = 0;
                if (_n < 24) { _n++;
                    fprintf(stderr, "[cellSpurs] EventFlagWait BLOCKED tid=%lu %us on pattern 0x%04X "
                                    "(mode=%s, bits=0x%04X) flagEA=0x%08X -- waiting for an SPU "
                                    "workload to cellSpursEventFlagSet it\n",
                            (unsigned long)GetCurrentThreadId(), waits / 500, pattern,
                            mode == CELL_SPURS_EVENT_FLAG_AND ? "AND" : "OR",
                            current, ea);
                    fflush(stderr);
                }
            }
            if (s_force && waits >= 1000) {
                fprintf(stderr, "[cellSpurs] EventFlagWait: SPURS_EF_FORCE -- faking pattern "
                                "0x%04X (NOT real; A/B only)\n", pattern);
                vm_write16(ea + EF_EVENTS, (u16)(current | pattern));
            }
        }
    }

    __atomic_sub_fetch(&s_ef_ppu_waiters, 1, __ATOMIC_SEQ_CST);
    ef_wait_stats(ea, ef_t0.QuadPart);
    /* Hand back the observed bits; consume the received ones on AUTO clear. */
    vm_write16(bits_ea, current);
    u16 received = (mode == CELL_SPURS_EVENT_FLAG_AND) ? pattern
                                                       : (u16)(current & pattern);
    { static int _n = 0; if (PS3_LOG_FIRST(_n, 40))
        fprintf(stderr, "[cellSpurs] EventFlagWait WAKE tid=%lu flagEA=0x%08X "
                "pattern=0x%04X got=0x%04X (waits=%u)\n",
                (unsigned long)GetCurrentThreadId(), ea, pattern, current, waits); }
    if (vm_read8(ea + EF_CLEAR_MODE) == CELL_SPURS_EVENT_FLAG_CLEAR_AUTO) {
        /* Clear from the CURRENT word: bits an SPU set since `current` was
         * read must survive. */
        spu_lockline_lock();
        ef_w16(ea + EF_EVENTS, (u16)(ef_r16(ea + EF_EVENTS) & ~received));
        ef_line_end(ea);
    }

    ef_unlock(sync);

    return CELL_OK;
}

s32 cellSpursEventFlagTryWait(CellSpursEventFlag* eventFlag, u16* bits,
                              u32 mode)
{
    uint32_t ea      = (uint32_t)(uintptr_t)eventFlag;
    uint32_t bits_ea = (uint32_t)(uintptr_t)bits;
    if (!ea || !bits_ea)
        return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    EventFlagSync* sync = ef_sync_get(ea);
    if (!sync)
        return CELL_SPURS_TASK_ERROR_STAT;

    u16 pattern = vm_read16(bits_ea);

    ef_lock(sync);

    u16 current = vm_read16(ea + EF_EVENTS);

    if (mode == CELL_SPURS_EVENT_FLAG_AND) {
        if ((current & pattern) != pattern) {
            ef_unlock(sync);
            return CELL_SPURS_TASK_ERROR_BUSY;
        }
    } else {
        if ((current & pattern) == 0) {
            ef_unlock(sync);
            return CELL_SPURS_TASK_ERROR_BUSY;
        }
    }

    vm_write16(bits_ea, current);
    u16 received = (mode == CELL_SPURS_EVENT_FLAG_AND) ? pattern
                                                       : (u16)(current & pattern);
    if (vm_read8(ea + EF_CLEAR_MODE) == CELL_SPURS_EVENT_FLAG_CLEAR_AUTO) {
        spu_lockline_lock();
        ef_w16(ea + EF_EVENTS, (u16)(ef_r16(ea + EF_EVENTS) & ~received));
        ef_line_end(ea);
    }

    ef_unlock(sync);
    return CELL_OK;
}

s32 cellSpursEventFlagClear(CellSpursEventFlag* eventFlag, u16 bits)
{
    uint32_t ea = (uint32_t)(uintptr_t)eventFlag;
    if (!ea)
        return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    EventFlagSync* sync = ef_sync_get(ea);
    if (!sync)
        return CELL_SPURS_TASK_ERROR_STAT;

    ef_lock(sync);
    spu_lockline_lock();
    ef_w16(ea + EF_EVENTS, (u16)(ef_r16(ea + EF_EVENTS) & ~bits));
    ef_line_end(ea);
    ef_unlock(sync);

    return CELL_OK;
}

s32 cellSpursEventFlagGetDirection(CellSpursEventFlag* eventFlag,
                                   u32* direction)
{
    uint32_t ea     = (uint32_t)(uintptr_t)eventFlag;
    uint32_t dir_ea = (uint32_t)(uintptr_t)direction;
    if (!ea || !dir_ea)
        return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    vm_write32(dir_ea, vm_read8(ea + EF_DIRECTION));
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * Additional functions needed by Tokyo Jungle (from RPCS3 audit)
 * -----------------------------------------------------------------------*/

/* _cellSpursEventFlagInitialize — internal init with more parameters */
s32 _cellSpursEventFlagInitialize(void* spurs, void* taskset,
                                    CellSpursEventFlag* eventFlag,
                                    u32 clearMode, u32 direction)
{
    (void)spurs; (void)taskset;
    printf("[cellSpurs] _EventFlagInitialize(clearMode=%u, dir=%u)\n",
           clearMode, direction);
    if (!eventFlag) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    /* Forward raw guest pointers; cellSpursEventFlagInitialize translates them
     * (translating here too would double-translate -> out-of-bounds). */
    return cellSpursEventFlagInitialize((CellSpursTaskset*)taskset, eventFlag, clearMode, direction);
}

/* _cellSpursSendSignal — internal signal delivery */
s32 _cellSpursSendSignal(void* taskset, u32 taskId)
{
    uint32_t taskset_ea = (uint32_t)(uintptr_t)taskset;
    { static int _n = 0; if (PS3_LOG_FIRST(_n, 400))   /* mnc: the first ones only */
    printf("[cellSpurs] _SendSignal(taskset=0x%08X id=%u)\n", taskset_ea, taskId); }
    /* Real delivery now that SPU tasks execute (comment was stale). */
    if (taskset_ea) spu_taskset_signal_task(taskset_ea, taskId);
    return CELL_OK;
}

/* =========================================================================
 * Job chains (LBP's render path: the game emits SPURS job descriptors and
 * chains them via u64 command words; the jobchain policy module walks the
 * chain on SPU). Facts-first bring-up: decode + log the REAL BE guest
 * structures at the SDK offsets; execution wiring lands once the logged
 * shapes confirm the descriptor formats.
 * =====================================================================*/

/* Real (BE) CellSpursJobChainAttribute offsets. */
enum {
    JCATTR_REVISION   = 0x00,   /* be u32 */
    JCATTR_SDKVERSION = 0x04,   /* be u32 */
    JCATTR_ENTRY      = 0x08,   /* be u32: EA of the first jobchain command word */
    JCATTR_SIZE_DESC  = 0x0C,   /* be u16: sizeJobDescriptor */
    JCATTR_MAX_GRAB   = 0x0E,   /* be u16: maxGrabbedJob */
    JCATTR_PRIORITY   = 0x10,   /* u8[8] */
    JCATTR_MAX_CONT   = 0x18,   /* be u32 */
    JCATTR_AUTO_RDY   = 0x1C,   /* u8 bool: autoReadyCount */
    JCATTR_TAG1       = 0x20,   /* be u32 */
    JCATTR_TAG2       = 0x24,   /* be u32 */
    JCATTR_FIXED_MEM  = 0x28,   /* u8 bool */
    JCATTR_MAX_SIZE_D = 0x2C,   /* be u32 */
    JCATTR_INIT_SPU   = 0x30,   /* be u32 */
    JCATTR_NAME       = 0x34,   /* be u32: char* EA (SetName) */
};

/* Host-side jobchain registry (the CellSpursJobChain guest struct is opaque
 * to the game; we track what we need beside it). */
#define MAX_JOBCHAINS 32
static struct {
    u32 jc_ea;        /* CellSpursJobChain EA (0 = free) */
    u32 entry_ea;     /* first command word EA */
    u16 size_desc;
    u16 max_grab;
    int run_count;
    volatile long running;   /* 1 while a host thread walks this chain */
    /* Where the chain stands between walks (see jc_thread). */
    u32 pc, ret_pc;          /* next command; CALL return address           */
    u64 halt_cmd;            /* the END/RET/ABORT word the last walk stopped on */
    int halted;              /* ... and it is still at pc                     */
    volatile long kicked;    /* a Run/Kick that no walk has taken up yet      */
    volatile long from_entry;/* Join/Shutdown: the next walk starts at entry  */
    u8  spu_mask;     /* SPUs the priority table lets run the chain (0 = no table) */
    /* mnc: the owning CellSpurs (its jobs read it at LS 0x1C0) and the guard a
     * walk gave up on, so an SPU-side guard notify can resume the chain. */
    u32 spurs_ea;
    volatile long parked_guard;
    volatile int spu_guards;  /* an SPU job has released one of its guards */
    u8  wid, has_wid;         /* workload id written to the guest struct (+0x74) */
    /* mnc: maxContention from Create (0 = not given): how many SPUs may run
     * the chain's jobs at once. Caps its job lanes (see jc_lanes_for). */
    u32 max_cont;
    /* mnc: a Run has found new commands where the chain stopped: the title
     * appends to this chain (see jc_thread). */
    volatile int appends;
} s_jobchains[MAX_JOBCHAINS];

static void jc_dump_commands(const char* tag, u32 ea, int max_words)
{
    printf("[cellSpurs] %s chain@0x%08X commands:", tag, ea);
    for (int i = 0; i < max_words; i++) {
        u64 cmd = vm_read64(ea + (u32)i * 8);
        printf("\n    [%2d] 0x%016llX", i, (unsigned long long)cmd);
        if (cmd == 0) { printf(" (halt/empty)"); break; }
    }
    printf("\n");
}

/* SDK ABI (cell/spurs/job_chain.h): the REVISIONS come first -- attr is r5.
 *   _cellSpursJobChainAttributeInitialize(jmRevision, sdkRevision, attr,
 *       jobChainEntry, sizeJobDescriptor, maxGrabbedJob, priorityTable,
 *       maxContention, [stack: autoRequestSpuCount, tag1, tag2,
 *       isFixedMemAlloc, maxSizeJobDescriptor, initialRequestSpuCount]) */
s32 _cellSpursJobChainAttributeInitialize(u32 jmRevision, u32 sdkRevision, u64 attr_ea,
                                          u64 entry_ea, u32 sizeJobDescriptor,
                                          u32 maxGrabbedJob, u64 prio_ea, u32 maxContention)
{
    if (!attr_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    vm_write32((u32)attr_ea + JCATTR_REVISION,   jmRevision);
    vm_write32((u32)attr_ea + JCATTR_SDKVERSION, sdkRevision);
    vm_write32((u32)attr_ea + JCATTR_ENTRY,      (u32)entry_ea);
    vm_write32((u32)attr_ea + JCATTR_SIZE_DESC,
               ((sizeJobDescriptor & 0xFFFFu) << 16) | (maxGrabbedJob & 0xFFFFu));
    for (int i = 0; i < 8; i++)
        *(vm_base + (u32)attr_ea + JCATTR_PRIORITY + i) =
            prio_ea ? *(vm_base + (u32)prio_ea + i) : 0;
    vm_write32((u32)attr_ea + JCATTR_MAX_CONT, maxContention);
    /* args 9+ (autoReadyCount, tag1, tag2, isFixedMemAlloc, maxSizeJobDescriptor,
     * initSpuCount) are on the guest stack, beyond the 8-GPR HLE adapter -- defaults. */
    vm_write32((u32)attr_ea + JCATTR_AUTO_RDY,   0);
    vm_write32((u32)attr_ea + JCATTR_TAG1,       0);
    vm_write32((u32)attr_ea + JCATTR_TAG2,       0);
    vm_write32((u32)attr_ea + JCATTR_FIXED_MEM,  0);
    vm_write32((u32)attr_ea + JCATTR_MAX_SIZE_D, 0);
    vm_write32((u32)attr_ea + JCATTR_INIT_SPU,   0);
    vm_write32((u32)attr_ea + JCATTR_NAME,       0);
    printf("[cellSpurs] _JobChainAttributeInitialize(attr=0x%08X entry=0x%08X sizeDesc=%u maxGrab=%u maxCont=%u)\n",
           (u32)attr_ea, (u32)entry_ea, sizeJobDescriptor, maxGrabbedJob, maxContention);
    return CELL_OK;
}

s32 cellSpursJobChainAttributeSetName(u64 attr_ea, u64 name_ea)
{
    if (!attr_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    vm_write32((u32)attr_ea + JCATTR_NAME, (u32)name_ea);
    printf("[cellSpurs] JobChainAttributeSetName(attr=0x%08X, \"%s\")\n",
           (u32)attr_ea, name_ea ? (const char*)(vm_base + (u32)name_ea) : "-");
    return CELL_OK;
}

/* mnc: build the guest CellSpursJobChain line the SPU-side job library reads.
 * Jobs call cellSpursRunJobChain / cellSpursJobGuardNotify from the SPU (Midnight
 * Club LA's 0x7D4D job does, each time it hands a command segment to its second
 * chain), and those work on the GUEST struct with GETLLAR/PUTLLC. It used to be
 * left as the title's allocation fill (0xCD), so the SPU's RunJobChain failed its
 * workload-id check, the job hit its assert and parked in `br .` before writing
 * its completion flag, and the render thread waited on that flag forever.
 * Offsets from the job's own lifted library (EBOOT job 0x7D4D, SPU 0xE300/0xE400):
 *   +0x00 be u64 pc (entry)    +0x24 u8 autoReadyCount (0: use the guard's count)
 *   +0x2D u8 mode: > 1 lets RunJobChain signal the workload, <= 1 means the guard
 *         notify bumps the ready count instead; we Run chains, so 2
 *   +0x72 be u16 maxGrabbedJob +0x74 be u32 workloadId (must be <= 15)
 *   +0x78 be u64 CellSpurs EA
 * The workload id is one the instance is not using: the SPU only sets its signal
 * bit (CellSpurs+0x70), which the kernel loop ignores for a disabled workload. */
static int jc_wid_taken(u32 spurs_ea, u32 jc_ea, u32 wid);
static u32 jc_pick_wid(u32 spurs_ea, u32 jc_ea)
{
    const u32 enabled = spurs_ea ? vm_read32(spurs_ea + SPURS_WKL_ENABLED) : 0u;
    for (int wid = 15; wid >= 0; wid--) {
        if (enabled & (0x80000000u >> wid)) continue;
        if (s_workloads[wid].in_use && s_workloads[wid].spurs_ea == spurs_ea) continue;
        /* One per chain, so an SPU-side Run (its signal bit) names one chain. */
        if (jc_wid_taken(spurs_ea, jc_ea, (u32)wid)) continue;
        return (u32)wid;
    }
    return 15u;
}

static void jc_guest_init(u32 jc_ea, u32 entry_ea, u16 max_grab, u32 spurs_ea, u32 wid)
{
    if (!jc_ea || (jc_ea & 127u)) return;
    for (u32 o = 0; o < 0x80u; o += 8u) vm_write64(jc_ea + o, 0);
    vm_write64(jc_ea + 0x00, entry_ea);
    vm_write8(jc_ea + 0x2D, 2);
    vm_write16(jc_ea + 0x72, max_grab);
    vm_write32(jc_ea + 0x74, wid);
    vm_write64(jc_ea + 0x78, spurs_ea);
}

/* mnc: defined below; jc_register installs them as runtime hooks. */
static void jc_poll_parked_guards(void);
static void jc_spurs_line_committed(uint32_t line_ea);
extern void (*g_spurs_job_after_hook)(void);
extern void (*g_spu_putllc_commit_hook)(uint32_t line_ea);

/* Register (or re-register) a job chain handle. Shared by both Create forms. */
static s32 jc_register(u32 jc_ea, u32 entry_ea, u16 size_desc, u16 max_grab,
                       u32 spurs_ea, const char* who)
{
    /* mnc: see jc_guest_init, jc_poll_parked_guards and jc_spurs_line_committed */
    const u32 wid = jc_pick_wid(spurs_ea, jc_ea);
    jc_guest_init(jc_ea, entry_ea, max_grab, spurs_ea, wid);
    g_spurs_job_after_hook = jc_poll_parked_guards;
    g_spu_putllc_commit_hook = jc_spurs_line_committed;
    for (int i = 0; i < MAX_JOBCHAINS; i++) {
        if (!s_jobchains[i].jc_ea || s_jobchains[i].jc_ea == jc_ea) {
            s_jobchains[i].jc_ea     = jc_ea;
            s_jobchains[i].entry_ea  = entry_ea;
            s_jobchains[i].size_desc = size_desc;
            s_jobchains[i].max_grab  = max_grab;
            s_jobchains[i].run_count = 0;
            /* A new chain starts at its entry. The Simpsons Arcade Game creates
             * its chain again every frame, and each one must run from the top. */
            s_jobchains[i].pc         = entry_ea;
            s_jobchains[i].ret_pc     = 0;
            s_jobchains[i].halt_cmd   = 0;
            s_jobchains[i].halted     = 0;
            s_jobchains[i].kicked     = 0;
            s_jobchains[i].from_entry = 0;
            s_jobchains[i].spu_mask  = 0;
            s_jobchains[i].spurs_ea     = spurs_ea;   /* mnc */
            s_jobchains[i].parked_guard = 0;          /* mnc */
            s_jobchains[i].spu_guards   = 0;          /* mnc */
            s_jobchains[i].wid          = (u8)wid;    /* mnc */
            s_jobchains[i].has_wid      = 1;          /* mnc */
            s_jobchains[i].appends      = 0;          /* mnc */
            return CELL_OK;
        }
    }
    printf("[cellSpurs] %s: registry full\n", who);
    return CELL_OK;
}

/* The priority table (priorityTable[8] of cellSpursCreateJobChain and of
 * CellSpursJobChainAttribute, one byte per SPU of the instance) is the
 * workload's priority on each SPU; the SPURS kernel only picks a workload on
 * an SPU where that priority is non-zero. Titles key per-SPU resources on the SPU number
 * a job reads (cellSpursGetCurrentSpuId): Red Dead Redemption gives its Edge
 * chain 00 06 06 06 00 00 00 00 and sets up an output ring for SPUs 1-3 only,
 * so a job that says it is on SPU 0 finds a ring of size 0. Remember which
 * SPUs the table allows. */
/* mnc: remember a chain's maxContention (see jc_lanes_for). */
static void jc_set_max_contention(u32 jc_ea, u32 max_cont)
{
    for (int i = 0; i < MAX_JOBCHAINS; i++)
        if (s_jobchains[i].jc_ea == jc_ea) {
            s_jobchains[i].max_cont = max_cont;
            printf("[cellSpurs] chain 0x%08X: maxContention=%u\n", jc_ea, max_cont);
            return;
        }
}

static void jc_set_priority(u32 jc_ea, u32 prio_ea)
{
    if (!prio_ea || prio_ea >= 0x10000000u) return;   /* same bound as the entry dumps */
    u8 mask = 0;
    for (int i = 0; i < 8; i++)
        if (*(vm_base + prio_ea + (u32)i)) mask |= (u8)(1u << i);
    for (int i = 0; i < MAX_JOBCHAINS; i++)
        if (s_jobchains[i].jc_ea == jc_ea) { s_jobchains[i].spu_mask = mask; return; }
}

/* The SPU number the chain's jobs see: the lowest one its priority table
 * allows, or SPU 0 when it has no table (or an all-zero one). */
static u32 jc_spu_for(int slot)
{
    const u8 mask = s_jobchains[slot].spu_mask;
    for (u32 n = 0; n < 8; n++)
        if (mask & (1u << n)) return n;
    return 0;
}

s32 cellSpursCreateJobChainWithAttribute(u64 spurs_ea, u64 jc_ea, u64 attr_ea)
{
    if (!spurs_ea || !jc_ea || !attr_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    u32 entry   = vm_read32((u32)attr_ea + JCATTR_ENTRY);
    u32 sd_mg   = vm_read32((u32)attr_ea + JCATTR_SIZE_DESC);
    u32 name_ea = vm_read32((u32)attr_ea + JCATTR_NAME);

    {   /* Layout ground truth (same rationale as AddWorkloadWA). */
        static int _n = 0;
        if (_n < 3) {
            printf("[cellSpurs] CreateJobChainWA jc=0x%08X attr=0x%08X raw:", (u32)jc_ea, (u32)attr_ea);
            for (int o = 0; o < 0x40; o += 4) {
                if ((o & 15) == 0) printf("\n    +%02X:", o);
                printf(" %08X", vm_read32((u32)attr_ea + o));
            }
            printf("\n");
            if (entry && entry < 0x10000000u) jc_dump_commands("CreateJobChainWA", entry, 16);
        } else if (_n == 3) {
            printf("[cellSpurs] CreateJobChainWA raw dumps suppressed from here\n");
        }
        _n++;
    }
    printf("[cellSpurs] CreateJobChainWithAttribute(jc=0x%08X entry=0x%08X sizeDesc=%u maxGrab=%u name=\"%s\")\n",
           (u32)jc_ea, entry, sd_mg >> 16, sd_mg & 0xFFFFu,
           name_ea ? (const char*)(vm_base + name_ea) : "-");

    s32 rc = jc_register((u32)jc_ea, entry, (u16)(sd_mg >> 16), (u16)(sd_mg & 0xFFFFu),
                         (u32)spurs_ea, "CreateJobChainWithAttribute");
    jc_set_priority((u32)jc_ea, (u32)attr_ea + JCATTR_PRIORITY);
    jc_set_max_contention((u32)jc_ea, vm_read32((u32)attr_ea + JCATTR_MAX_CONT));   /* mnc */
    return rc;
}

/* cellSpursCreateJobChain -- the no-attribute form, and the one the WWS job
 * manager's own wrapper calls. Same registration, with the fields passed
 * directly instead of read back out of a CellSpursJobChainAttribute:
 *
 *   cellSpursCreateJobChain(CellSpurs*, CellSpursJobChain*, const u64* entry,
 *                           u16 sizeJobDescriptor, u16 maxGrabbedJob,
 *                           const u8 priorityTable[8], u32 maxContention,
 *                           bool autoRequestSpuCount, u32 tag1, u32 tag2)
 *
 * tag1/tag2 are guest-stack args, past the 8-GPR HLE adapter; nothing here
 * needs them. Without this entry point the chain is never registered at all,
 * so the later kick finds "UNKNOWN chain (no Create seen)" and returns
 * CELL_OK having walked nothing -- and the title waits forever on SPU work
 * that was never started. Gran Turismo 5 Prologue parks its whole boot there. */
s32 cellSpursCreateJobChain(u64 spurs_ea, u64 jc_ea, u64 entry_ea,
                            u32 sizeJobDescriptor, u32 maxGrabbedJob,
                            u64 prio_ea, u32 maxContention,
                            u32 autoRequestSpuCount)
{
    if (!jc_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 3)) {
        printf("[cellSpurs] CreateJobChain(jc=0x%08X entry=0x%08X sizeDesc=%u maxGrab=%u "
               "maxCont=%u autoReq=%u)\n",
               (u32)jc_ea, (u32)entry_ea, sizeJobDescriptor, maxGrabbedJob,
               maxContention, autoRequestSpuCount);
        if (entry_ea && (u32)entry_ea < 0x10000000u)
            jc_dump_commands("CreateJobChain", (u32)entry_ea, 16);
    }
    s32 rc = jc_register((u32)jc_ea, (u32)entry_ea, (u16)sizeJobDescriptor,
                         (u16)maxGrabbedJob, (u32)spurs_ea, "CreateJobChain");
    jc_set_priority((u32)jc_ea, (u32)prio_ea);
    jc_set_max_contention((u32)jc_ea, maxContention);   /* mnc */
    return rc;
}

/* ---------------------------------------------------------------------------
 * Job-chain execution
 *
 * A job chain is a u64 command stream (SDK cell/spurs/job_commands.h): the low
 * 3 bits select the opcode, and a nonzero word whose low 3 bits are 0 IS a job
 * pointer. The real jobchain policy module walks this on an SPU, fetching each
 * CellSpursJobHeader and running its binary.
 *
 * LBP's draw pipeline is built on this -- the jobs emit the GCM commands. With
 * the chain unimplemented the FIFO starves, the RSX `ref` fence stops advancing
 * and the game spins on it forever (the boot hang: ref frozen at 0x2B3 while
 * the chain sat un-run).
 *
 * We walk the stream on a host thread (one per chain; the real thing is async
 * on SPUs, so RunJobChain must not block the PPU) and push each job binary
 * through the same fingerprint -> lifted-SPU dispatch that already runs this
 * title's workload images.
 * -----------------------------------------------------------------------*/
enum {                              /* CellSpursJobHeader (48 B) */
    JH_EA_BINARY     = 0x00,        /* be u64: job binary EA (low 3 bits = flags) */
    JH_SIZE_BINARY   = 0x08,        /* be u16: binary size >> 4                   */
    JH_JOB_TYPE      = 0x2C,        /* u8                                         */
    JH_SIZE          = 0x30,
};

static void jc_run_one_job(u32 job_ea, int idx, u32 size_desc)
{
    u64 ea_bin_raw = vm_read64(job_ea + JH_EA_BINARY);
    u32 ea_bin     = (u32)(ea_bin_raw & ~7ull);          /* low 3 bits = flags */
    u32 size_bin   = ((vm_read32(job_ea + JH_SIZE_BINARY) >> 16) & 0xFFFFu) << 4;
    u8  job_type   = *(vm_base + job_ea + JH_JOB_TYPE);

    { static int _n = 0;
      if (_n < 8) {
          printf("[cellSpurs]   job[%d] @0x%08X eaBinary=0x%08X size=%u type=0x%02X hdr:",
                 idx, job_ea, ea_bin, size_bin, job_type);
          for (int o = 0; o < JH_SIZE; o += 4) {
              if ((o & 15) == 0) printf("\n      +%02X:", o);
              printf(" %08X", vm_read32(job_ea + o));
          }
          printf("\n");
      }
      _n++; }

    if (!ea_bin || !size_bin || ea_bin >= 0x10000000u) {
        static int _b = 0;
        if (PS3_LOG_FIRST(_b, 4))
            printf("[cellSpurs]   job[%d]: implausible binary (ea=0x%08X size=%u) -- skipped\n",
                   idx, ea_bin, size_bin);
        return;
    }
    /* A jobchain job is NOT a SPURS task: Sony's jm2 stages the whole working
     * set in local store and enters the job's CRT with r3 = CellSpursJobContext2*
     * and r4 = the job descriptor, both LS pointers. Dispatching it on the task
     * ABI (arg EA in r3) left it reading a zeroed context and parking with no
     * DMA traffic at all. spu_workload_dispatch_job reproduces jm2's staging.
     * Synchronous by design: a job runs to completion, and the chain's own
     * NEXT/CALL/RET commands are what order them. */
    spu_workload_dispatch_job(vm_base + ea_bin, size_bin, job_ea, size_desc);
}

/* Walk one chain's command stream. Bounded: a malformed or self-looping stream
 * must not spin a host thread forever. */
/* ---------------------------------------------------------------------------
 * Job guards
 *
 * A job chain can begin with a GUARD command (op 7, ext 7|(1<<3)), whose EA is
 * the CellSpursJobGuard. The chain BLOCKS there until the guard's notify count
 * reaches zero; the PPU releases it with cellSpursJobGuardNotify once the job's
 * parameters are ready. With autoReset the count is restored afterwards, so a
 * looping chain waits again on the next pass.
 *
 * These were unimplemented, and the walker fell through the GUARD command into
 * the default (ignore) case. Tokyo Jungle's "soc-job" chain is
 *
 *     [0] GUARD 0x02932C00      [1] JOB 0x02932D00
 *     [2] SYNC                  [3] NEXT -> [0]        (a loop)
 *
 * so the job ran immediately, on the first pass, against a parameter block the
 * game had not filled in yet -- 0x02937580 read back as all zeroes -- and the
 * SPU went on to compute a wild DMA address from it. Honouring the guard is
 * what makes "run this job when I say so" mean anything.
 * -----------------------------------------------------------------------*/

#define MAX_JOBGUARDS 32
static struct {
    u32 ea;          /* guest CellSpursJobGuard address (128-byte aligned) */
    u32 count;       /* notifications still outstanding                    */
    u32 reset;       /* value to restore when autoReset is set             */
    u32 pending;     /* notifications received, not yet consumed        */
    u32 auto_reset;
    int active;
} s_jobguards[MAX_JOBGUARDS];

static int jg_find(u32 ea)
{
    for (int i = 0; i < MAX_JOBGUARDS; i++)
        if (s_jobguards[i].active && s_jobguards[i].ea == ea) return i;
    return -1;
}

/* cellSpursJobGuardInitialize(CellSpursJobChain* jobChain,
 *                             CellSpursJobGuard* jobGuard,
 *                             u32 notifyCount, u8 requestSpuCount, u8 autoReset)
 * Argument order confirmed against the guest: r3 is the chain (0x02932A80,
 * the handle CreateJobChainWithAttribute registered) and r4 is the guard
 * (0x02932C00, the EA the chain's GUARD command carries). */
s32 cellSpursJobGuardInitialize(u64 jc_ea, u64 guard_ea, u32 notify_count,
                                u32 request_spu_count, u32 auto_reset)
{
    u32 ea = (u32)guard_ea;
    if (!ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    int i = jg_find(ea);
    if (i < 0)
        for (i = 0; i < MAX_JOBGUARDS; i++) if (!s_jobguards[i].active) break;
    if (i >= MAX_JOBGUARDS) return CELL_SPURS_TASK_ERROR_AGAIN;

    s_jobguards[i].ea         = ea;
    s_jobguards[i].count      = notify_count;
    s_jobguards[i].reset      = notify_count;
    s_jobguards[i].pending    = 0;
    s_jobguards[i].auto_reset = auto_reset;
    s_jobguards[i].active     = 1;

    /* Mirror the count into guest memory. The SPU side reads the guard on
     * hardware; keeping the two consistent costs nothing and makes a guest-side
     * peek meaningful. */
    /* mnc: build the whole 128-byte CellSpursJobGuard, not just the count. A job
     * notifies the guard from the SPU (inlined cellSpursJobGuardNotify, EBOOT job
     * 0x7D4D SPU 0xE1A0): it decrements +0x00 with GETLLAR/PUTLLC and, at zero,
     * reads the chain EA at +0x08 and kicks it. With only +0x00 written the chain
     * EA was the title's 0xCD fill, the kick failed and the job asserted.
     *   +0x00 be u32 ncount0 (live count)   +0x04 be u32 ncount1 (reload value)
     *   +0x08 be u64 jobChain               +0x10 be u32 requestSpuCount (SPU 0xE274)
     *   +0x30 be u32 0: a zero-count notify on a running chain does not also
     *         call RunJobChain (SPU 0xE278/0xE2D0)
     * autoReset stays host-side (s_jobguards); the SPU never reads it. */
    if (!(ea & 127u))
        for (u32 o = 0; o < 0x80u; o += 8u) vm_write64(ea + o, 0);
    vm_write32(ea + 0x04, notify_count);
    vm_write64(ea + 0x08, (u32)jc_ea);
    vm_write32(ea + 0x10, request_spu_count);
    vm_write32(ea, notify_count);

    printf("[cellSpurs] JobGuardInitialize(guard=0x%08X chain=0x%08X notify=%u "
           "autoReset=%u)\n", ea, (u32)jc_ea, notify_count, auto_reset);
    return CELL_OK;
}

/* cellSpursJobGuardNotify(CellSpursJobGuard* jobGuard) -- one argument. */
s32 cellSpursJobGuardNotify(u64 guard_ea)
{
    u32 ea = (u32)guard_ea;
    int i = jg_find(ea);
    if (i < 0) {
        printf("[cellSpurs] JobGuardNotify(0x%08X) -- unknown guard\n", ea);
        return CELL_SPURS_TASK_ERROR_INVAL;
    }
    /* Count notifications as CREDITS rather than decrementing to a floor of
     * zero. The guard used to reload its count at the moment the walker
     * OBSERVED zero, which threw away any notify that arrived while the job
     * was still running -- the title notified 6 times and the chain completed
     * 2 laps, so the thread waiting on the other 4 completions never woke. */
    s_jobguards[i].pending++;
    { u32 remaining = (s_jobguards[i].pending >= s_jobguards[i].reset)
                    ? 0u : s_jobguards[i].reset - s_jobguards[i].pending;
      s_jobguards[i].count = remaining;
      vm_write32(ea, remaining); }
    { static int _n = 0;
      if (PS3_LOG_FIRST(_n, 8))
          printf("[cellSpurs] JobGuardNotify(0x%08X) -> %u remaining\n",
                 ea, s_jobguards[i].count); }
    return CELL_OK;
}

/* cellSpursJobGuardReset(CellSpursJobGuard*) -- restore the initial count. */
s32 cellSpursJobGuardReset(u64 guard_ea)
{
    u32 ea = (u32)guard_ea;
    int i = jg_find(ea);
    if (i < 0) return CELL_SPURS_TASK_ERROR_INVAL;
    s_jobguards[i].count = s_jobguards[i].reset;
    vm_write32(ea, s_jobguards[i].count);
    return CELL_OK;
}

/* Wait for a guard to be released. Returns 1 if it opened, 0 on timeout (the
 * chain then gives up this pass rather than spinning the walker thread
 * forever). An unknown guard opens immediately -- a chain guarded by something
 * we never saw initialised must not deadlock the walker. */
/* mnc: slot is the walking chain. Once an SPU job has released one of its
 * guards (spu_guards), the walk no longer gives up: on hardware the chain sits
 * on the guard on its own SPU while the producer job runs elsewhere, and that
 * producer (Midnight Club LA's 0x7D4D) notifies the guard and then, in the same
 * run, waits on an event flag set by the jobs behind the guard. A parked walk
 * could only be resumed after the producer returned, so both waited forever.
 * Shutdown (running cleared) still ends the wait. Chains whose guards only the
 * PPU notifies keep the 20 s give-up. */
static volatile long s_jc_guard_passes[MAX_JOBCHAINS];   /* mnc: SPURS_JC_STATS, guards a walk got through */
static volatile long s_jc_guard_closed[MAX_JOBCHAINS];   /* ... of those, found closed on arrival */
static int jg_wait(u32 ea, int slot)
{
    int i = jg_find(ea);
    if (i < 0) return 1;
    int fast_polls = 0;   /* mnc: see the fast poll at the bottom of the loop */
    for (int spin = 0;; spin++) {                  /* ~20 s at 1 ms, see above */
        if (spin >= 20000 && !s_jobchains[slot].spu_guards) break;
        if (spin >= 20000 && !s_jobchains[slot].running) return 0;   /* mnc: Shutdown */
        if (s_jobguards[i].pending >= s_jobguards[i].reset) {
            /* Consume exactly one release worth of credits, so notifies that
             * arrived during the previous lap still count. */
            s_jobguards[i].pending -= s_jobguards[i].reset;
            if (!s_jobguards[i].auto_reset) s_jobguards[i].reset = 0;
            s_jobguards[i].count = s_jobguards[i].reset;
            vm_write32(ea, s_jobguards[i].count);
            s_jc_guard_passes[slot]++;
            if (fast_polls || spin) s_jc_guard_closed[slot]++;
            return 1;
        }
        /* mnc: a notify from the SPU. Jobs run the SPU library's
         * cellSpursJobGuardNotify, which decrements the guest ncount0 directly and
         * never reaches the host credits above. Zero in guest memory while the
         * host still expects notifies means the SPU released the guard: pass it,
         * and reload ncount0 from ncount1 when autoReset is set, as the job
         * manager does. (A PPU notify that empties the guard also writes 0, but
         * then pending >= reset and the branch above has already taken it.) */
        if (s_jobguards[i].reset && vm_read32(ea) == 0) {
            { static int s_log = -1; static volatile long s_logged;   /* mnc: debug */
              if (s_log < 0) { const char* e = getenv("SPURS_JC_LANES_LOG"); s_log = e ? atoi(e) : 0; }
              if (s_log && _InterlockedExchangeAdd(&s_logged, 1) < s_log)
                  printf("[jc-lanes] guard 0x%08X released by SPU after %d polls\n", ea, spin); }
            s_jobchains[slot].spu_guards = 1;
            s_jobguards[i].pending = 0;
            if (!s_jobguards[i].auto_reset) s_jobguards[i].reset = 0;
            s_jobguards[i].count = s_jobguards[i].reset;
            vm_write32(ea, s_jobguards[i].count);
            s_jc_guard_passes[slot]++;
            if (fast_polls || spin) s_jc_guard_closed[slot]++;
            return 1;
        }
        /* mnc: poll fast before falling back to 1 ms sleeps. Midnight Club LA
         * runs an 8-slot ring through this chain: render job 0x7D4D fills a
         * slot and releases its guard, the walker runs that slot's geometry
         * jobs, and job 0x4BE1 frees the slot through an event flag 0x7D4D
         * waits on. That is hundreds of guard waits a frame. When the walker
         * kept reaching each guard just before its release, every one cost a
         * full usleep(1000) (more with timer slack) and the game fell to
         * 1-2 fps until the timing happened to flip. The first polls now yield,
         * then sleep 50 us; only a guard closed for ~0.1 s goes to 1 ms steps,
         * which alone count toward the 20 s give-up. */
        static int s_fast_on = -1;   /* mnc: MNC_GUARD_FASTPOLL=0 restores plain 1 ms sleeps */
        if (s_fast_on < 0) { const char* e = getenv("MNC_GUARD_FASTPOLL"); s_fast_on = !(e && *e == '0'); }
        if (s_fast_on && fast_polls < 2000) {
            fast_polls++;
            spin--;   /* the loop's spin++ counts only the 1 ms steps */
#ifdef _WIN32
            Sleep(0);
#else
            if (fast_polls < 256) sched_yield(); else usleep(50);
#endif
            continue;
        }
#ifdef _WIN32
        Sleep(1);
#else
        usleep(1000);
#endif
    }
    printf("[cellSpurs] guard 0x%08X still closed after 20 s -- chain gives up\n", ea);
    return 0;
}

/* Tell the application a lap of chain work is done.
 *
 * Timing is the whole point here. The obvious place is after the walk
 * FINISHES, but a guarded chain never finishes: it loops back to its GUARD and
 * blocks for the next notify. Tokyo Jungle notifies the guard, then waits on
 * this queue, and would only notify again after the event arrives -- so
 * signalling at walker exit deadlocks both sides. Signal when the WORK
 * completes: at END, and on reaching a guard with jobs run this lap. */
/* __declspec(thread) for MSVC only: MinGW GCC ignores it, which would make
 * these process-wide. spurs_job.c and cellSpurs.c must agree. */
#if defined(_MSC_VER)
#  define SPURS_JOB_TLS __declspec(thread)
#else
#  define SPURS_JOB_TLS __thread
#endif
extern SPURS_JOB_TLS uint32_t g_spurs_job_mbox, g_spurs_job_mbox_intr, g_spurs_job_cmd;
extern SPURS_JOB_TLS int g_spurs_job_mbox_valid;

/* SPURS_EVENT_D3=<n>: probe. The value a job query returns to the PPU is read
 * from the completion event's data3 field (the guest stores r7 at sp+0xB8 and
 * reads the count back from sp+0xBC). This lets that be confirmed by observing
 * the returned count change, without having to guess the real value first. */
static int d3_probe_valid = 0;
static u64 spurs_event_data3_probe(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("SPURS_EVENT_D3");
                 d3_probe_valid = e ? 1 : 0; v = e ? atoi(e) : 0; }
    return (u64)(unsigned)v;
}

/* mnc: SPURS_JC_DONE_EVENTS=0: no event for a job that has ended. SPURS itself sends none, a job that has something to
 * tell sends it; the event is for titles that waited for one here. Where the attached queues are those of the SDK's
 * printf servers, as in Midnight Club LA, every job of the game woke two threads that took its event for a line to
 * print, looked for it in vain and answered. */
static volatile int s_jc_done_events_off;   /* SPURS_AB=doneev */
static int jc_done_events(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("SPURS_JC_DONE_EVENTS"); on = !(e && *e == '0'); }
    return on || s_jc_done_events_off;   /* the switch can only add the events to a run that has none */
}

static void jc_signal_done(u32 jc_ea, int job_index)
{
    if (!jc_done_events()) { g_spurs_job_mbox_valid = 0; return; }   /* mnc */
    /* Carry the job's mailbox answer in the completion event. On hardware the
     * SPU's outbound/interrupt mailbox is what the SPURS event delivers; a
     * synthetic payload means the caller reads back zero for whatever it
     * asked. Keep the chain EA in data1 for anything that used it.
     *
     * data2 is WHICH job finished: the PPU side of a job chain counts on it.
     * GT5P's audio service does
     *     do { JobGuardNotify; receive(q); i = data2; run_callback(i); }
     *     while (i + 1 < queued);
     * so a data2 pinned at 0 never ends that loop -- with the chain's lwmutex
     * held, which blocks the main thread's teardown behind it. A chain-level
     * signal (job_index < 0) sends 0. */
    u64 d2 = (u64)(unsigned)(job_index < 0 ? 0 : job_index);
    u64 mbox = 0, d3 = 0;
    (void)spurs_event_data3_probe();   /* prime d3_probe_valid */
    /* A PPU-side query submits a job and reads the reply out of the completion
     * event's data3 (the guest stores r7 at sp+0xB8 and reads the value back
     * from sp+0xBC, the low half). Tokyo Jungle asks each DSP module for its
     * input and output bus count this way -- commands 0x105 and 0x106 -- and
     * the SPU answers both in its outbound mailbox. We computed that mailbox
     * and then dropped it, pushing 0, so every module registered with a bus
     * count of 0 and the bus setup rejected the first bus it was asked for
     * ("sgxbus.c: out of range bus"): the check errors when count < requested,
     * and 0 < 1.
     *
     * Only the two count queries are forwarded. Neighbouring commands
     * (0x102/0x103/0x104) reply with LS ADDRESSES rather than counts, and
     * func_00201D38 stores each reply into module+0x1C/+0x20/+0x24. The
     * mailbox never goes in data2, which is the job index above: a mailbox
     * value there would end the consumer's wait early. */
    enum { SGX_Q_IN_BUSES = 0x105, SGX_Q_OUT_BUSES = 0x106 };
    const int answers_a_count = (g_spurs_job_cmd == SGX_Q_IN_BUSES ||
                                 g_spurs_job_cmd == SGX_Q_OUT_BUSES);
    if (g_spurs_job_mbox_valid) {
        mbox = g_spurs_job_mbox;
        d3 = g_spurs_job_mbox_intr; (void)d3;
        g_spurs_job_mbox_valid = 0;
    }
    for (int i = 0; i < s_spurs_event_queue_n; i++) {
        int rc = sys_event_queue_push_by_id(s_spurs_event_queue[i],
                                            SPURS_EVENT_PORT, jc_ea, d2,
                                            d3_probe_valid
                                                ? spurs_event_data3_probe()
                                                : (answers_a_count ? mbox : 0));
        static int n = 0;
        if (PS3_LOG_FIRST(n, 8))
            printf("[cellSpurs] chain 0x%08X job %d done -> event queue %u "
                   "(data2=%llu rc=%d)\n",
                   jc_ea, job_index, s_spurs_event_queue[i],
                   (unsigned long long)d2, rc);
    }
}

/* Where a walk stopped. halted: on an END/RET/ABORT word (cmd), which the next
 * walk reads again; otherwise parked on a closed guard or an idle stretch. */
static void jc_stop(int slot, u32 pc, u32 ret_pc, int halted, u64 cmd)
{
    s_jobchains[slot].pc       = pc;
    s_jobchains[slot].ret_pc   = ret_pc;
    s_jobchains[slot].halted   = halted;
    s_jobchains[slot].halt_cmd = cmd;
}

/* ---------------------------------------------------------------------------
 * mnc: job lanes -- run a chain's independent jobs on several host threads.
 *
 * On hardware a job chain is not run by one SPU. Every SPU the chain may use
 * (its priority table, capped by maxContention) grabs maxGrabbedJob commands at
 * a time and runs those jobs, so the jobs between two barriers (SYNC, LWSYNC,
 * GUARD, END...) run side by side, in no fixed order. The walker here ran them
 * one after another on its single thread. Midnight Club LA queues a few
 * thousand short 0x91DB jobs a frame on one chain while its render job waits
 * for an event flag those jobs set, so that one host thread was the frame rate.
 *
 * The walker now collects the jobs up to the next barrier into a batch and runs
 * it on "lanes", one per SPU the chain may use: the walker is lane 0 and pool
 * threads take the others. Each lane plays one SPU: it keeps that SPU's number
 * (LS 0x1C8 via spurs_job_set_spu_num, which per-SPU rings depend on) and
 * grabs the next unrun job of the batch, in command order, until none is left.
 * When every lane is done, the walker sends the per-job completion events in
 * command order, carrying each job's own mailbox answer, as the serial walk
 * did. A chain with maxContention 1, or a priority table that allows one SPU,
 * keeps the serial walk. SPURS_JC_LANES=<n> caps the lanes (1 = serial).
 * Windows builds keep the serial walk (no pool there).
 * -----------------------------------------------------------------------*/
#define JC_SPUS_MAX     6     /* SPUs a SPURS instance can have */
#define JC_LANES_MAX    12    /* mnc: host lanes of one batch; more than the SPUs only for a shared chain (jc_share_lanes) */
#define JC_BATCH_MAX    64    /* jobs collected before a batch is run anyway */
#define JC_STREAM_MAX   128   /* mnc: the same for a streamed batch, see jc_stream_on */
#define JC_AHEAD_MAX    1024  /* mnc: jobs a batch that runs ahead of barriers can have unfinished, see jc_ahead_on; a power of two */
#define JC_SPREAD_MAX   8192  /* mnc: the same for a chain whose jobs each start on a lane at once, see jc_place */
#define JC_POOL_THREADS 20    /* shared by every chain; lane 0 never needs one (mnc: 8 -> 20: 5 geometry, 4 race and 8 task manager lanes) */

/* One job of a batch, and what its run left in the lane's thread-locals. */
/* mnc: what ended a batch (SPURS_JC_STATS). */
enum { JC_FLUSH_FULL, JC_FLUSH_ZERO, JC_FLUSH_SYNC, JC_FLUSH_FLUSH, JC_FLUSH_JOBLIST,
       JC_FLUSH_GUARD, JC_FLUSH_END, JC_FLUSH_OTHER, JC_FLUSH_CAUSES };

typedef struct {
    u32 job_ea;
    int idx;                  /* the chain's job index (completion data2) */
    uint32_t mbox, mbox_intr, cmd;
    int mbox_valid;
    int after_all;            /* mnc: jc_ahead_on: starts only once every job before it has ended */
    int claimed;              /* mnc: such a job has been given to a thread (under turn_mu) */
} jc_batch_job;

typedef struct {
    /* mnc: job k is in jobs[jc_place(b, k)]. Only a batch that runs ahead of
     * barriers ever has more than JC_STREAM_MAX of them, and uses the places again. */
    jc_batch_job jobs[JC_SPREAD_MAX];
    int places;               /* mnc: how many of them this batch uses, JC_AHEAD_MAX or JC_SPREAD_MAX */
    volatile int count;       /* mnc: grows while a streamed batch is open, under turn_mu */
    volatile long next;       /* next job a lane grabs */
    u32 size_desc, spurs_ea, jc_ea;
    u32 lane_spu[JC_LANES_MAX];
    int lanes;
    int slot;                 /* mnc: the chain's place in s_jobchains (SPURS_JC_STATS) */
    int why;                  /* mnc: what ended the batch, a JC_FLUSH_* (SPURS_JC_STATS) */
#ifndef _WIN32
    pthread_mutex_t mu;       /* guards running/closed */
    pthread_cond_t cv;
    int running;              /* pool lanes inside jc_lane_run */
    int closed;               /* the walker is done: queued lanes must not start */
    struct jc_stats_row* stats;   /* SPURS_JC_STATS row of this chain, or NULL */
    /* mnc: lanes that share an SPU number, see jc_turn_wait. rings = the distinct
     * SPU numbers (lane l runs as SPU lane_spu[l % rings]); 0 = nothing shared. */
    int rings;
    pthread_mutex_t turn_mu;                         /* guards next, turn_issued, turn_finished */
    int turn_issued[JC_LANES_MAX];                   /* tickets handed out, per ring */
    u8 turn_finished[JC_LANES_MAX][JC_SPREAD_MAX];    /* [ring][t, taken like jobs[]]: the job with ticket t has ended */
    volatile int turn_done[JC_LANES_MAX];            /* every ticket below this has ended */
    volatile int open;        /* mnc: a streamed batch the walker still adds jobs to, see jc_stream_on */
    int queued;               /* pool lanes asked for */
    /* mnc: a batch that runs ahead of barriers, see jc_ahead_on */
    int ahead;                /* this batch is one */
    int spread;               /* mnc: of a chain whose jobs each start on a lane at once, see jc_spread_lanes */
    u8 finished[JC_SPREAD_MAX];   /* taken like jobs[]: the job has ended (under turn_mu) */
    volatile int done;        /* every job below this has ended (written under turn_mu) */
    int signalled;            /* every job below this has had its completion sent (the walker's own) */
    int lanes_in;             /* atomic: bit l = pool lane l is asked for or running */
    int lanes_idle;           /* atomic: pool lanes in the batch that look for a job */
    long long start_ns, job_ns0, wait_ns0;           /* SPURS_JC_STATS: the batch's start and the row's sums then */
#endif
} jc_batch;

/* mnc: where job k of a batch is kept, or ticket k of a ring. A place is free again once every job
 * before it has ended, so one long job at the front holds up the whole chain when the places run
 * out. Midnight Club LA mixes a car's paint, one job of 60 to 370 ms, into a chain that gets about
 * 65 short jobs a frame: with 1024 places the chain stood still from the 16th frame on, and the
 * game with it, whenever a race was loaded. */
static inline int jc_place(const jc_batch* b, long k)
{
    return (int)(k & (b->places - 1));
}

#ifndef _WIN32
/* mnc: SPURS_JC_STATS=1 prints, about every two seconds and for each chain, how
 * its batches ran. It answers "is this chain short of jobs or short of lanes":
 *   run   share of the time the lanes were running a batch
 *   done  share spent sending the completions afterwards
 *   gap   share between one batch's end and the next one's start (the walker
 *         reading commands, or the chain waiting for the title to feed it)
 *   use   time inside jobs / (run time x lanes): 100% = every lane busy
 *   pool  share of the jobs that a pool lane ran (the rest ran on the walker)
 * One walker runs a chain at a time, so only the two fields the pool lanes
 * touch are atomic. */
#define JC_STATS_CHAINS 16
typedef struct jc_stats_row {
    u32 jc_ea;
    long long job_ns;            /* atomic: time inside jobs, all lanes */
    long long turn_wait_ns;      /* atomic: of that, waiting for a turn (jc_turn_wait) */
    long pool_jobs;              /* atomic: jobs run by a pool lane */
    long batches, jobs;
    long batch_min, batch_max;   /* smallest and largest batch of the window */
    long flush_by[JC_FLUSH_CAUSES];   /* batches of the window by what ended them */
    long guard_passes, guard_closed;   /* s_jc_guard_* when the window began */
    long long run_ns, done_ns, gap_ns;
    long long last_end_ns, window_start_ns;
    /* mnc: the same for the batches that were full (JC_BATCH_MAX jobs): the chain behind its feeder */
    long full_batches;
    long long full_run_ns, full_lane_ns;      /* run time, and run time x lanes */
    long long full_job_ns, full_wait_ns;      /* time inside their jobs; of that, waiting for a turn */
    /* per-frame load, see jc_stats_frame_step */
    unsigned long frame_flip;    /* flip count when the frame being counted began */
    long long frame_start_ns;
    long frame_jobs;             /* jobs since that flip */
    long frames;                 /* whole frames closed in this window */
    long frame_jobs_min, frame_jobs_max;
    double sum_ms, sum_jobs, sum_ms_ms, sum_ms_jobs;   /* for the least-squares line */
} jc_stats_row;
static jc_stats_row    s_jc_stats[JC_STATS_CHAINS];
static pthread_mutex_t s_jc_stats_mu = PTHREAD_MUTEX_INITIALIZER;

static long long jc_stats_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

/* SPURS_JC_STATS: 0 or unset = off, 1 = the window lines, 2 = every frame too. */
static int jc_stats_level(void)
{
    static int s_level = -1;
    if (s_level < 0) { const char* e = getenv("SPURS_JC_STATS"); const int v = e ? atoi(e) : 0; s_level = v > 0 ? v : 0; }
    return s_level;
}

/* Frames the title has flipped, counted by the video backend. Weak: a backend
 * without the counter leaves the per-frame figures out. */
extern unsigned long g_rsx_guest_flip_count __attribute__((weak));

/* Relate the chain's load to frames. Jobs are counted from one flip to the
 * next; a window then gives the mean per frame and the least-squares line
 *   jobs = base + per_ms * frame time.
 * A chain whose work is per frame has per_ms near 0 (the same jobs however
 * long the frame took); one fed by the clock has base near 0. Called once a
 * batch, so a frame's edges are a batch (under a millisecond) loose. */
static void jc_stats_frame_step(jc_stats_row* row, int jobs, long long now_ns)
{
    if (!&g_rsx_guest_flip_count) return;
    row->frame_jobs += jobs;
    const unsigned long flips = __atomic_load_n(&g_rsx_guest_flip_count, __ATOMIC_RELAXED);
    if (flips == row->frame_flip) return;
    if (row->frame_start_ns && flips == row->frame_flip + 1) {     /* exactly one frame */
        const double ms = (double)(now_ns - row->frame_start_ns) / 1e6;
        const double n  = (double)row->frame_jobs;
        if (!row->frames || row->frame_jobs < row->frame_jobs_min) row->frame_jobs_min = row->frame_jobs;
        if (!row->frames || row->frame_jobs > row->frame_jobs_max) row->frame_jobs_max = row->frame_jobs;
        row->frames++;
        row->sum_ms += ms; row->sum_jobs += n; row->sum_ms_ms += ms * ms; row->sum_ms_jobs += ms * n;
        if (jc_stats_level() > 1)
            printf("[jc-frame] chain 0x%08X ms=%.2f jobs=%ld\n", row->jc_ea, ms, row->frame_jobs);
    }
    row->frame_flip = flips;
    row->frame_start_ns = now_ns;
    row->frame_jobs = 0;
}

/* mnc: the same window for each program of a chain (told apart by its binary's
 * address): how often, how long a run takes, the longest one, and how long after
 * the start of its batch a job began. The first JC_STATS_PROGRAMS seen get a row. */
#define JC_STATS_PROGRAMS 64
static struct { unsigned long long key; long jobs; long long run_ns, longest_ns, began_ns; } s_jc_programs[JC_STATS_PROGRAMS];

static void jc_stats_program_add(u32 jc_ea, u32 binary_ea, long long run_ns, long long began_ns)
{
    const unsigned long long key = ((unsigned long long)jc_ea << 32) | binary_ea;
    for (int i = 0; i < JC_STATS_PROGRAMS; i++) {
        unsigned long long owner = __atomic_load_n(&s_jc_programs[i].key, __ATOMIC_RELAXED);
        if (!owner && __atomic_compare_exchange_n(&s_jc_programs[i].key, &owner, key, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            owner = key;
        if (owner != key) continue;
        __atomic_fetch_add(&s_jc_programs[i].jobs, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&s_jc_programs[i].run_ns, run_ns, __ATOMIC_RELAXED);
        __atomic_fetch_add(&s_jc_programs[i].began_ns, began_ns, __ATOMIC_RELAXED);
        if (run_ns > __atomic_load_n(&s_jc_programs[i].longest_ns, __ATOMIC_RELAXED))
            __atomic_store_n(&s_jc_programs[i].longest_ns, run_ns, __ATOMIC_RELAXED);
        return;
    }
}

static void jc_stats_programs_print(u32 jc_ea, double secs)
{
    for (int i = 0; i < JC_STATS_PROGRAMS && s_jc_programs[i].key; i++) {
        if ((u32)(s_jc_programs[i].key >> 32) != jc_ea) continue;
        const long jobs = __atomic_exchange_n(&s_jc_programs[i].jobs, 0, __ATOMIC_RELAXED);
        const long long run_ns = __atomic_exchange_n(&s_jc_programs[i].run_ns, 0, __ATOMIC_RELAXED);
        const long long began_ns = __atomic_exchange_n(&s_jc_programs[i].began_ns, 0, __ATOMIC_RELAXED);
        const long long longest_ns = __atomic_exchange_n(&s_jc_programs[i].longest_ns, 0, __ATOMIC_RELAXED);
        if (jobs)
            printf("[jc-stats]   chain 0x%08X program 0x%08X: %.0f/s run=%.0fus longest=%.0fus began=%.0fus\n",
                   jc_ea, (u32)s_jc_programs[i].key, (double)jobs / secs, (double)run_ns / 1000.0 / (double)jobs,
                   (double)longest_ns / 1000.0, (double)began_ns / 1000.0 / (double)jobs);
    }
}

/* The chain's row, made on first use; NULL when the statistics are off or the
 * table is full. */
static jc_stats_row* jc_stats_row_for(u32 jc_ea)
{
    if (!jc_stats_level()) return NULL;
    jc_stats_row* row = NULL;
    pthread_mutex_lock(&s_jc_stats_mu);
    for (int i = 0; i < JC_STATS_CHAINS && !row; i++) {
        if (s_jc_stats[i].jc_ea == jc_ea) row = &s_jc_stats[i];
        else if (!s_jc_stats[i].jc_ea) { s_jc_stats[i].jc_ea = jc_ea; row = &s_jc_stats[i]; }
    }
    pthread_mutex_unlock(&s_jc_stats_mu);
    return row;
}

/* Close one batch in the row and print the window when it is two seconds old. */
static void jc_ab_window(double jobs_per_sec);   /* SPURS_AB, further down */
static u32 s_jc_share_ea;
static void jc_stats_batch_done(jc_stats_row* row, const jc_batch* b, long long start_ns, long long ran_ns,
                                long long job_ns_before, long long wait_ns_before)
{
    const long long end_ns = jc_stats_now_ns();
    if (b->why == JC_FLUSH_FULL) {   /* mnc: a full batch, streamed or not */
        /* one walker runs a chain at a time, so what the two counters gained is this batch's */
        row->full_batches++;
        row->full_run_ns  += ran_ns - start_ns;
        row->full_lane_ns += (ran_ns - start_ns) * b->lanes;
        row->full_job_ns  += __atomic_load_n(&row->job_ns, __ATOMIC_RELAXED) - job_ns_before;
        row->full_wait_ns += __atomic_load_n(&row->turn_wait_ns, __ATOMIC_RELAXED) - wait_ns_before;
    }
    if (row->last_end_ns) row->gap_ns += start_ns - row->last_end_ns;
    row->last_end_ns = end_ns;
    row->run_ns  += ran_ns - start_ns;
    row->done_ns += end_ns - ran_ns;
    row->batches++;
    row->jobs += b->count;
    row->flush_by[b->why]++;
    if (!row->batch_min || b->count < row->batch_min) row->batch_min = b->count;
    if (b->count > row->batch_max) row->batch_max = b->count;
    jc_stats_frame_step(row, b->count, end_ns);
    if (!row->window_start_ns) row->window_start_ns = start_ns;
    const long long window_ns = end_ns - row->window_start_ns;
    if (window_ns < 2000000000ll) return;
    const long long job_ns = __atomic_exchange_n(&row->job_ns, 0, __ATOMIC_RELAXED);
    const long long turn_wait_ns = __atomic_exchange_n(&row->turn_wait_ns, 0, __ATOMIC_RELAXED);
    if (turn_wait_ns)
        printf("[jc-stats] chain 0x%08X turn_wait=%.0f%% of the time inside jobs\n",
               row->jc_ea, job_ns ? 100.0 * (double)turn_wait_ns / (double)job_ns : 0.0);
    const long pool_jobs   = __atomic_exchange_n(&row->pool_jobs, 0, __ATOMIC_RELAXED);
    const double secs = (double)window_ns / 1e9;
    printf("[jc-stats] chain 0x%08X lanes=%d batches=%.0f/s jobs=%.0f/s per_batch=%.1f run=%.0f%% done=%.0f%% gap=%.0f%% use=%.0f%% pool=%.0f%%\n",
           row->jc_ea, b->lanes, (double)row->batches / secs, (double)row->jobs / secs,
           (double)row->jobs / (double)row->batches,
           100.0 * (double)row->run_ns / (double)window_ns, 100.0 * (double)row->done_ns / (double)window_ns,
           100.0 * (double)row->gap_ns / (double)window_ns,
           row->run_ns ? 100.0 * (double)job_ns / ((double)row->run_ns * (double)b->lanes) : 0.0,
           row->jobs ? 100.0 * (double)pool_jobs / (double)row->jobs : 0.0);
    if (row->full_batches)
        printf("[jc-stats] chain 0x%08X full batches: %ld, %.0f%% of the time, %.0f%% of the jobs, use=%.0f%%, turn_wait=%.0f%% of the time inside their jobs\n",
               row->jc_ea, row->full_batches, 100.0 * (double)row->full_run_ns / (double)window_ns,
               row->jobs ? 100.0 * (double)row->flush_by[JC_FLUSH_FULL] * JC_BATCH_MAX / (double)row->jobs : 0.0,
               row->full_lane_ns ? 100.0 * (double)row->full_job_ns / (double)row->full_lane_ns : 0.0,
               row->full_job_ns ? 100.0 * (double)row->full_wait_ns / (double)row->full_job_ns : 0.0);
    row->full_batches = 0;
    row->full_run_ns = row->full_lane_ns = row->full_job_ns = row->full_wait_ns = 0;
    if (s_jc_share_ea && row->jc_ea == s_jc_share_ea) jc_ab_window((double)row->jobs / secs);
    jc_stats_programs_print(row->jc_ea, secs);   /* mnc */
    if (row->frames > 2) {
        const double n = (double)row->frames;
        const double spread = n * row->sum_ms_ms - row->sum_ms * row->sum_ms;
        const double per_ms = spread > 0.0 ? (n * row->sum_ms_jobs - row->sum_ms * row->sum_jobs) / spread : 0.0;
        printf("[jc-stats] chain 0x%08X frames=%ld frame_ms=%.1f jobs_per_frame=%.0f (%ld..%ld) line: %.0f + %.1f per ms\n",
               row->jc_ea, row->frames, row->sum_ms / n, row->sum_jobs / n, row->frame_jobs_min, row->frame_jobs_max,
               (row->sum_jobs - per_ms * row->sum_ms) / n, per_ms);
    }
    {   /* guards: how often the walk reached one before the title had released it */
        const long passes = s_jc_guard_passes[b->slot], closed = s_jc_guard_closed[b->slot];
        const long dp = passes - row->guard_passes, dc = closed - row->guard_closed;
        if (dp > 0)
            printf("[jc-stats] chain 0x%08X batch=%ld..%ld jobs guards=%.0f/s closed_on_arrival=%.0f%%\n",
                   row->jc_ea, row->batch_min, row->batch_max, (double)dp / secs, 100.0 * (double)dc / (double)dp);
        printf("[jc-stats] chain 0x%08X batches ended by: full=%ld zero=%ld sync=%ld flush=%ld joblist=%ld guard=%ld end=%ld other=%ld\n",
               row->jc_ea, row->flush_by[JC_FLUSH_FULL], row->flush_by[JC_FLUSH_ZERO], row->flush_by[JC_FLUSH_SYNC],
               row->flush_by[JC_FLUSH_FLUSH], row->flush_by[JC_FLUSH_JOBLIST], row->flush_by[JC_FLUSH_GUARD],
               row->flush_by[JC_FLUSH_END], row->flush_by[JC_FLUSH_OTHER]);
        memset(row->flush_by, 0, sizeof(row->flush_by));
        row->guard_passes = passes; row->guard_closed = closed;
        row->batch_min = row->batch_max = 0;
    }
    row->frames = 0;
    row->sum_ms = row->sum_jobs = row->sum_ms_ms = row->sum_ms_jobs = 0.0;
    row->batches = row->jobs = 0;
    row->run_ns = row->done_ns = row->gap_ns = 0;
    row->window_start_ns = end_ns;
}
#endif

#ifndef _WIN32
/* mnc: SPURS_AB=<what> (a measuring aid, needs SPURS_JC_STATS and SPURS_JC_SHARE).
 * Turns one change off and on again with each stats window (about 2 s) of the
 * shared chain and prints "[jc-ab] <what>=<0|1> jobs=<n>/s" for each window.
 * What a title draws drifts from second to second by more than these changes
 * are worth, so two runs cannot be compared. Windows side by side in one run
 * can.
 *   put      a turn ends at the job's first PUTLLUC (needs ":put" set)
 *   lanes    off = one lane fewer for each SPU number
 *   wake     PS3RECOMP_SPURS_WORKER_WAKE (start with it set to 1)
 *   seen     off = every commit on the request line wakes the coordinator
 *   fifo     the RSX walker's loop for runs of method words (libs/video/cellGcmSys.c)
 *   fpscan   fragment programs found by content (libs/video/rsx_fp_decompiler.c)
 *   sview    the surface view hints (libs/video/rsx_vulkan_backend.c)
 *   m3d      the walker leaves out 3D method calls that cannot act (libs/video/cellGcmSys.c)
 *   crun     transform-constant uploads dispatched as one run (libs/video/cellGcmSys.c)
 *   hdr      the walker's short path for commands that only set engine state (libs/video/cellGcmSys.c)
 *   spin     lanes and the walker spin between batches for SPURS_JC_SPIN_US before they sleep (jc_spin_us)
 *   kick     a put kick leaves the walker's event alone while an earlier one is pending (libs/video/cellGcmSys.c)
 *   dec      counting delay loops read the decrementer every SPU_DEC_DELAY_EVERY passes, not in every one
 *            (spu_dec_delay_reads in runtime/spu/spu_helpers.h)
 *   mfc      a plain GET or PUT skips the transfer diagnostics (mfc_short_transfer in runtime/spu/spu_dma.h)
 *   wrch     spu_wrch's frameless parameter writes, and with them the short GET/PUT and tag update
 *            (runtime/spu/spu_channels.c)
 *   swake    with PS3RECOMP_SPURS_STORE_WAKE=1: SPU atomic stores leave the coordinator's wake to the
 *            line commit hooks (spurs_request_line_written)
 *   vsc      a draw copies only the vertex constant rows its program can read (libs/video/rsx_draw_engine.c)
 *   dmemo    a draw looks its programs up once, takes the vertex program's analysis from the memo of its
 *            bytes, and widens 16-bit index runs eight at a time (libs/video/rsx_draw_engine.c)
 *   ncull    a port's native replacement of the Edge geometry job's triangle cull runs in place of the
 *            lifted function (only where the port has one and has turned it on)
 *   stream   SPURS_JC_STREAM (start with it set to 1)
 *   nsub     a port's native replacement of its render job's geometry submit runs in place of the lifted
 *            function (only where the port has one and has turned it on)
 *   dhelp    PS3RECOMP_ENG_DRAW_HELPER (start with it set to 1)
 *   direct   triangle lists whose indices go to the GPU without lists between
 *   ahead    SPURS_JC_AHEAD (start with it set)
 *   drec     draws recorded on the vertex thread (start with PS3RECOMP_ENG_DRAW_HELPER=2)
 *   pnowait  a present submits the frame's last batch and does not wait for the GPU
 *   alt      a second lift of a job image (spu_workload_set_alternative)
 *   spread   SPURS_JC_SPREAD (start with it set)
 *   qpop     a blocked cellSpursQueuePopBody looks again after microseconds, not after 200 (spurs_queue_pop_pause)
 *   crowd    far traffic and pedestrians rest in most frames (the port's traffic pace); off = all of them every frame
 *   jobend   an SPU job gives back only what it took; off = its DMA engine and its place among the reservations every time
 *   fill     the draw queue's second thread reads the vertices; off = its first thread does everything
 *   qslots   how many draws the RSX thread may be ahead of the thread behind it: 256, or 64 as before
 *            (libs/video/rsx_draw_queue.h)
 *   pvalues  the port's render job sends the values of a fragment program, not the program with the
 *            values in it (libs/video/rsx_pixel_values.h)
 *   cmesh    a port's native replacement of the quick tests in its collision task
 *   pkick    an SPU transfer over the park the RSX walker stopped on wakes it (libs/video/cellGcmSys.c)
 *   irun     vertex data in the command buffer copied as one run, and draws taken by the walker's short path
 *            (libs/video/cellGcmSys.c)
 *   nops     NOPs between commands passed over by the walker's short path (libs/video/cellGcmSys.c)
 *   mrest    a mesh that has stayed the same for a while is compared with guest memory in one frame of four
 *            (libs/video/rsx_draw_engine.c)
 *   kunit    texture units decoded once for each setting of their registers (the same)
 *   smemo    surface, viewport and render state decoded once for several draws (the same)
 *   quiet    commands that only set registers taken after one look at a table (libs/video/cellGcmSys.c)
 *   pref     the RSX walker fetches the commands ahead of it into the cache (the same)
 *   fbs      up to 512 framebuffers kept, off = 64 as before (libs/video/rsx_vulkan_backend.c)
 *   cedge    the port's quick collision tests also look for a plane along an edge of the box and one of the triangle
 *   probes   the port shares the traffic's probes out evenly over their eight jobs, off = the game's split
 *   view     the port leaves out meshes that lie wholly outside the view, off = the renderer gets them
 *   shadows  the port draws the far shadow maps less often than every frame, off = every frame
 *   arrays   the port's meshes name only the vertex attributes they have, off = all sixteen (RSX_DSP_MESH_ARRAYS)
 *   look     threads with nothing to do look for work as long as PS3RECOMP_ENG_DRAW_HELPER_SPINS and
 *            SPURS_JC_SPREAD_SPIN_US say, off = as long as without these two (start with them set)
 *   sound    the port's native parts of the sound mixer, its effects and its MP3 decoder. "silent" tells how many
 *            of the window's sound blocks held nothing but zeros
 *   qwake    the threads of the draw queue are woken for several entries at a time, and the RSX walker sleeps while it
 *            waits for them (libs/video/rsx_draw_queue.h)
 *   tsettle  textures that never change get the full hash less often (rsx_draw_engine.c)
 *   jobls    SPURS_JOB_LS_CLEAR=0 and SPURS_JOB_KEEP_BINARY=1 (start with them set), off = every job gets a cleared local
 *            store and a new copy of its binary (runtime/spu/spurs_job.c)
 *   ringwait the render job sleeps while a ring is full, off = it counts (port, mnc_ring_wait.cpp)
 *   qbatch   a thread of the draw queue is woken once for the entry somebody waits for, off = for each one before it too
 *   qspin    PS3RECOMP_ENG_DRAW_HELPER_WAIT_SPINS as set, off = its default (libs/video/rsx_draw_queue.h)
 *   line     the rivals' planner looks at obstacles, road and speeds in the port's own code (mnc_driver_*.cpp)
 *   upscale  the upscaler as set, off = none. Everything is made anew at each switch, so there is a hitch
 *   fast     the upscaler FAST, off = FSR 3 PERFORMANCE. Both stay made, so there is none
 *   srgb     textures in sRGB are read through views that decode them, off = the pixel programs do
 *            (libs/video/rsx_vk_texture_gamma.h)
 *   trees    the pictures of distant trees are drawn 30 times a second (mnc_tree_pictures.cpp), off = as the game does, by frames
 *   oviews   the port's own test for which views see an object, off = the translated one (mnc_object_views.cpp)
 *   same     nothing: its lines (CPU time, jobs and draws a frame) are for comparing two builds, whose runs never show
 *            the same scene, by what a job and a draw cost
 *   qlabel   a write the guest may wait for lets the threads of the draw queue sleep on for up to 0.1 ms
 *   calm     SPURS_JC_AHEAD_IDLE_US and SPURS_JC_STREAM_IDLE_US (start with them set), off = 20 and 60
 *   doneev   SPURS_JC_DONE_EVENTS=0 (start with it set to 0), off = an event for every job that ends
 *   wcuts    nops, mrest, kunit, smemo, quiet and pref together: each is worth about as much as the noise
 *   tlanes   off = four lanes for every chain of SPURS_JC_SPREAD but the first, on = as many as it says
 *   slow     no change on trial but a question: which thread is the frame waiting for? Every other
 *            window one stage is held up for a fixed time per piece of work, and what that costs the
 *            whole says how much a gain of the same size there would be worth. Prints the stage:
 *            0 none, 1 the RSX walker (per draw), 2 the shared chain's lanes (per job), 3 the port's
 *            geometry submit (per call), 4 the thread that flips (per frame), 5 the engine's vertex
 *            thread (per draw). SPURS_SLOW=<cycles for 1>:<2>:<3>:<4>:<5>, in time-stamp counter cycles; :<6> the game's main thread (per frame, needs MNC_THREAD_DUMP); the default is about 8% of a 3.7 GHz
 *            core for each in Midnight Club LA */
enum { JC_AB_NONE, JC_AB_PUT, JC_AB_LANES, JC_AB_WAKE, JC_AB_SEEN, JC_AB_FIFO, JC_AB_FPSCAN, JC_AB_SVIEW, JC_AB_M3D, JC_AB_CRUN, JC_AB_HDR,
       JC_AB_SPIN, JC_AB_KICK, JC_AB_DEC, JC_AB_MFC, JC_AB_WRCH, JC_AB_SWAKE, JC_AB_VSC, JC_AB_DMEMO, JC_AB_NCULL, JC_AB_STREAM, JC_AB_NSUB, JC_AB_DHELP, JC_AB_DIRECT, JC_AB_AHEAD, JC_AB_SLOW, JC_AB_DREC, JC_AB_PNOWAIT, JC_AB_ALT, JC_AB_SPREAD, JC_AB_RCMD, JC_AB_RLOAD, JC_AB_QPOP, JC_AB_MESH, JC_AB_DSET, JC_AB_GWAIT, JC_AB_TCHECK, JC_AB_WALKER, JC_AB_PSTEP, JC_AB_PLAN, JC_AB_PRUN, JC_AB_PACE, JC_AB_TWAIT, JC_AB_VBLANK, JC_AB_RSHORT, JC_AB_HLOOP, JC_AB_QSLOTS, JC_AB_PVALUES, JC_AB_PMEMO, JC_AB_CMESH, JC_AB_TLANES, JC_AB_IRUN, JC_AB_PKICK, JC_AB_FILL, JC_AB_JOBEND, JC_AB_CROWD, JC_AB_NOPS, JC_AB_MREST, JC_AB_KUNIT, JC_AB_QUIET, JC_AB_PREF, JC_AB_SMEMO, JC_AB_WCUTS, JC_AB_FBS, JC_AB_CEDGE, JC_AB_PROBES, JC_AB_VIEW, JC_AB_SHADOWS, JC_AB_ARRAYS, JC_AB_LOOK, JC_AB_LINE, JC_AB_UPSCALE, JC_AB_SOUND, JC_AB_DONEEV, JC_AB_QWAKE, JC_AB_CALM, JC_AB_TSETTLE, JC_AB_QLABEL, JC_AB_SAME, JC_AB_JOBLS, JC_AB_RINGWAIT, JC_AB_QBATCH, JC_AB_QSPIN, JC_AB_OVIEWS, JC_AB_TREES, JC_AB_FAST, JC_AB_SRGB };
extern int g_spu_mfc_short_off;                    /* runtime/spu/spu_channels.c */
void spu_wrch_short_set(int on);
extern volatile int g_gcm_program_run_off;         /* the same */
extern volatile int g_gcm_header_loop_off;         /* the same */
extern volatile int g_gcm_inline_run_off;          /* the same */
extern volatile int g_gcm_nop_run_off;             /* the same */
extern volatile int g_rsx_mesh_rest_off;           /* libs/video/rsx_draw_engine.c */
extern volatile int g_rsx_known_units_off;         /* the same */
extern volatile int g_rsx_state_memo_off;          /* the same */
extern volatile int g_vk_few_framebuffers;         /* libs/video/rsx_vulkan_backend.c */
extern volatile int g_gcm_quiet_run_off;           /* libs/video/cellGcmSys.c */
extern volatile int g_gcm_prefetch_off;            /* the same */
extern volatile int g_gcm_park_kick_off;           /* the same */
extern volatile int g_gcm_constant_run_off;        /* libs/video/cellGcmSys.c */
extern volatile int g_gcm_header_fast_off;
extern volatile int g_gcm_kick_pending_off;
extern uint32_t g_spu_dec_delay_mask;
uint32_t spu_dec_delay_configured_mask(void);
extern volatile int g_gcm_engine_run_off;
extern volatile int g_rsx_fp_scan_content_off;     /* libs/video/rsx_fp_decompiler.c */
extern volatile int g_vk_surface_view_hint_off;    /* libs/video/rsx_vulkan_backend.c */
extern volatile int g_gcm_3d_filter_off;           /* libs/video/cellGcmSys.c */
extern volatile int g_rsx_vs_constant_runs_off;    /* libs/video/rsx_draw_engine.c */
extern volatile int g_rsx_draw_memo_off;           /* libs/video/rsx_draw_engine.c */
extern volatile int g_rsx_draw_helper_off;         /* the same */
extern volatile int g_rsx_draw_direct_off;         /* the same */
extern volatile int g_rsx_draw_record_off;         /* the same */
extern volatile int g_vk_present_wait;             /* libs/video/rsx_vulkan_backend.c */
volatile int g_spu_native_cull_off;                /* read by the port's cull hook */
volatile int g_spu_collision_mesh_off;             /* read by the port's collision task hook */
volatile int g_spu_native_submit_off;              /* read by the port's geometry submit hook */
volatile int g_spu_geometry_gpu_off;               /* the same, for the meshes it has drawn without a job */
volatile int g_spu_render_loaders_off;             /* read by the port's render job loaders */
volatile int g_spu_render_commands_off;            /* the same, for its commands */
volatile int g_spu_render_short_commands_off;      /* read by the port's render job */
volatile int g_spu_render_pixel_values_off;        /* the same */
volatile unsigned g_ps3_vblank_ns;                /* read by the frame clock: nanoseconds between vblanks, 0 = as set */
volatile int g_ppu_task_spin_off;                 /* read by the port's wait for a task */
volatile int g_ppu_crowd_pace_off;                /* read by the port's traffic pace */
volatile int g_spu_collision_edges_off;           /* read by the port's collision tests */
volatile int g_ppu_probe_split_off;               /* read by the port's split of the traffic's probes */
volatile int g_spu_mesh_view_off;                 /* read by the port's geometry submit */
volatile int g_spu_mesh_arrays_off;               /* the same */
volatile int g_ppu_shadow_pace_off;               /* read by the port's pacing of the shadow maps */
volatile int g_ppu_paced_updates_off;             /* read by the port's pacing of once-a-frame work */
volatile int g_spu_driver_plan_off;               /* read by the port's share of planning for the rival drivers */
volatile int g_spu_driver_line_off;               /* read by the port's native parts of that planning */
volatile int g_spu_sound_native_off;              /* read by the port's native parts of the sound mixer */
volatile int g_spu_ring_wait_off;                 /* read by the port's mnc_ring_wait.cpp */
volatile int g_ppu_tree_pace_off;                 /* read by the port's mnc_tree_pictures.cpp */
volatile int g_spu_object_views_off;              /* read by the port's mnc_object_views.cpp */
volatile int g_ppu_physics_steps_off;              /* read by the port's choice of physics steps in a frame */
/* SPURS_AB=slow: the cycles each stage is held up by in this window, 0 = not */
extern volatile int g_rsx_unit_memo_off;           /* libs/video/rsx_draw_engine.c */
extern volatile unsigned int g_rsx_queue_limit;    /* libs/video/rsx_draw_queue.h: 0 = all slots */
extern volatile unsigned int g_rsx_draw_slow;      /* libs/video/rsx_draw_engine.c */
extern volatile unsigned int g_rsx_draw_later_slow; /* the same */
extern volatile unsigned int g_gcm_flip_slow;      /* libs/video/cellGcmSys.c */
volatile unsigned int g_spu_native_submit_slow;    /* read by the port's geometry submit hook */
volatile unsigned int g_ppu_main_frame_slow;       /* read by the port at the start of a main-loop frame */
static volatile unsigned int s_jc_lane_slow;
static int s_jc_ab_what = -1;
static volatile int s_jc_ab_on = 1;     /* the change under test is on in this window */

static int jc_ab_what(void)
{
    if (s_jc_ab_what < 0) {
        const char* e = getenv("SPURS_AB");
        s_jc_ab_what = !e ? JC_AB_NONE : !strcmp(e, "put") ? JC_AB_PUT : !strcmp(e, "lanes") ? JC_AB_LANES :
                       !strcmp(e, "wake") ? JC_AB_WAKE : !strcmp(e, "seen") ? JC_AB_SEEN :
                       !strcmp(e, "fifo") ? JC_AB_FIFO : !strcmp(e, "fpscan") ? JC_AB_FPSCAN :
                       !strcmp(e, "sview") ? JC_AB_SVIEW : !strcmp(e, "m3d") ? JC_AB_M3D :
                       !strcmp(e, "crun") ? JC_AB_CRUN : !strcmp(e, "hdr") ? JC_AB_HDR : !strcmp(e, "spin") ? JC_AB_SPIN : !strcmp(e, "kick") ? JC_AB_KICK : !strcmp(e, "dec") ? JC_AB_DEC :
                       !strcmp(e, "mfc") ? JC_AB_MFC : !strcmp(e, "wrch") ? JC_AB_WRCH :
                       !strcmp(e, "swake") ? JC_AB_SWAKE : !strcmp(e, "vsc") ? JC_AB_VSC : !strcmp(e, "dmemo") ? JC_AB_DMEMO : !strcmp(e, "ncull") ? JC_AB_NCULL : !strcmp(e, "stream") ? JC_AB_STREAM : !strcmp(e, "nsub") ? JC_AB_NSUB : !strcmp(e, "dhelp") ? JC_AB_DHELP : !strcmp(e, "direct") ? JC_AB_DIRECT : !strcmp(e, "ahead") ? JC_AB_AHEAD : !strcmp(e, "slow") ? JC_AB_SLOW : !strcmp(e, "drec") ? JC_AB_DREC
                     : !strcmp(e, "pnowait") ? JC_AB_PNOWAIT : !strcmp(e, "alt") ? JC_AB_ALT : !strcmp(e, "spread") ? JC_AB_SPREAD : !strcmp(e, "qpop") ? JC_AB_QPOP : !strcmp(e, "mesh") ? JC_AB_MESH : !strcmp(e, "rload") ? JC_AB_RLOAD : !strcmp(e, "rcmd") ? JC_AB_RCMD : !strcmp(e, "dset") ? JC_AB_DSET : !strcmp(e, "gwait") ? JC_AB_GWAIT : !strcmp(e, "tcheck") ? JC_AB_TCHECK : !strcmp(e, "walker") ? JC_AB_WALKER : !strcmp(e, "pstep") ? JC_AB_PSTEP : !strcmp(e, "plan") ? JC_AB_PLAN : !strcmp(e, "prun") ? JC_AB_PRUN : !strcmp(e, "pace") ? JC_AB_PACE : !strcmp(e, "twait") ? JC_AB_TWAIT : !strcmp(e, "vblank") ? JC_AB_VBLANK : !strcmp(e, "rshort") ? JC_AB_RSHORT : !strcmp(e, "hloop") ? JC_AB_HLOOP : !strcmp(e, "qslots") ? JC_AB_QSLOTS : !strcmp(e, "pvalues") ? JC_AB_PVALUES : !strcmp(e, "pmemo") ? JC_AB_PMEMO : !strcmp(e, "cmesh") ? JC_AB_CMESH : !strcmp(e, "tlanes") ? JC_AB_TLANES : !strcmp(e, "irun") ? JC_AB_IRUN : !strcmp(e, "pkick") ? JC_AB_PKICK : !strcmp(e, "fill") ? JC_AB_FILL : !strcmp(e, "jobend") ? JC_AB_JOBEND : !strcmp(e, "crowd") ? JC_AB_CROWD : !strcmp(e, "nops") ? JC_AB_NOPS : !strcmp(e, "mrest") ? JC_AB_MREST : !strcmp(e, "kunit") ? JC_AB_KUNIT : !strcmp(e, "quiet") ? JC_AB_QUIET : !strcmp(e, "pref") ? JC_AB_PREF : !strcmp(e, "smemo") ? JC_AB_SMEMO : !strcmp(e, "wcuts") ? JC_AB_WCUTS : !strcmp(e, "fbs") ? JC_AB_FBS : !strcmp(e, "cedge") ? JC_AB_CEDGE : !strcmp(e, "probes") ? JC_AB_PROBES : !strcmp(e, "view") ? JC_AB_VIEW : !strcmp(e, "shadows") ? JC_AB_SHADOWS : !strcmp(e, "arrays") ? JC_AB_ARRAYS : !strcmp(e, "look") ? JC_AB_LOOK : !strcmp(e, "line") ? JC_AB_LINE : !strcmp(e, "upscale") ? JC_AB_UPSCALE : !strcmp(e, "sound") ? JC_AB_SOUND : !strcmp(e, "doneev") ? JC_AB_DONEEV : !strcmp(e, "qwake") ? JC_AB_QWAKE : !strcmp(e, "calm") ? JC_AB_CALM : !strcmp(e, "tsettle") ? JC_AB_TSETTLE : !strcmp(e, "qlabel") ? JC_AB_QLABEL : !strcmp(e, "same") ? JC_AB_SAME : !strcmp(e, "jobls") ? JC_AB_JOBLS : !strcmp(e, "ringwait") ? JC_AB_RINGWAIT : !strcmp(e, "qbatch") ? JC_AB_QBATCH : !strcmp(e, "qspin") ? JC_AB_QSPIN : !strcmp(e, "oviews") ? JC_AB_OVIEWS : !strcmp(e, "trees") ? JC_AB_TREES : !strcmp(e, "fast") ? JC_AB_FAST : !strcmp(e, "srgb") ? JC_AB_SRGB : JC_AB_NONE;
    }
    return s_jc_ab_what;
}

/* Nonzero while the change `what` is the one under test and switched off. */
static int jc_ab_off(int what)
{
    return jc_ab_what() == what && !s_jc_ab_on;
}

/* mnc */
extern unsigned long g_rsx_guest_flip_count __attribute__((weak));   /* frames shown so far (rsx_vulkan_backend.c) */
extern unsigned long g_audio_blocks_mixed __attribute__((weak));     /* sound blocks so far (libs/audio/cellAudio.c) */
extern unsigned long g_audio_blocks_silent __attribute__((weak));    /* those of them with nothing in them */

/* Frames a second since the last call, 0 the first time or without that count. */
/* And the CPU time of all threads for each of them, in ms: what counts where the CPU and the GPU share one power budget.
 * And its draws, and how long the GPU worked for each, in ms. */
static double s_jc_ab_cpu_ms, s_jc_ab_draws, s_jc_ab_gpu_ms;
extern volatile uint64_t g_vk_gpu_frame_ns __attribute__((weak));        /* rsx_vk_gpu_times.h */
extern volatile uint64_t g_vk_gpu_frames_timed __attribute__((weak));
extern unsigned long g_rsx_draw_count __attribute__((weak));
static double jc_ab_frames_per_sec(void)
{
    static unsigned long s_frames, s_draws; static long long s_ns, s_cpu_ns;
    if (!&g_rsx_guest_flip_count) return 0.0;
    const unsigned long frames = __atomic_load_n(&g_rsx_guest_flip_count, __ATOMIC_RELAXED);
    const long long ns = jc_stats_now_ns();
    struct timespec cpu;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &cpu);
    const long long cpu_ns = (long long)cpu.tv_sec * 1000000000ll + cpu.tv_nsec;
    const double fps = s_ns && ns > s_ns ? (double)(frames - s_frames) * 1e9 / (double)(ns - s_ns) : 0.0;
    s_jc_ab_cpu_ms = s_ns && frames != s_frames ? (double)(cpu_ns - s_cpu_ns) * 1e-6 / (double)(frames - s_frames) : 0.0;
    const unsigned long draws = &g_rsx_draw_count ? __atomic_load_n(&g_rsx_draw_count, __ATOMIC_RELAXED) : 0;
    s_jc_ab_draws = s_ns && frames != s_frames ? (double)(draws - s_draws) / (double)(frames - s_frames) : 0.0;
    static uint64_t s_gpu_ns, s_gpu_frames;
    const uint64_t gpu_ns = &g_vk_gpu_frame_ns ? __atomic_load_n(&g_vk_gpu_frame_ns, __ATOMIC_RELAXED) : 0;
    const uint64_t gpu_frames = &g_vk_gpu_frames_timed ? __atomic_load_n(&g_vk_gpu_frames_timed, __ATOMIC_RELAXED) : 0;
    s_jc_ab_gpu_ms = gpu_frames != s_gpu_frames ? (double)(gpu_ns - s_gpu_ns) * 1e-6 / (double)(gpu_frames - s_gpu_frames) : 0.0;
    s_gpu_ns = gpu_ns; s_gpu_frames = gpu_frames;
    s_frames = frames; s_ns = ns; s_cpu_ns = cpu_ns; s_draws = draws;
    return fps;
}

/* A stats window of the shared chain has ended with this many jobs a second:
 * report it under the state it ran in, then switch. */
static void jc_ab_window(double jobs_per_sec)
{
    const double fps = jc_ab_what() == JC_AB_NONE ? 0.0 : jc_ab_frames_per_sec();
    static const char* const names[] = { "", "put", "lanes", "wake", "seen", "fifo", "fpscan", "sview", "m3d", "crun", "hdr", "spin", "kick", "dec", "mfc", "wrch", "swake", "vsc", "dmemo", "ncull", "stream", "nsub", "dhelp", "direct", "ahead", "slow", "drec", "pnowait", "alt", "spread", "rcmd", "rload", "qpop", "mesh", "dset", "gwait", "tcheck", "walker", "pstep", "plan", "prun", "pace", "twait", "vblank", "rshort", "hloop", "qslots", "pvalues", "pmemo", "cmesh", "tlanes", "irun", "pkick", "fill", "jobend", "crowd", "nops", "mrest", "kunit", "quiet", "pref", "smemo", "wcuts", "fbs", "cedge", "probes", "view", "shadows", "arrays", "look", "line", "upscale", "sound", "doneev", "qwake", "calm", "tsettle", "qlabel", "same", "jobls", "ringwait", "qbatch", "qspin", "oviews", "trees", "fast", "srgb" };
    if (jc_ab_what() == JC_AB_NONE) return;
    if (s_jc_ab_what == JC_AB_SLOW) {
        static unsigned int s_window, s_stage, s_cycles[7];
        if (!s_window) {
            const char* e = getenv("SPURS_SLOW");
            if (!e || sscanf(e, "%u:%u:%u:%u:%u:%u", &s_cycles[1], &s_cycles[2], &s_cycles[3], &s_cycles[4], &s_cycles[5], &s_cycles[6]) != 6) {
                s_cycles[1] = 2600u; s_cycles[2] = 8600u; s_cycles[3] = 1700u; s_cycles[4] = 5600000u; s_cycles[5] = 2600u; s_cycles[6] = 3700000u;
            }
        }
        printf("[jc-ab] slow=%u jobs=%.0f/s fps=%.2f cpu=%.3f\n", s_stage, jobs_per_sec, fps, s_jc_ab_cpu_ms);
        s_window++;
        s_stage = s_window & 1u ? 1u + (s_window / 2u) % 6u : 0u;
        g_rsx_draw_slow          = s_stage == 1u ? s_cycles[1] : 0u;
        s_jc_lane_slow           = s_stage == 2u ? s_cycles[2] : 0u;
        g_spu_native_submit_slow = s_stage == 3u ? s_cycles[3] : 0u;
        g_gcm_flip_slow          = s_stage == 4u ? s_cycles[4] : 0u;
        g_rsx_draw_later_slow    = s_stage == 5u ? s_cycles[5] : 0u;
        g_ppu_main_frame_slow    = s_stage == 6u ? s_cycles[6] : 0u;
        return;
    }
    if (s_jc_ab_what == JC_AB_SOUND && &g_audio_blocks_mixed) {
        static unsigned long s_mixed, s_silent;
        const unsigned long mixed = __atomic_load_n(&g_audio_blocks_mixed, __ATOMIC_RELAXED);
        const unsigned long silent = __atomic_load_n(&g_audio_blocks_silent, __ATOMIC_RELAXED);
        printf("[jc-ab] sound=%d silent=%lu of %lu jobs=%.0f/s fps=%.2f cpu=%.3f\n", s_jc_ab_on, silent - s_silent, mixed - s_mixed, jobs_per_sec, fps, s_jc_ab_cpu_ms);
        s_mixed = mixed; s_silent = silent;
    } else {
        printf("[jc-ab] %s=%d jobs=%.0f/s fps=%.2f cpu=%.3f draws=%.0f gpu=%.3f\n", names[s_jc_ab_what], s_jc_ab_on, jobs_per_sec, fps, s_jc_ab_cpu_ms, s_jc_ab_draws, s_jc_ab_gpu_ms);
    }
    s_jc_ab_on = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_SEEN) s_spurs_line_seen_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_FIFO) g_gcm_engine_run_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_FPSCAN) g_rsx_fp_scan_content_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_SVIEW) g_vk_surface_view_hint_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_M3D) g_gcm_3d_filter_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_CRUN) g_gcm_constant_run_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_PRUN) g_gcm_program_run_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_HLOOP) g_gcm_header_loop_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_IRUN) g_gcm_inline_run_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_PKICK) g_gcm_park_kick_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_JOBEND) { extern volatile int g_spu_job_end_full; g_spu_job_end_full = !s_jc_ab_on; }
    if (s_jc_ab_what == JC_AB_FILL) { extern volatile int g_rsx_queue_fill_off; g_rsx_queue_fill_off = !s_jc_ab_on; }
    if (s_jc_ab_what == JC_AB_QSLOTS) g_rsx_queue_limit = s_jc_ab_on ? 0u : 64u;
    if (s_jc_ab_what == JC_AB_HDR) g_gcm_header_fast_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_KICK) g_gcm_kick_pending_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_DEC) g_spu_dec_delay_mask = s_jc_ab_on ? spu_dec_delay_configured_mask() : 0u;
    if (s_jc_ab_what == JC_AB_MFC) g_spu_mfc_short_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_WRCH) spu_wrch_short_set(s_jc_ab_on);
    if (s_jc_ab_what == JC_AB_SWAKE) s_spurs_store_wake_all = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_VSC) g_rsx_vs_constant_runs_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_DMEMO) g_rsx_draw_memo_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_NCULL) g_spu_native_cull_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_NSUB) g_spu_native_submit_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_MESH) g_spu_geometry_gpu_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_RLOAD) g_spu_render_loaders_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_RCMD) g_spu_render_commands_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_PSTEP) g_ppu_physics_steps_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_PLAN) g_spu_driver_plan_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_LINE) g_spu_driver_line_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_SOUND) g_spu_sound_native_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_DONEEV) s_jc_done_events_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_TSETTLE) { extern volatile int g_rsx_texture_settle_off; g_rsx_texture_settle_off = !s_jc_ab_on; }
    if (s_jc_ab_what == JC_AB_QLABEL) { extern volatile int g_rsx_queue_labels_urgent; g_rsx_queue_labels_urgent = !s_jc_ab_on; }
    if (s_jc_ab_what == JC_AB_RINGWAIT) g_spu_ring_wait_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_TREES) g_ppu_tree_pace_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_FAST) {   /* 1: our own upscaler, 0: FSR with the same scene. Both stay made, so a switch costs nothing */
        extern void rsx_vulkan_backend_set_upscaling(uint32_t mode) __attribute__((weak));
        if (rsx_vulkan_backend_set_upscaling) rsx_vulkan_backend_set_upscaling(s_jc_ab_on ? 4u : 3u);
    }
    if (s_jc_ab_what == JC_AB_SRGB) { extern volatile int g_vk_srgb_views_off __attribute__((weak)); if (&g_vk_srgb_views_off) g_vk_srgb_views_off = !s_jc_ab_on; }   /* 1: the texture units undo gamma, 0: the pixel programs */
    if (s_jc_ab_what == JC_AB_OVIEWS) g_spu_object_views_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_JOBLS) { extern volatile int g_spu_job_stage_full; g_spu_job_stage_full = !s_jc_ab_on; }
    if (s_jc_ab_what == JC_AB_QBATCH) { extern volatile int g_rsx_queue_urgent_each; g_rsx_queue_urgent_each = !s_jc_ab_on; }
    if (s_jc_ab_what == JC_AB_QSPIN) { extern volatile int g_rsx_queue_wait_spins_off; g_rsx_queue_wait_spins_off = !s_jc_ab_on; }
    if (s_jc_ab_what == JC_AB_QWAKE) { extern volatile int g_rsx_queue_wake_each; g_rsx_queue_wake_each = !s_jc_ab_on; }
    if (s_jc_ab_what == JC_AB_UPSCALE) {   /* the upscaling that is set against none */
        extern void rsx_vulkan_backend_set_upscaling(uint32_t mode) __attribute__((weak));
        extern uint32_t rsx_vulkan_backend_upscaling(void) __attribute__((weak));
        static uint32_t s_mode;
        if (rsx_vulkan_backend_set_upscaling && rsx_vulkan_backend_upscaling) {
            if (!s_jc_ab_on) s_mode = rsx_vulkan_backend_upscaling();
            rsx_vulkan_backend_set_upscaling(s_jc_ab_on ? s_mode : 0u);
        }
    }
    if (s_jc_ab_what == JC_AB_PACE) g_ppu_paced_updates_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_CROWD) g_ppu_crowd_pace_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_NOPS) g_gcm_nop_run_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_MREST) g_rsx_mesh_rest_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_KUNIT) g_rsx_known_units_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_QUIET) g_gcm_quiet_run_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_PREF) g_gcm_prefetch_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_FBS) g_vk_few_framebuffers = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_CEDGE) g_spu_collision_edges_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_PROBES) g_ppu_probe_split_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_VIEW) g_spu_mesh_view_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_LOOK) { extern volatile int g_rsx_queue_spins_off; g_rsx_queue_spins_off = !s_jc_ab_on; }
    if (s_jc_ab_what == JC_AB_ARRAYS) g_spu_mesh_arrays_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_SHADOWS) g_ppu_shadow_pace_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_SMEMO) g_rsx_state_memo_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_WCUTS)
        g_gcm_nop_run_off = g_rsx_mesh_rest_off = g_rsx_known_units_off = g_gcm_quiet_run_off = g_gcm_prefetch_off =
            g_rsx_state_memo_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_TWAIT) g_ppu_task_spin_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_RSHORT) g_spu_render_short_commands_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_PVALUES) g_spu_render_pixel_values_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_PMEMO) g_rsx_unit_memo_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_CMESH) g_spu_collision_mesh_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_VBLANK) g_ps3_vblank_ns = s_jc_ab_on ? 1000000u : 0;
    if (s_jc_ab_what == JC_AB_DSET) { extern volatile int g_vk_draw_cache_off; g_vk_draw_cache_off = !s_jc_ab_on; }
    if (s_jc_ab_what == JC_AB_GWAIT) { extern volatile int g_vk_old_waits; g_vk_old_waits = !s_jc_ab_on; }
    if (s_jc_ab_what == JC_AB_TCHECK) { extern volatile int g_rsx_texture_check_off; g_rsx_texture_check_off = !s_jc_ab_on; }
    if (s_jc_ab_what == JC_AB_DHELP) g_rsx_draw_helper_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_DIRECT) g_rsx_draw_direct_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_DREC) g_rsx_draw_record_off = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_PNOWAIT) g_vk_present_wait = !s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_ALT) g_spu_workload_alternative_on = s_jc_ab_on;
    if (s_jc_ab_what == JC_AB_WAKE) {
        /* The option first, then every worker woken under its instance's lock:
         * one asleep on the variable that is no longer signalled looks again
         * and sleeps on the right one. */
        s_spurs_worker_wake = s_jc_ab_on;
        for (int i = 0; i < MAX_SPURS_INST; i++) {
            if (!s_inst[i].ea) continue;
            AcquireSRWLockExclusive(&s_inst[i].lock);
            spurs_wake_all(&s_inst[i]);
            ReleaseSRWLockExclusive(&s_inst[i].lock);
        }
    }
}

/* mnc: several lanes as one SPU (SPURS_JC_SHARE, see jc_share_lanes).
 *
 * A chain cannot simply be given more lanes than it has SPUs when its jobs keep
 * state per SPU. Midnight Club LA's Edge geometry job (0x91DB) is the case this
 * is for: each of the two SPUs its chain may use owns an output ring, a job
 * claims its space there with a GETLLAR and PUTLLUC on the SPU's ring line
 * (not atomic: one SPU, one job at a time), and the RSX frees the ring in the
 * order the jobs' command buffer holes run. Two jobs claiming out of order on
 * one ring would let the free pointer pass data not drawn yet.
 *
 * But a job does most of its work (vertex decompression, the triangle cull)
 * before that claim, in its own local store. So lanes of one SPU number run
 * that part side by side, and from a job's first GETLLAR to its end they go
 * one at a time, in the order the jobs were taken off the chain: each job gets
 * a ticket for its ring as it is taken, and its first GETLLAR waits until every
 * earlier ticket's job has ended (jc_turn_wait, through g_spu_first_llar_hook).
 * A job that never reserves a line never waits. The ring then sees exactly what
 * it would with one lane: the same claims in the same order.
 *
 * With ":put" on the setting, a job's turn ends sooner: at the first PUTLLUC it
 * completes after that first GETLLAR (jc_turn_put), or at its end when it
 * issues none. That is right for a job whose only work on shared state is one
 * claim which that PUTLLUC commits. The Edge geometry job is one: it calls its
 * output allocator once, the allocator reads the ring line with the GETLLAR,
 * waits there if the ring is full, and stores the line back with the one
 * PUTLLUC of the job. All that follows (copying indexes and vertexes into the
 * space it claimed, filling its own command buffer hole) touches nothing
 * another job of the ring uses, and on the console the same work of two jobs
 * overlaps across the two SPUs. Without ":put" the jobs behind waited for that
 * copy too: a fifth of all the time spent in jobs with three lanes on a ring.
 *
 * The wait spins: jobs are tens of microseconds long, far below what a sleep
 * and wake cost. */
typedef struct
{
    jc_batch* batch;
    int ring;      /* which SPU number's lanes this job takes turns with */
    int ticket;    /* its place in that ring's order */
    int ended;     /* nonzero once its turn has been passed on */
} jc_turn;
static SPURS_JOB_TLS jc_turn t_jc_turn;
static int s_jc_share_put;   /* the setting carried ":put", see jc_share_lanes */
static int s_jc_share_most;  /* its ":most=<n>", 0 = none */
static u32 s_jc_share_ea;    /* the chain SPURS_JC_SHARE names, 0 = none */
static int s_jc_share_per_spu;   /* its lanes for each SPU number */
extern SPURS_JOB_TLS void (*g_spu_first_llar_hook)(void* arg);
extern SPURS_JOB_TLS void* g_spu_first_llar_arg;
extern SPURS_JOB_TLS void (*g_spu_first_lluc_hook)(void* arg);
extern SPURS_JOB_TLS void* g_spu_first_lluc_arg;
static void jc_turn_put(void* arg);

static void jc_turn_wait(void* arg)
{
    const jc_turn* t = (const jc_turn*)arg;
    jc_batch* b = t->batch;
    if (__atomic_load_n(&b->turn_done[t->ring], __ATOMIC_ACQUIRE) != t->ticket) {
        const long long wait_t0 = b->stats ? jc_stats_now_ns() : 0;
        for (unsigned spins = 0; __atomic_load_n(&b->turn_done[t->ring], __ATOMIC_ACQUIRE) != t->ticket; spins++) {
            if (spins > 20000) { sched_yield(); continue; }   /* an earlier job is stuck waiting for the RSX */
#if defined(__x86_64__) || defined(__i386__)
            __builtin_ia32_pause();
#endif
        }
        if (b->stats) __atomic_fetch_add(&b->stats->turn_wait_ns, jc_stats_now_ns() - wait_t0, __ATOMIC_RELAXED);
    }
    /* The turn is this job's now. With ":put" it passes on at the PUTLLUC that
     * commits the claim; armed only here, so a PUTLLUC before the first
     * GETLLAR ends nothing. */
    if (s_jc_share_put && !jc_ab_off(JC_AB_PUT)) {
        g_spu_first_lluc_arg = arg;
        g_spu_first_lluc_hook = jc_turn_put;
    }
}

/* The job with this ticket has ended: let the ring's next one through. */
static void jc_turn_end(jc_batch* b, int ring, int ticket)
{
    pthread_mutex_lock(&b->turn_mu);
    b->turn_finished[ring][jc_place(b, ticket)] = 1;
    int done = b->turn_done[ring];
    while (b->turn_finished[ring][jc_place(b, done)]) b->turn_finished[ring][jc_place(b, done++)] = 0;   /* mnc: free for a later ticket */
    __atomic_store_n(&b->turn_done[ring], done, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&b->turn_mu);
}

/* The job has stored the line it claimed on: its turn passes on while it goes
 * on with work of its own (g_spu_first_lluc_hook, armed by jc_turn_wait). */
static void jc_turn_put(void* arg)
{
    jc_turn* t = (jc_turn*)arg;
    t->ended = 1;
    jc_turn_end(t->batch, t->ring, t->ticket);
}
#endif

/* Take the next job of the batch off it: the job's index, which is negative or
 * at or past count when none is left (mnc: negative for a lane that shares its
 * SPU number, because a streamed batch's count can grow right after the look). A lane that shares its SPU number (ring >= 0) gets
 * the job's ticket with it, see jc_turn_wait. */
static long jc_take_job(jc_batch* b, int ring, int* ticket)
{
#ifndef _WIN32
    if (ring >= 0) {
        /* the tickets of a ring must be in the order the jobs were taken */
        pthread_mutex_lock(&b->turn_mu);
        long k = b->next;
        while (b->ahead && k < b->count && b->jobs[jc_place(b, k)].after_all) k++;   /* mnc: jc_ahead_done starts these */
        if (k >= b->count) { b->next = k; k = -1; }
        else { b->next = k + 1; *ticket = b->turn_issued[ring]++; }
        pthread_mutex_unlock(&b->turn_mu);
        return k;
    }
#else
    (void)ring; (void)ticket;
#endif
    return _InterlockedExchangeAdd(&b->next, 1);
}

#ifndef _WIN32
#include <sys/syscall.h>
#include <unistd.h>
#include "spurs_task_record.h"   /* mnc: spurs_task_run_job, spurs_task_rescue */
#else
#define spurs_task_run_job jc_run_one_job
#endif

#ifndef _WIN32
/* mnc: run one job on this thread and keep what it answered. */
static void jc_run_and_keep(jc_batch* b, jc_batch_job* j)
{
    g_spurs_job_mbox_valid = 0;
    if (s_jc_lane_slow && b->rings) ps3_hold(s_jc_lane_slow);   /* SPURS_AB=slow */
    spurs_task_run_job(j->job_ea, j->idx, b->size_desc);
    j->mbox       = g_spurs_job_mbox;
    j->mbox_intr  = g_spurs_job_mbox_intr;
    j->cmd        = g_spurs_job_cmd;
    j->mbox_valid = g_spurs_job_mbox_valid;
    g_spurs_job_mbox_valid = 0;
}

/* mnc: job k of a batch that runs ahead of barriers has ended. When that leaves
 * every job before a slot's marker job ended, this thread runs the marker too
 * (it is short: it sets one event flag bit), and any marker right behind it. */
static void jc_ahead_done(jc_batch* b, long k)
{
    for (;;) {
        jc_batch_job* marker = NULL;
        pthread_mutex_lock(&b->turn_mu);
        b->finished[jc_place(b, k)] = 1;
        int done = b->done;
        while (b->finished[jc_place(b, done)]) b->finished[jc_place(b, done++)] = 0;
        if (done < b->count) {
            jc_batch_job* first = &b->jobs[jc_place(b, done)];
            if (first->after_all && !first->claimed) { first->claimed = 1; marker = first; k = done; }
        }
        __atomic_store_n(&b->done, done, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&b->turn_mu);
        if (!marker) return;
        jc_run_and_keep(b, marker);
    }
}
#endif

#ifndef _WIN32
/* mnc: how long, in ns, a thread of the shared chain looks for the next job before it gives up: a lane before it goes
 * back to the pool (SPURS_JC_AHEAD_IDLE_US), the walker at the end of the chain before the chain stops
 * (SPURS_JC_STREAM_IDLE_US). Looking is quicker than a sleep and a wake, but it is work too. */
enum { JC_IDLE_LANE, JC_IDLE_STREAM };
static long long jc_idle_ns(int who)
{
    static const char* const names[2] = { "SPURS_JC_AHEAD_IDLE_US", "SPURS_JC_STREAM_IDLE_US" };
    static const int usual_us[2] = { 20, 60 };
    static int set_us[2] = { -1, -1 };
    if (set_us[who] < 0) {
        const char* e = getenv(names[who]);
        const int us = e ? atoi(e) : usual_us[who];
        set_us[who] = us < 0 ? 0 : us > 1000 ? 1000 : us;
    }
    return (jc_ab_off(JC_AB_CALM) ? usual_us[who] : set_us[who]) * 1000ll;
}
#endif

/* Run jobs of the batch as one SPU until none is left (mnc: and, in a streamed
 * batch, none will come), or only one job. Returns whether it ran any. */
static int jc_lane_run(jc_batch* b, int lane, int one_job)
{
    int ran = 0;
    extern void spurs_job_set_spu_num(uint32_t n);
    extern void spurs_job_set_spurs_ea(uint32_t ea);
    spurs_job_set_spu_num(b->lane_spu[lane]);
    spurs_job_set_spurs_ea(b->spurs_ea);
#ifndef _WIN32
    const int ring = b->rings ? lane % b->rings : -1;   /* mnc: see jc_turn_wait */
#else
    const int ring = -1;
#endif
    for (;;) {
        int ticket = -1;
#ifndef _WIN32
        /* mnc: read before the look for a job: none left and closed by then means none will come */
        const int still_open = __atomic_load_n(&b->open, __ATOMIC_ACQUIRE);
#endif
        const long k = jc_take_job(b, ring, &ticket);
#ifndef _WIN32
        if (k < 0 && still_open && !one_job && b->ahead) {
            /* mnc: look a while for the next job, then give the thread back to the
             * pool: such a batch stays open for most of a frame. */
            const long long until_ns = jc_stats_now_ns() + jc_idle_ns(JC_IDLE_LANE);
            int found = 0;
            __atomic_fetch_add(&b->lanes_idle, 1, __ATOMIC_RELAXED);
            for (unsigned spins = 1; !found; spins++) {
                found = !__atomic_load_n(&b->open, __ATOMIC_ACQUIRE) || b->next < b->count;
#if defined(__x86_64__) || defined(__i386__)
                if (!found) __builtin_ia32_pause();
#endif
                if ((spins & 31u) == 0 && jc_stats_now_ns() >= until_ns) break;
            }
            __atomic_fetch_sub(&b->lanes_idle, 1, __ATOMIC_RELAXED);
            if (!found) return ran;
            continue;
        }
        if (k < 0 && still_open && !one_job) {
            for (unsigned spins = 0; __atomic_load_n(&b->open, __ATOMIC_ACQUIRE) && b->next >= b->count; spins++) {
                if (spins > 20000) { sched_yield(); continue; }
#if defined(__x86_64__) || defined(__i386__)
                __builtin_ia32_pause();
#endif
            }
            continue;
        }
#endif
        if (k < 0 || k >= b->count) return ran;
        ran = 1;
        jc_batch_job* j = &b->jobs[jc_place(b, k)];
        g_spurs_job_mbox_valid = 0;
#ifndef _WIN32
        void (*const trace)(char, uint32_t, uint32_t, long long) = __atomic_load_n(&ps3_frame_trace, __ATOMIC_ACQUIRE);   /* mnc */
        const long long stats_t0 = b->stats || trace ? jc_stats_now_ns() : 0;   /* mnc: SPURS_JC_STATS */
        const u32 stats_program = b->stats || trace ? vm_read32(j->job_ea + 4u) : 0;   /* mnc: CellSpursJobHeader.eaBinary, its low word */
        if (ring >= 0) {
            t_jc_turn.batch = b; t_jc_turn.ring = ring; t_jc_turn.ticket = ticket;
            t_jc_turn.ended = 0;
            g_spu_first_llar_arg = &t_jc_turn;
            g_spu_first_llar_hook = jc_turn_wait;
        }
#endif
        spurs_task_run_job(j->job_ea, j->idx, b->size_desc);
#ifndef _WIN32
        if (ring >= 0) {
            g_spu_first_llar_hook = NULL;   /* a job that reserved nothing */
            g_spu_first_lluc_hook = NULL;   /* or reserved and never stored */
            if (!t_jc_turn.ended) jc_turn_end(b, ring, ticket);
        }
        if (trace) trace('j', stats_program, b->jc_ea, stats_t0);
        if (b->stats) {
            const long long stats_run_ns = jc_stats_now_ns() - stats_t0;
            __atomic_fetch_add(&b->stats->job_ns, stats_run_ns, __ATOMIC_RELAXED);
            jc_stats_program_add(b->jc_ea, stats_program, stats_run_ns, stats_t0 - b->start_ns);
            if (lane) __atomic_fetch_add(&b->stats->pool_jobs, 1, __ATOMIC_RELAXED);
        }
#endif
        j->mbox       = g_spurs_job_mbox;
        j->mbox_intr  = g_spurs_job_mbox_intr;
        j->cmd        = g_spurs_job_cmd;
        j->mbox_valid = g_spurs_job_mbox_valid;
        g_spurs_job_mbox_valid = 0;
#ifndef _WIN32
        if (b->ahead) jc_ahead_done(b, k);   /* mnc: after the answer is kept: the walker sends it once this is known */
#endif
        if (one_job) return ran;
    }
}

#ifndef _WIN32
/* The pool: a fixed set of threads taking (batch, lane) tasks from a queue. */
typedef struct { jc_batch* batch; int lane; } jc_lane_task;
static pthread_mutex_t s_pool_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  s_pool_cv = PTHREAD_COND_INITIALIZER;
static jc_lane_task    s_pool_queue[JC_POOL_THREADS * JC_LANES_MAX];
static int             s_pool_queued;         /* mnc: stored under s_pool_mu; a spinning lane reads it without */
static int             s_pool_started;
static int             s_pool_spinners;       /* mnc: atomic: pool threads spinning for a task, see jc_spin_us */

/* mnc: SPURS_JC_SPIN_US=<microseconds> (default 0: off). A chain that is behind its feeder runs
 * one full batch after another, and between two of them every lane used to go to sleep and be
 * woken again: the pool threads on their condition variable when the batch had no job left,
 * the walker on the batch's when its own lane was done before the others. A sleep and a wake
 * cost tens of microseconds each way, against a batch that runs for a few hundred. With this
 * set, a pool thread that has just run a lane looks for the next task for that long before it
 * sleeps, and the walker looks that long for the last lane to end. Only threads that have
 * just worked spin, so an idle chain costs nothing. */
static int jc_spin_us(void)
{
    static int us = -1;
    if (us < 0) {
        const char* e = getenv("SPURS_JC_SPIN_US");
        const int v = e ? atoi(e) : 0;
        us = v < 0 ? 0 : v > 2000 ? 2000 : v;
    }
    return jc_ab_off(JC_AB_SPIN) ? 0 : us;
}

/* mnc: spin until *flag is `want_nonzero` or `spin_us` have passed. */
static void jc_spin_for(const int* flag, int want_nonzero, int spin_us)
{
    const long long until_ns = jc_stats_now_ns() + (long long)spin_us * 1000ll;
    for (unsigned spins = 1; (__atomic_load_n(flag, __ATOMIC_RELAXED) != 0) != (want_nonzero != 0); spins++) {
#if defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#endif
        if ((spins & 63u) == 0 && jc_stats_now_ns() >= until_ns) break;
    }
}

static void* jc_pool_thread(void* unused)
{
    (void)unused;
    ps3_thread_name("spurs lane");
    int ran_lane = 0;   /* mnc: this thread has just run a lane: the next batch may be on its way */
    for (;;) {
        /* mnc: see jc_spin_us. A spinning thread is counted so that jc_batch_flush need not
         * signal for the task it will find; it leaves the count under the pool lock, and looks
         * at the queue under that lock before it sleeps, so a task queued at any moment is
         * either seen by it or signalled for. */
        const int spin_us = ran_lane ? jc_spin_us() : 0;
        ran_lane = 0;
        if (spin_us > 0) {
            __atomic_fetch_add(&s_pool_spinners, 1, __ATOMIC_SEQ_CST);
            jc_spin_for(&s_pool_queued, 1, spin_us);
            pthread_mutex_lock(&s_pool_mu);
            __atomic_fetch_sub(&s_pool_spinners, 1, __ATOMIC_SEQ_CST);
        } else {
            pthread_mutex_lock(&s_pool_mu);
        }
        while (!s_pool_queued) pthread_cond_wait(&s_pool_cv, &s_pool_mu);
        const jc_lane_task t = s_pool_queue[0];
        __atomic_store_n(&s_pool_queued, s_pool_queued - 1, __ATOMIC_RELAXED);
        memmove(&s_pool_queue[0], &s_pool_queue[1], (size_t)s_pool_queued * sizeof(s_pool_queue[0]));
        /* Join the batch before the pool lock goes: the walker removes the
         * tasks it no longer wants under this lock, so a task taken here
         * still has its batch alive. */
        pthread_mutex_lock(&t.batch->mu);
        const int go = !t.batch->closed;
        if (go) __atomic_store_n(&t.batch->running, t.batch->running + 1, __ATOMIC_RELAXED);   /* mnc: the walker may spin on it */
        pthread_mutex_unlock(&t.batch->mu);
        pthread_mutex_unlock(&s_pool_mu);
        if (!go) continue;
        jc_lane_run(t.batch, t.lane, 0);
        ran_lane = 1;
        pthread_mutex_lock(&t.batch->mu);
        __atomic_fetch_and(&t.batch->lanes_in, ~(1 << t.lane), __ATOMIC_RELAXED);   /* mnc: jc_ahead_want_lane may ask for it again */
        __atomic_store_n(&t.batch->running, t.batch->running - 1, __ATOMIC_RELAXED);
        if (t.batch->running == 0) pthread_cond_broadcast(&t.batch->cv);
        pthread_mutex_unlock(&t.batch->mu);
    }
    return NULL;
}

/* Start the pool once. Its threads run lifted SPU jobs, whose context (with
 * its 256 KB local store) lives on the stack: same 1 MB-plus as a chain walker. */
static int jc_pool_ready(void)
{
    if (__atomic_load_n(&s_pool_started, __ATOMIC_ACQUIRE)) return 1;
    pthread_mutex_lock(&s_pool_mu);
    if (!s_pool_started) {
        int made = 0;
        for (int i = 0; i < JC_POOL_THREADS; i++) {
            pthread_attr_t attr;
            pthread_t th;
            pthread_attr_init(&attr);
            pthread_attr_setstacksize(&attr, 4u << 20);
            pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
            if (pthread_create(&th, &attr, jc_pool_thread, NULL) == 0) made++;
            pthread_attr_destroy(&attr);
        }
        __atomic_store_n(&s_pool_started, made ? 1 : -1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&s_pool_mu);
    return s_pool_started > 0;
}
#endif

/* How many lanes a chain runs on: one per SPU its priority table allows,
 * capped by its maxContention and SPURS_JC_LANES. Fills in each lane's SPU
 * number; lane 0 is the SPU the serial walk has always used (jc_spu_for). */
static int jc_lanes_for(int slot, u32 lane_spu[JC_LANES_MAX])
{
    static int s_cap = -1;
    if (s_cap < 0) {
        const char* e = getenv("SPURS_JC_LANES");
        int v = e ? atoi(e) : JC_SPUS_MAX;
        s_cap = v < 1 ? 1 : v > JC_SPUS_MAX ? JC_SPUS_MAX : v;
    }
    const u8 mask = s_jobchains[slot].spu_mask;
    int n = 0;
    for (u32 spu = 0; spu < 8 && n < JC_SPUS_MAX; spu++)
        if (!mask || (mask & (1u << spu))) lane_spu[n++] = spu;
    const u32 max_cont = s_jobchains[slot].max_cont;
    if (max_cont && (u32)n > max_cont) n = (int)max_cont;
    if (n > s_cap) n = s_cap;
    return n < 1 ? 1 : n;
}

#ifndef _WIN32
/* mnc: SPURS_JC_SHARE=<chain address, hex>:<n>[:put][:most=<lanes>] runs that one chain on n lanes
 * for each SPU its priority table allows, the lanes of an SPU taking turns from
 * each job's first GETLLAR on (jc_turn_wait), to the job's end or, with ":put", to
 * its first PUTLLUC after that. Widens *lanes and lane_spu and returns the number
 * of SPUs, or 0 when the chain is not shared. Per chain and opt-in: it is only
 * right for jobs that keep off per-SPU state until they reserve a line, and
 * ":put" only for jobs that are done with it once they store that line.
 * n = 1 gives each SPU number the one lane it would have anyway, with the shared
 * chain's ways of running (jc_stream_on, jc_ahead_on).
 * ":most=" caps the lanes of all SPUs together, for a machine without a core to spare for each:
 * the first SPU numbers then have a lane more than the last.
 * The chain's maxContention does not cap these lanes: it says how many SPUs may
 * run the chain at once, and to its jobs the lanes of one SPU number are that
 * one SPU. */
static int jc_share_lanes(u32 jc_ea, u32 max_cont, int* lanes, u32 lane_spu[JC_LANES_MAX])
{
    static int s_read;
    if (!s_read) {
        const char* e = getenv("SPURS_JC_SHARE");
        char* end = NULL;
        const u32 ea = e ? (u32)strtoul(e, &end, 16) : 0;
        const int n = (ea && end && *end == ':') ? atoi(end + 1) : 0;
        const char* rule = n > 0 ? strchr(end + 1, ':') : NULL;
        s_jc_share_ea = n > 0 ? ea : 0;
        s_jc_share_per_spu = n > 0 ? n : 0;
        s_jc_share_put = rule && strstr(rule, ":put") != NULL;
        const char* most = rule ? strstr(rule, ":most=") : NULL;
        s_jc_share_most = most ? atoi(most + 6) : 0;
        s_read = 1;
    }
    if (!s_jc_share_per_spu || jc_ea != s_jc_share_ea) return 0;
    const int rings = *lanes;
    int total = rings * (s_jc_share_per_spu - jc_ab_off(JC_AB_LANES));
    if (total > JC_LANES_MAX) total = JC_LANES_MAX;
    if (s_jc_share_most > 0 && total > s_jc_share_most) total = s_jc_share_most;
    (void)max_cont;
    if (total <= rings) return rings;   /* mnc: one lane each: no turns to wait for */
    for (int l = rings; l < total; l++) lane_spu[l] = lane_spu[l % rings];
    *lanes = total;
    return rings;
}
#endif

/* Run the batch on its lanes, then send each job's completion in command
 * order. Empties the batch. */
static void jc_tl_step(u32 jc_ea);                              /* SPURS_JC_TIMELINE, further down */
static void jc_tl_put(char what, u32 a, u32 b, char c);
static void jc_tl_chain(u32 jc_ea, char what, u32 a, u32 b, char c);
#ifndef _WIN32
/* mnc: what a batch needs before its first job runs. */
static void jc_batch_begin(jc_batch* b)
{
    b->next = 0;
    b->queued = 0;
    b->running = 0;
    b->closed = 0;
    b->ahead = 0;      /* mnc: jc_ahead_add sets it */
    b->done = 0;
    b->signalled = 0;
    b->lanes_in = 0;
    b->lanes_idle = 0;
    if (b->rings) {   /* tickets start over with each batch */
        memset(b->turn_issued, 0, sizeof(b->turn_issued));
        for (int r = 0; r < b->rings; r++) memset(b->turn_finished[r], 0, (size_t)b->places);
        for (int r = 0; r < JC_LANES_MAX; r++) __atomic_store_n(&b->turn_done[r], 0, __ATOMIC_RELEASE);
    }
    /* SPURS_JC_STATS, see jc_stats_row. */
    b->stats = jc_stats_row_for(b->jc_ea);
    b->start_ns = b->stats ? jc_stats_now_ns() : 0;
    b->job_ns0 = b->stats ? __atomic_load_n(&b->stats->job_ns, __ATOMIC_RELAXED) : 0;
    b->wait_ns0 = b->stats ? __atomic_load_n(&b->stats->turn_wait_ns, __ATOMIC_RELAXED) : 0;
}

/* mnc: ask the pool for lanes until the batch has `want` of them. */
static void jc_batch_want_lanes(jc_batch* b, int want)
{
    int added = 0;
    pthread_mutex_lock(&s_pool_mu);
    while (b->queued < want && s_pool_queued < (int)(sizeof(s_pool_queue) / sizeof(s_pool_queue[0]))) {
        s_pool_queue[s_pool_queued].batch = b;
        s_pool_queue[s_pool_queued].lane = ++b->queued;
        __atomic_store_n(&s_pool_queued, s_pool_queued + 1, __ATOMIC_RELAXED);
        added++;
    }
    /* mnc: one wake for each lane queued. A broadcast woke all eight pool
     * threads for every batch (about 1,800 batches a second on the Edge
     * geometry chain) to hand work to one of them. A thread that is busy
     * now looks at the queue again before it sleeps, so no lane is left
     * waiting. */
    /* mnc: ...and none for a task that a spinning thread will find (jc_pool_thread). The tasks another
     * batch has queued count too: a spinning thread takes one, whosever it is, and the lanes of this batch
     * would sleep on until some other lane has ended. */
    const int found = __atomic_load_n(&s_pool_spinners, __ATOMIC_SEQ_CST);
    const int unseen = s_pool_queued - found;
    for (int w = unseen < added ? unseen : added; w > 0; w--) pthread_cond_signal(&s_pool_cv);
    pthread_mutex_unlock(&s_pool_mu);
}

/* mnc: SPURS_JC_STREAM=1: the shared chain (SPURS_JC_SHARE) hands its jobs to the
 * lanes as the walker reads them, and an END does not end the batch at once.
 *
 * On hardware a chain's SPUs grab jobs as they appear, and an END the title is
 * about to replace holds nothing up: only SYNC, LWSYNC and the like wait for the
 * jobs before them. The walker used to collect jobs up to any END, run them, and
 * wait for the last one before it looked again. Midnight Club LA's render job
 * appends its geometry jobs one at a time behind a moving END, so a chain that had
 * nearly caught up ran in batches of about five jobs on six lanes, each as long as
 * its longest job, fell behind, and the render job then waited for the backlog at
 * the end of every frame.
 *
 * A streamed batch is open from its first job: pool lanes run jobs while the
 * walker adds more. At an END the walker runs jobs itself, one at a time, and
 * reads the command again after each (jc_stream_at_end). A barrier closes the
 * batch and waits for all of it, as before. */
static int jc_stream_on(const jc_batch* b)
{
    static int s_on = -1;
    if (s_on < 0) { const char* e = getenv("SPURS_JC_STREAM"); s_on = e && atoi(e) > 0; }
    return s_on && b->rings && !jc_ab_off(JC_AB_STREAM) && jc_pool_ready();
}

/* Add a job to the streamed batch, opening it with its first one. */
static void jc_stream_add(jc_batch* b, u32 job_ea, int idx)
{
    if (!b->count) {
        jc_batch_begin(b);
        __atomic_store_n(&b->open, 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_lock(&b->turn_mu);
    b->jobs[b->count].job_ea = job_ea;
    b->jobs[b->count].idx = idx;
    __atomic_store_n(&b->count, b->count + 1, __ATOMIC_RELEASE);
    const long waiting = b->count - b->next;
    pthread_mutex_unlock(&b->turn_mu);
    /* the walker takes one itself: more lanes only for jobs beyond it */
    if (waiting > 1 && b->queued < b->lanes - 1) jc_batch_want_lanes(b, b->queued + 1);
}

/* The walker stands on an END (cmd, at pc) with the streamed batch open. Runs its
 * jobs until the title replaces the END (returns 1: read it again) or nothing has
 * come for a while (returns 0: the chain stops here). */
static void jc_ahead_want_lane(jc_batch* b);
static int jc_stream_at_end(jc_batch* b, u32 pc, u64 cmd)
{
    const long long idle_ns = jc_idle_ns(JC_IDLE_STREAM);   /* the title appends a job every 5 to 10 us while it feeds the chain */
    long long idle_from_ns = 0;
    for (;;) {
        if (vm_read64(pc) != cmd) return 1;
        if (b->ahead) jc_ahead_want_lane(b);
        if (jc_lane_run(b, 0, 1)) { idle_from_ns = 0; continue; }
        const long long now_ns = jc_stats_now_ns();
        if (!idle_from_ns) idle_from_ns = now_ns;
        else if (now_ns - idle_from_ns > idle_ns) return 0;
#if defined(__x86_64__) || defined(__i386__)
        for (int i = 0; i < 8; i++) __builtin_ia32_pause();
#endif
    }
}
#endif

#ifndef _WIN32
/* mnc: SPURS_JC_AHEAD=<job binary, hex>:<marker binary, hex>: on the shared chain
 * (SPURS_JC_SHARE), jobs of the first binary may start before the SYNC and LWSYNC
 * commands ahead of them are satisfied. A job of the second binary still starts
 * only once every job before it has ended. Any other job, and any other command,
 * waits for all jobs before it as always.
 *
 * What it is for: Midnight Club LA feeds its Edge geometry chain through a ring of
 * eight slots. A slot is a guard, up to 128 geometry jobs, LWSYNC, a small job
 * that sets the slot's bit in an event flag, SYNC. The bit tells the render job
 * that the slot's memory can be used again. So all lanes ran dry twice at the end
 * of every slot, about 60 times a frame, for the sake of that one small job.
 *
 * Why it is right: the render job may use a slot again once its bit is set, and
 * the bit still waits for all of the slot's jobs. Between geometry jobs the
 * barrier orders nothing: which jobs share a slot depends only on where the count
 * of 128 falls, and jobs of one slot run side by side on the console too. What
 * order they do need, the claims on their output ring, the tickets keep across
 * slots (jc_turn_wait). A guard is still waited for before anything behind it is
 * read.
 *
 * The batch stays open across slots, usually until the END the chain stops on. */
static u32 s_jc_ahead_job, s_jc_ahead_marker;   /* the two binaries; 0 = off */

static int jc_ahead_on(const jc_batch* b)
{
    static int s_read;
    if (!s_read) {
        const char* e = getenv("SPURS_JC_AHEAD");
        unsigned job = 0, marker = 0;
        if (e && sscanf(e, "%x:%x", &job, &marker) == 2) { s_jc_ahead_job = job; s_jc_ahead_marker = marker; }
        s_read = 1;
    }
    if (b->spread) return 1;   /* mnc: jc_spread_lanes has looked at the rest */
    return s_jc_ahead_job && b->rings && !jc_ab_off(JC_AB_AHEAD) && jc_pool_ready();
}

/* What the chain's job is to a batch that runs ahead: 1 = may start at once,
 * 2 = the marker, 0 = neither. */
static int jc_ahead_kind(u32 job_ea)
{
    const u32 binary = (u32)(vm_read64(job_ea + JH_EA_BINARY) & ~7ull);
    return binary == s_jc_ahead_job ? 1 : binary == s_jc_ahead_marker ? 2 : 0;
}

/* Send the completions of the jobs that have ended, in command order. */
static void jc_ahead_signal(jc_batch* b)
{
    const int done = __atomic_load_n(&b->done, __ATOMIC_ACQUIRE);
    for (; b->signalled < done; b->signalled++) {
        const jc_batch_job* j = &b->jobs[jc_place(b, b->signalled)];
        g_spurs_job_mbox       = j->mbox;
        g_spurs_job_mbox_intr  = j->mbox_intr;
        g_spurs_job_cmd        = j->cmd;
        g_spurs_job_mbox_valid = j->mbox_valid;
        jc_signal_done(b->jc_ea, j->idx);
    }
}

/* Ask the pool for one more lane when more jobs wait than the lanes that are
 * looking for one, and the walker, can take. */
static void jc_ahead_want_lane(jc_batch* b)
{
    const long waiting = b->count - b->next;
    const int by_walker = b->spread ? 0 : 1;   /* mnc: with jc_spread_lanes the walker only reads commands */
    if (waiting <= by_walker + __atomic_load_n(&b->lanes_idle, __ATOMIC_RELAXED)) return;
    const int in = __atomic_load_n(&b->lanes_in, __ATOMIC_RELAXED);   /* only the walker sets bits */
    int lane = 1;
    while (lane < b->lanes && (in & (1 << lane))) lane++;
    if (lane >= b->lanes) return;
    pthread_mutex_lock(&s_pool_mu);
    if (s_pool_queued < (int)(sizeof(s_pool_queue) / sizeof(s_pool_queue[0]))) {
        __atomic_fetch_or(&b->lanes_in, 1 << lane, __ATOMIC_RELAXED);
        b->queued++;
        s_pool_queue[s_pool_queued].batch = b;
        s_pool_queue[s_pool_queued].lane = lane;
        __atomic_store_n(&s_pool_queued, s_pool_queued + 1, __ATOMIC_RELAXED);
        if (__atomic_load_n(&s_pool_spinners, __ATOMIC_SEQ_CST) < s_pool_queued) pthread_cond_signal(&s_pool_cv);
    }
    pthread_mutex_unlock(&s_pool_mu);
}

/* Add a job of the given kind (jc_ahead_kind, not 0), opening the batch with its
 * first one. */
static void jc_ahead_add(jc_batch* b, u32 job_ea, int idx, int kind)
{
    if (!b->count) {
        jc_batch_begin(b);
        memset(b->finished, 0, (size_t)b->places);
        b->ahead = 1;
        __atomic_store_n(&b->open, 1, __ATOMIC_RELEASE);
    }
    /* No place left: run jobs here until the oldest one has ended. */
    while (b->count - __atomic_load_n(&b->done, __ATOMIC_ACQUIRE) >= b->places) {
#if defined(__x86_64__) || defined(__i386__)
        if (!jc_lane_run(b, 0, 1)) __builtin_ia32_pause();
#else
        jc_lane_run(b, 0, 1);
#endif
    }
    jc_ahead_signal(b);   /* before the place is written again */
    jc_batch_job* const j = &b->jobs[jc_place(b, b->count)];
    int run_here = 0;
    pthread_mutex_lock(&b->turn_mu);
    const int k = b->count;
    j->job_ea = job_ea;
    j->idx = idx;
    j->after_all = kind == 2;
    j->claimed = 0;
    if (kind == 2 && b->done == k) { j->claimed = 1; run_here = 1; }   /* everything before it has ended already */
    __atomic_store_n(&b->count, k + 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&b->turn_mu);
    if (run_here) {
        jc_run_and_keep(b, j);
        jc_ahead_done(b, k);
    } else if (kind == 1) {
        jc_ahead_want_lane(b);
    }
}

/* mnc: SPURS_JC_SPREAD=<chain address, hex>:<n>[,<chain>:<n>...]: every job of that chain
 * starts on a lane of its own, of n, as soon as the title has queued it.
 *
 * The walker used to collect jobs up to the END the chain stops on, run them, and look at
 * the chain again when the last one had ended. A title that queues a few long jobs one after
 * another, each with its own Run, then got the first job alone and the others only after it.
 * Midnight Club LA does that in a race: three jobs a frame of about 8 ms each on chain
 * 0x00CFA880, so two rounds instead of one, with the main thread waiting for the result.
 *
 * Here the walker runs no job itself. It hands each one to a pool lane, and at the END it
 * watches both for a new command and for the last job to end. SYNC, LWSYNC, guards and all
 * other commands still wait for every job before them.
 *
 * The chain its task manager uses (0x00CF4E80: AI, traffic, particles; 50 jobs of 0.1 to 1 ms a
 * frame) loses in the same way: each job the main thread queued and then waited for first had to
 * wait for whatever long job the walk was busy with.
 *
 * n may be more than the chain's maxContention: that is how many SPUs the title gives the
 * chain, not an order between its jobs. Up to the number of SPUs its priority table allows, every
 * lane that runs jobs has an SPU number to itself; lanes past that share the numbers, which is
 * only right for jobs that keep nothing for an SPU between them. The walker, lane 0, runs none and
 * borrows the last one. Returns the lanes with the walker's (n + 1) and fills in lane_spu, or
 * 0: not such a chain. SPURS_AB=spread switches every chain of the list but the first.
 *
 * <chain>:<n>:<job binary, hex>: the chain runs as any other until a job of that binary turns up, and like this from
 * there to the end of the walk. For a chain of short jobs with a very long one now and then: the threads and the wakes
 * are only worth it while the long one runs. In Midnight Club LA that is the paint of a car (0x00A69C00, 60 to 370 ms)
 * on the task manager's chain. On a Steam Deck, spreading that chain all the time doubled the gaps in the sound, and
 * not spreading it made frames of up to 950 ms while a race loaded. binary: that of the job the walk has reached, or
 * 0 where a walk begins. */
#define JC_SPREAD_CHAINS 4
static int jc_spread_lanes(int slot, u32 binary, u32 lane_spu[JC_LANES_MAX])
{
    static struct { u32 chain; int lanes; u32 from; } s_spread[JC_SPREAD_CHAINS];
    static int s_count = -1;
    if (s_count < 0) {
        int count = 0;
        for (const char* e = getenv("SPURS_JC_SPREAD"); e && *e && count < JC_SPREAD_CHAINS;) {
            unsigned chain = 0, from = 0;
            int lanes = 0;
            if (sscanf(e, "%x:%d:%x", &chain, &lanes, &from) >= 2 && chain && lanes > 0) {
                s_spread[count].chain = chain;
                s_spread[count].from = from;
                s_spread[count++].lanes = lanes;
            }
            e = strchr(e, ',');
            if (e) e++;
        }
        s_count = count;
    }
    int want = 0;
    for (int i = 0; i < s_count; i++)
        if (s_spread[i].chain == s_jobchains[slot].jc_ea && s_spread[i].from == binary && !(i > 0 && jc_ab_off(JC_AB_SPREAD))) want = s_spread[i].lanes;
    if (want > 4 && s_spread[0].chain != s_jobchains[slot].jc_ea && jc_ab_off(JC_AB_TLANES)) want = 4;
    if (!want || !jc_pool_ready()) return 0;
    const u8 mask = s_jobchains[slot].spu_mask;
    int lanes = 1;
    for (u32 spu = 0; spu < JC_SPUS_MAX && lanes <= want; spu++)
        if (!mask || (mask & (1u << spu))) lane_spu[lanes++] = spu;
    if (lanes < 2) return 0;
    for (const int numbers = lanes - 1; lanes <= want && lanes < JC_LANES_MAX; lanes++)
        lane_spu[lanes] = lane_spu[1 + (lanes - 1) % numbers];
    lane_spu[0] = lane_spu[lanes - 1];
    return lanes;
}

/* mnc: SPURS_JC_SPREAD_SPIN_US=<microseconds> (default 200): how long the walker looks without a pause for the next job
 * or the end of the last, before it looks only every 20 us. Less is better where CPUs are few. */
static int jc_spread_spin_us(void)
{
    enum { DEFAULT_US = 200, MOST_US = 2000 };
    static int us = -1;
    if (us < 0) {
        const char* e = getenv("SPURS_JC_SPREAD_SPIN_US");
        const int v = e && *e ? atoi(e) : DEFAULT_US;
        us = v < 0 ? 0 : v > MOST_US ? MOST_US : v;
    }
    return s_jc_ab_what == JC_AB_LOOK && !s_jc_ab_on ? DEFAULT_US : us;
}

/* mnc: the walker stands on an END (cmd, at pc) with such a batch open. Waits until the title
 * has replaced the END (returns 1: read it again) or every job has ended and no more came for a
 * while (returns 0: the chain stops here). A Run that lands after that starts the walk again
 * (jc_thread). Looks all the time at first, because a title's jobs come close together, and
 * sleeps between the looks once a job turns out to be a long one. */
static int jc_spread_at_end(jc_batch* b, u32 pc, u64 cmd)
{
    enum { JC_SPREAD_LINGER_NS = 60000, JC_SPREAD_SHORT_LINGER_NS = 20000, JC_SPREAD_LOOK_US = 20 };
    const long long spin_ns = jc_spread_spin_us() * 1000ll;
    /* Where looking costs too much (SPURS_JC_SPREAD_SPIN_US=0), an empty chain is given up sooner as well: a title
     * that hands out its jobs all through the frame kept this thread at it for a seventh of a CPU. */
    const long long linger_ns = spin_ns < JC_SPREAD_SHORT_LINGER_NS ? JC_SPREAD_SHORT_LINGER_NS : JC_SPREAD_LINGER_NS;
    long long since_ns = jc_stats_now_ns();   /* when a job was last added or ended */
    int seen_done = __atomic_load_n(&b->done, __ATOMIC_ACQUIRE);
    for (;;) {
        if (vm_read64(pc) != cmd) return 1;
        jc_ahead_want_lane(b);
        jc_ahead_signal(b);
        const int done = __atomic_load_n(&b->done, __ATOMIC_ACQUIRE);
        const long long now_ns = jc_stats_now_ns();
        if (done != seen_done) { seen_done = done; since_ns = now_ns; }
        if (done >= b->count) {
            if (now_ns - since_ns > linger_ns) return 0;
        } else if (now_ns - since_ns > spin_ns) {
            usleep(JC_SPREAD_LOOK_US);
            continue;
        }
#if defined(__x86_64__) || defined(__i386__)
        for (int i = 0; i < 8; i++) __builtin_ia32_pause();
#endif
    }
}

/* Such a batch ends at a command that waits for all its jobs: see them through on the pool's
 * lanes. The walker runs none itself, because it has no SPU number of its own. */
static void jc_spread_finish(jc_batch* b)
{
    for (unsigned looks = 1; __atomic_load_n(&b->done, __ATOMIC_ACQUIRE) < b->count; looks++) {
        jc_ahead_want_lane(b);
        if (looks > 2000) usleep(20);
#if defined(__x86_64__) || defined(__i386__)
        else for (int i = 0; i < 8; i++) __builtin_ia32_pause();
#endif
    }
}

/* Make this walk's batch, which holds no job, such a one if SPURS_JC_SPREAD says so. binary: see jc_spread_lanes. */
static void jc_spread_begin(jc_batch* b, u32 binary)
{
    const int lanes = b->rings ? 0 : jc_spread_lanes(b->slot, binary, b->lane_spu);
    b->spread = lanes > 0;
    if (!lanes) return;
    b->places = JC_SPREAD_MAX;
    b->lanes = lanes;
    b->rings = lanes;   /* an SPU number for each lane: no turns to wait for */
    static int s_said;
    if (!__atomic_exchange_n(&s_said, 1, __ATOMIC_RELAXED))
        printf("[cellSpurs] chain 0x%08X: each job on a lane of its own, of %d (SPURS_JC_SPREAD)\n", b->jc_ea, lanes - 1);
}

/* A guard the walk has reached with such a batch open: is it released, so that
 * the walk passes it without waiting? */
static int jc_guard_is_open(u32 ea)
{
    const int i = jg_find(ea);
    return i < 0 || s_jobguards[i].pending >= s_jobguards[i].reset || vm_read32(ea) == 0;
}
#endif

static void jc_batch_flush(jc_batch* b)
{
    if (!b->count) return;
    jc_tl_step(b->jc_ea);
    jc_tl_chain(b->jc_ea, 'B', (u32)(vm_read64(b->jobs[0].job_ea) & ~7ull), (u32)b->count, "fzSFJGEo"[b->why]);
    /* SPURS_JC_LANES_LOG=<n>: describe the first n batches (debug). */
    { static int s_log = -1; static volatile long s_logged;
      if (s_log < 0) { const char* e = getenv("SPURS_JC_LANES_LOG"); s_log = e ? atoi(e) : 0; }
      if (s_log && b->count > 1 && b->count <= b->places && _InterlockedExchangeAdd(&s_logged, 1) < s_log) {
          printf("[jc-lanes] chain 0x%08X batch of %d on %d lane(s):", b->jc_ea, b->count, b->lanes);
          for (int k = 0; k < b->count; k++)
              printf(" %X@%X", (u32)(vm_read64(b->jobs[k].job_ea) & ~7ull), b->jobs[k].job_ea);
          printf("\n");
      } }
#ifndef _WIN32
    if (b->open) {
        __atomic_store_n(&b->open, 0, __ATOMIC_RELEASE);   /* mnc: streamed: its lanes are at work already */
    } else {
        jc_batch_begin(b);
        if (b->lanes > 1 && b->count > 1 && jc_pool_ready())
            jc_batch_want_lanes(b, (b->lanes < b->count ? b->lanes : b->count) - 1);
    }
#else
    b->next = 0;
#endif
#ifdef _WIN32
    jc_lane_run(b, 0, 0);
#else
    if (b->spread && b->ahead) jc_spread_finish(b);   /* mnc */
    else jc_lane_run(b, 0, 0);
    if (b->queued) {
        /* Lanes still waiting for a pool thread have nothing left to grab:
         * withdraw them, then wait for the ones already running. */
        pthread_mutex_lock(&s_pool_mu);
        for (int q = 0; q < s_pool_queued;) {
            if (s_pool_queue[q].batch == b) {
                __atomic_store_n(&s_pool_queued, s_pool_queued - 1, __ATOMIC_RELAXED);
                memmove(&s_pool_queue[q], &s_pool_queue[q + 1], (size_t)(s_pool_queued - q) * sizeof(s_pool_queue[0]));
            } else {
                q++;
            }
        }
        pthread_mutex_lock(&b->mu);
        b->closed = 1;
        pthread_mutex_unlock(&s_pool_mu);
        /* mnc: no lane can join now, so the count only falls: look for its end a while before
         * sleeping on it (jc_spin_us) */
        if (b->running && jc_spin_us() > 0) {
            pthread_mutex_unlock(&b->mu);
            jc_spin_for(&b->running, 0, jc_spin_us());
            pthread_mutex_lock(&b->mu);
        }
        while (b->running) pthread_cond_wait(&b->cv, &b->mu);
        pthread_mutex_unlock(&b->mu);
    }
    const long long stats_ran_ns = b->stats ? jc_stats_now_ns() : 0;
#endif
    /* The walker's own thread-locals carry each answer into jc_signal_done,
     * exactly as if the job had just run here. */
#ifndef _WIN32
    if (b->ahead) jc_ahead_signal(b);
    for (int k = b->ahead ? b->count : 0; k < b->count; k++) {
#else
    for (int k = 0; k < b->count; k++) {
#endif
        const jc_batch_job* j = &b->jobs[k];
        g_spurs_job_mbox       = j->mbox;
        g_spurs_job_mbox_intr  = j->mbox_intr;
        g_spurs_job_cmd        = j->cmd;
        g_spurs_job_mbox_valid = j->mbox_valid;
        jc_signal_done(b->jc_ea, j->idx);
    }
#ifndef _WIN32
    if (b->stats) jc_stats_batch_done(b->stats, b, b->start_ns, stats_ran_ns, b->job_ns0, b->wait_ns0);
#endif
    jc_tl_chain(b->jc_ea, 'D', 0, (u32)b->count, 0);
#ifndef _WIN32
    b->ahead = 0;   /* mnc: the next batch may be another kind */
#endif
    b->count = 0;
}

/* Walk a chain's command stream from where it stands, and leave it on the
 * command it stopped at: the job manager keeps a chain's program counter
 * between runs, and a Run carries on from it rather than starting over.
 *
 * That is how a title appends work to a running chain. PlayStation All-Stars
 * Battle Royale pads each new command list with END, links it in by
 * overwriting the END the chain stopped on with a NEXT to it, and Runs the
 * chain again, every frame. Starting each walk at the entry re-ran every job
 * it had ever queued (2, 4, 6 ... 284 jobs a walk) until a walk outlasted a
 * frame -- and then the Run for the next list was coalesced into a walk that
 * had already read its END (see jc_thread), the list never ran, and the
 * render thread waited for those jobs' results forever. */
/* mnc: SPURS_JC_WALKLOG=<chain address, hex>:<skip>:<n> (debug). After that chain
 * has passed <skip> guards, prints the next <n> things its walk met, in order,
 * as one compact string: "[" a walk starts, "]" it ends, G a guard passed
 * (g = found closed first), a number = a batch of that many jobs with the
 * letter of what ended it (f full, S SYNC, s LWSYNC, E END, G guard, z a zero
 * word, o other), then the command itself when the walk passes it: S, s, E,
 * n NEXT, c CALL, r RET, p RESET_PC, F FLUSH, z zero word. */
static struct { u32 ea; long skip, left; int init; char line[160]; int len; } s_jc_walklog;
static void jc_walklog(int slot, const char* what)
{
    if (!s_jc_walklog.init) {
        const char* e = getenv("SPURS_JC_WALKLOG");
        char* end = NULL;
        s_jc_walklog.ea = e ? (u32)strtoul(e, &end, 16) : 0;
        if (s_jc_walklog.ea && end && *end == ':') {
            s_jc_walklog.skip = strtol(end + 1, &end, 10);
            s_jc_walklog.left = (end && *end == ':') ? atol(end + 1) : 0;
        }
        s_jc_walklog.init = 1;
    }
    if (s_jc_walklog.left <= 0 || s_jobchains[slot].jc_ea != s_jc_walklog.ea) return;
    if (s_jc_guard_passes[slot] < s_jc_walklog.skip) return;
    const int n = (int)strlen(what);
    if (s_jc_walklog.len + n + 2 > (int)sizeof(s_jc_walklog.line) || s_jc_walklog.left == 1) {
        printf("[jc-walk] %s%s\n", s_jc_walklog.line, s_jc_walklog.left == 1 ? what : "");
        s_jc_walklog.len = 0;
        s_jc_walklog.line[0] = 0;
    }
    memcpy(s_jc_walklog.line + s_jc_walklog.len, what, (size_t)n + 1);
    s_jc_walklog.len += n;
    s_jc_walklog.line[s_jc_walklog.len++] = ' ';
    s_jc_walklog.line[s_jc_walklog.len] = 0;
    s_jc_walklog.left--;
}

/* mnc: SPURS_JC_TIMELINE=<chain address, hex>:<event flag address, hex>:<skip>:<n>
 * (debug). After that chain has run <skip> batches, records the next <n> events with
 * their time and thread and prints them in one go when the last one is in:
 *   R        a Run of the chain
 *   W / E    a walk starts / stops (a = the command address)
 *   G / g    the walk reaches a guard (a) / passes it
 *   B / D    a batch starts / is done (a = first job's binary, b = jobs, c = what ended it)
 *   P        an SPU reserves the event flag's line, a poll (a = its events word)
 *   C        an SPU's conditional store to that line has committed (a = its events word) */
enum { JC_TL_MAX = 200000 };
typedef struct { long long ns; u32 a, b; int tid; char what, c; } jc_tl_event;
static struct { u32 chain_ea, flag_ea; long skip, n; volatile long used, written; volatile int state; jc_tl_event* ev; } s_jc_tl;

extern uint32_t g_spu_llar_trace_ea;                  /* runtime/spu/spu_channels.c */
extern void (*g_spu_llar_trace)(uint32_t line_ea);


static void jc_tl_put(char what, u32 a, u32 b, char c)
{
    if (s_jc_tl.state != 2) return;
    const long i = __atomic_fetch_add(&s_jc_tl.used, 1, __ATOMIC_RELAXED);
    if (i >= s_jc_tl.n) return;
    static __thread int t_tid;
    if (!t_tid) t_tid = (int)GetCurrentThreadId();
    const jc_tl_event e = { jc_stats_now_ns(), a, b, t_tid, what, c };
    s_jc_tl.ev[i] = e;
    if (__atomic_add_fetch(&s_jc_tl.written, 1, __ATOMIC_ACQ_REL) != s_jc_tl.n) return;
    s_jc_tl.state = 3;
    g_spu_llar_trace_ea = 0;
    for (long k = 0; k < s_jc_tl.n; k++) {
        const jc_tl_event* p = &s_jc_tl.ev[k];
        printf("[jc-tl] %.1f %d %c %X %u %c\n", (double)(p->ns - s_jc_tl.ev[0].ns) / 1000.0, p->tid, p->what, p->a, p->b, p->c ? p->c : '-');
    }
    fflush(stdout);
}

/* The same, for something that happened to one chain. */
static void jc_tl_chain(u32 jc_ea, char what, u32 a, u32 b, char c)
{
    if (s_jc_tl.state == 2 && jc_ea == s_jc_tl.chain_ea) jc_tl_put(what, a, b, c);
}

static void jc_tl_poll(uint32_t line_ea)
{
    (void)line_ea;
    jc_tl_put('P', ef_r16(s_jc_tl.flag_ea + EF_EVENTS), 0, 0);
}

/* One batch of the chain is about to start: read the setting, count <skip> down. */
static void jc_tl_step(u32 jc_ea)
{
    if (!s_jc_tl.state) {
        const char* e = getenv("SPURS_JC_TIMELINE");
        unsigned chain = 0, flag = 0;
        if (e && sscanf(e, "%x:%x:%ld:%ld", &chain, &flag, &s_jc_tl.skip, &s_jc_tl.n) == 4 && s_jc_tl.n > 0) {
            if (s_jc_tl.n > JC_TL_MAX) s_jc_tl.n = JC_TL_MAX;
            s_jc_tl.ev = (jc_tl_event*)calloc((size_t)s_jc_tl.n, sizeof(*s_jc_tl.ev));
            s_jc_tl.chain_ea = chain;
            s_jc_tl.flag_ea = flag;
        }
        s_jc_tl.state = s_jc_tl.ev ? 1 : 3;
    }
    if (s_jc_tl.state != 1 || jc_ea != s_jc_tl.chain_ea || --s_jc_tl.skip > 0) return;
    s_jc_tl.state = 2;
    g_spu_llar_trace = jc_tl_poll;
    g_spu_llar_trace_ea = s_jc_tl.flag_ea & ~127u;
}

static void jc_execute(int slot)
{
    const u32 jc_ea = s_jobchains[slot].jc_ea, size_desc = s_jobchains[slot].size_desc;
    u32 pc = s_jobchains[slot].pc, ret_pc = s_jobchains[slot].ret_pc;
    u32 idle_pc = pc;    /* the first command since the last job */
    jc_walklog(slot, "[");
    jc_tl_chain(jc_ea, 'W', pc, 0, 0);
    int jobs = 0;
    /* Bound IDLE steps, not total steps. A SPURS job chain is frequently a
     * SERVICE LOOP -- guard, job, sync, next, repeat -- and is meant to run for
     * the lifetime of the subsystem. A flat cap on total commands therefore
     * kills a perfectly healthy chain: Tokyo Jungle's audio chain hit it after
     * 1332 jobs and its sound pipeline simply stopped. What actually indicates
     * a malformed chain is spinning through commands WITHOUT running a job, so
     * count that instead and reset it whenever real work happens. */
    int idle = 0;
    /* mnc: jobs up to the next barrier, run on the chain's lanes (see above). */
    jc_batch batch;
    batch.count = 0;
    batch.places = JC_AHEAD_MAX;   /* mnc */
    batch.size_desc = size_desc;
    batch.spurs_ea = s_jobchains[slot].spurs_ea;
    batch.jc_ea = jc_ea;
    batch.slot = slot;
    batch.why = JC_FLUSH_OTHER;
    batch.lanes = jc_lanes_for(slot, batch.lane_spu);
#ifndef _WIN32
    batch.open = 0;
    batch.ahead = 0;   /* mnc */
#endif
#ifndef _WIN32
    pthread_mutex_init(&batch.mu, NULL);
    pthread_cond_init(&batch.cv, NULL);
    pthread_mutex_init(&batch.turn_mu, NULL);
    batch.rings = jc_share_lanes(jc_ea, s_jobchains[slot].max_cont, &batch.lanes, batch.lane_spu);
    jc_spread_begin(&batch, 0);   /* mnc */
    if (batch.rings && !batch.spread) {
        static int s_said;
        if (!__atomic_exchange_n(&s_said, 1, __ATOMIC_RELAXED))
            printf("[cellSpurs] chain 0x%08X: %d lanes on %d SPU number(s), taking turns from each job's first GETLLAR to its %s (SPURS_JC_SHARE)\n",
                   jc_ea, batch.lanes, batch.rings, s_jc_share_put ? "first PUTLLUC" : "end");
    }
#endif
    for (;; idle++) {
        if (idle > 4096) break;
        u64 cmd = vm_read64(pc);
        u32 op  = (u32)(cmd & 7);
        u32 ext = (u32)(cmd & 127);

#ifndef _WIN32
        /* mnc: a streamed batch outlives an END the title replaces in time (jc_stream_on) */
        if (batch.count && batch.open && ext == (7 | (15 << 3)) &&
            (batch.spread ? jc_spread_at_end(&batch, pc, cmd) : jc_stream_at_end(&batch, pc, cmd))) { idle = 0; continue; }
#endif
#ifndef _WIN32
        /* mnc: nor does a barrier or a released guard end one that runs ahead of them (jc_ahead_on),
         * and a job of a kind it does not know waits for all before it */
        if (batch.count && batch.ahead && !batch.spread) {
            if (op == 2) { pc += 8; continue; }
            if (cmd != 0 && op == 0 && !jc_ahead_kind((u32)(cmd & ~7ull))) {
                batch.why = JC_FLUSH_OTHER;
                jc_batch_flush(&batch);
                idle = 0;
                continue;
            }
        }
        const int guard_ahead = batch.count && batch.ahead && !batch.spread && ext == (7 | (1 << 3)) && jc_guard_is_open((u32)(cmd & ~127ull));
#else
        const int guard_ahead = 0;
#endif
        /* mnc: anything but another job or a plain jump ends the batch. Run it
         * first, then read the command again: a job may have rewritten it (a
         * title links new work over the END the chain stopped on). */
        if (batch.count && !guard_ahead && !(cmd != 0 && op == 0) && op != 1 && op != 3 && op != 4) {
            batch.why = cmd == 0 ? JC_FLUSH_ZERO : op == 2 ? JC_FLUSH_SYNC : op == 5 ? JC_FLUSH_FLUSH :
                        op == 6 ? JC_FLUSH_JOBLIST : ext == (7 | (1 << 3)) ? JC_FLUSH_GUARD :
                        ext == (7 | (15 << 3)) ? JC_FLUSH_END : JC_FLUSH_OTHER;
            { char w[16]; snprintf(w, sizeof(w), "%d%c", batch.count, "fzSFJGEo"[batch.why]); jc_walklog(slot, w); }
            jc_batch_flush(&batch);
            idle = 0;
            continue;
        }

        if (cmd != 0 && op == 0) {                    /* JOB */
            { extern u32 g_spurs_job_ls_handle; g_spurs_job_ls_handle = jc_ea; }
            int idx = jobs++;
#ifndef _WIN32
            /* mnc: a job that turns the rest of this walk into one lane for each job (jc_spread_lanes) */
            if (!batch.rings) {
                const u32 binary = (u32)(vm_read64((u32)(cmd & ~7ull) + JH_EA_BINARY) & ~7ull);
                u32 lane_spu[JC_LANES_MAX];
                if (binary && jc_spread_lanes(slot, binary, lane_spu)) {
                    batch.why = JC_FLUSH_OTHER;
                    jc_batch_flush(&batch);
                    jc_spread_begin(&batch, binary);
                }
            }
            if (batch.count ? batch.ahead : jc_ahead_on(&batch)) {   /* mnc: a batch that runs ahead of barriers */
                const int kind = batch.spread ? 1 : jc_ahead_kind((u32)(cmd & ~7ull));   /* a batch that is open was flushed for kind 0 */
                if (kind) {
                    jc_ahead_add(&batch, (u32)(cmd & ~7ull), idx, kind);
                    idle = 0;
                    pc += 8; idle_pc = pc; continue;
                }
            }
            if (batch.count ? batch.open : jc_stream_on(&batch)) {   /* mnc: a lane may run it from now on */
                jc_stream_add(&batch, (u32)(cmd & ~7ull), idx);
                if (batch.count == JC_STREAM_MAX) { batch.why = JC_FLUSH_FULL; jc_walklog(slot, "128f"); jc_batch_flush(&batch); }
                idle = 0;
                pc += 8; idle_pc = pc; continue;
            }
#endif
            if (batch.lanes > 1) {                    /* mnc: queue it for the lanes */
                batch.jobs[batch.count].job_ea = (u32)(cmd & ~7ull);
                batch.jobs[batch.count].idx = idx;
                if (++batch.count == JC_BATCH_MAX) { batch.why = JC_FLUSH_FULL; jc_walklog(slot, "64f"); jc_batch_flush(&batch); }
                idle = 0;
                pc += 8; idle_pc = pc; continue;
            }
            spurs_task_run_job((u32)(cmd & ~7ull), idx, size_desc);
            idle = 0;                    /* real work: the chain is healthy */
            /* Signal per JOB, not per lap. The application waits once for each
             * unit of work it queued -- this title notified the guard 7 times
             * and sat in event_queue_receive 30 times -- so batching the
             * completion into one event per pass leaves it waiting for
             * completions that, from its point of view, never arrive. */
            jc_signal_done(jc_ea, idx);
            pc += 8; idle_pc = pc; continue;
        }
        if (op == 1) { jc_walklog(slot, "p"); pc = (u32)(cmd & ~7ull); continue; }   /* RESET_PC */
        if (op == 3) { jc_walklog(slot, "n"); pc = (u32)(cmd & ~7ull); continue; }   /* NEXT     */
        if (op == 4) { jc_walklog(slot, "c"); ret_pc = pc + 8; pc = (u32)(cmd & ~7ull); continue; }  /* CALL */
        if (op == 7) {
            if (ext == (7 | (15 << 3))) {                     /* END */
                /* One a walk, so every frame for an appending title: the first
                 * few, then one in 4096. */
                { static unsigned n_end = 0;
                  if (++n_end <= 16 || (n_end & 4095) == 0)
                      printf("[cellSpurs] chain 0x%08X: END after %d job(s) (#%u)\n",
                             jc_ea, jobs, n_end); }
                jc_walklog(slot, "E]");
                jc_tl_chain(jc_ea, 'E', pc, 0, 0);
                if (jobs) jc_signal_done(jc_ea, jobs - 1);
                jc_stop(slot, pc, ret_pc, 1, cmd);
                return;
            }
            if (ext == (7 | (14 << 3))) {                     /* RET */
                if (!ret_pc) { jc_stop(slot, pc, 0, 1, cmd); return; }
                pc = ret_pc; ret_pc = 0; continue;
            }
            if (ext == (7 | (0 << 3))) {                      /* ABORT */
                printf("[cellSpurs] chain 0x%08X: ABORT\n", jc_ea);
                jc_stop(slot, pc, ret_pc, 1, cmd);
                return;
            }
        }
        if (op == 7 && ext == (7 | (1 << 3))) {           /* GUARD */
            u32 g_ea = (u32)(cmd & ~127ull);
            const long closed_before = s_jc_guard_closed[slot];
            jc_tl_chain(jc_ea, 'G', g_ea, 0, 0);
            const int opened = jg_wait(g_ea, slot);
            jc_tl_chain(jc_ea, 'g', g_ea, (u32)opened, 0);
            if (opened) jc_walklog(slot, s_jc_guard_closed[slot] != closed_before ? "g" : "G");
            if (!opened) {                               /* still closed */
                jc_stop(slot, pc, ret_pc, 0, 0);         /* wait here again */
                /* mnc: remember it, so an SPU-side notify can resume the walk
                 * (jc_poll_parked_guards). */
                _InterlockedExchange(&s_jobchains[slot].parked_guard, (long)g_ea);
                return;
            }
            pc += 8; continue;
        }
        /* NOP(0) / SYNC+LWSYNC(2, one virtual SPU: nothing to wait for) /
         * FLUSH(5) / JOBLIST(6, nested arrays TODO) / SET_LABEL */
        jc_walklog(slot, cmd == 0 ? "z" : op == 2 ? ((ext >> 3) ? "s" : "S") : op == 5 ? "F" : "?");
        pc += 8;
    }
    batch.why = JC_FLUSH_OTHER;
    jc_batch_flush(&batch);   /* mnc: before giving up on the chain */
    jc_stop(slot, idle_pc, ret_pc, 0, 0);
    printf("[cellSpurs] chain 0x%08X: 4096 commands with no job run after %d "
           "job(s) -- malformed?\n",
           jc_ea, jobs);
}

/* One host thread walks a chain at a time (jc_start), and it takes up every
 * Run that lands while it walks. A Run that found the chain busy used to be
 * dropped on the assumption that the walk in progress would see the new
 * commands -- true until the walker has read the END it stops on: from there
 * to clearing `running`, a list linked over that END and Run was lost. So the
 * walker clears `kicked` before each pass and, after clearing `running`, walks
 * again if a Run arrived meanwhile (unless that Run already started a walker of
 * its own). A pass that finds the same END just stops again. */
static DWORD WINAPI jc_thread(LPVOID p)
{
    int slot = (int)(intptr_t)p;
#ifdef _WIN32
    ps3_thread_name("spurs jc %d", slot);
#else
    { static __thread int t_named = -1;   /* mnc: a kept thread does many walks of one chain */
      if (t_named != slot) { t_named = slot; ps3_thread_name("spurs jc %X", (unsigned)(s_jobchains[slot].jc_ea & 0xFFFFFFu)); } }
#endif
    /* TIMING PROBE (SPURS_JC_DELAY=ms): the real jm2 chain walker is async and
     * picks up jobs as the PPU appends them + fills their descriptors. Our walk
     * is one-shot; if it reads descriptors before the PPU populates the I/O
     * (n_dma=0, empty ioBuffer), deferring the walk should let real I/O appear.
     * Confirms timing-vs-never before committing to the async rewrite. */
    { const char* d = getenv("SPURS_JC_DELAY");
      if (d && *d) Sleep((unsigned)atoi(d)); }
    /* The walk runs the chain's jobs on this thread: they see the SPU number
     * set here (spurs_job.c puts it at LS 0x1C8 for the job's crt). */
    { extern void spurs_job_set_spu_num(uint32_t n); spurs_job_set_spu_num(jc_spu_for(slot)); }
    /* mnc: and the CellSpurs EA the job library reads at LS 0x1C0. */
    { extern void spurs_job_set_spurs_ea(uint32_t ea); spurs_job_set_spurs_ea(s_jobchains[slot].spurs_ea); }
    for (int pass = 0;; pass++) {
        _InterlockedExchange(&s_jobchains[slot].kicked, 0);
        if (_InterlockedExchange(&s_jobchains[slot].from_entry, 0)) {
            jc_stop(slot, s_jobchains[slot].entry_ea, 0, 0, 0);
        } else if (s_jobchains[slot].halted) {
            const int same = vm_read64(s_jobchains[slot].pc) == s_jobchains[slot].halt_cmd;
            /* mnc: not for a chain the title appends to. Such a chain is only
             * ever continued, and a Run can reach a walker that has already
             * stopped on the END after the work that Run announced: the walk
             * took the appended commands before the Run landed. Restarting
             * that chain from its entry put Midnight Club LA's 0x91DB chain
             * back on a guard the render job had already used this frame, and
             * the render job then waited forever for the jobs it skipped. The
             * serial walk rarely got there first; parallel lanes did nearly
             * every boot. */
            if (same && pass == 0 && !s_jobchains[slot].appends) {
                /* Run again with nothing new where the chain stopped: run it
                 * from its entry, as every Run used to. A title that runs the
                 * same fixed list over and over gets what it always got here;
                 * a title that appends has replaced that END first. */
                { static int s_log = -1; static volatile long s_logged;   /* mnc: debug */
                  if (s_log < 0) { const char* e = getenv("SPURS_JC_LANES_LOG"); s_log = e ? atoi(e) : 0; }
                  if (s_log && _InterlockedExchangeAdd(&s_logged, 1) < s_log)
                      printf("[jc-lanes] chain 0x%08X: Run with END unchanged at 0x%08X -- from entry 0x%08X\n",
                             s_jobchains[slot].jc_ea, s_jobchains[slot].pc, s_jobchains[slot].entry_ea); }
                jc_stop(slot, s_jobchains[slot].entry_ea, 0, 0, 0);
            } else if (!same) {
                if (!s_jobchains[slot].appends) {   /* mnc: see above */
                    s_jobchains[slot].appends = 1;
                    printf("[cellSpurs] chain 0x%08X: appended to by the title -- Runs continue it\n",
                           s_jobchains[slot].jc_ea);
                }
                static int n_res = 0;
                if (PS3_LOG_FIRST(n_res, 4))
                    printf("[cellSpurs] chain 0x%08X: carries on at 0x%08X\n",
                           s_jobchains[slot].jc_ea, s_jobchains[slot].pc);
            }
        }
        jc_execute(slot);
        _InterlockedExchange(&s_jobchains[slot].running, 0);
        if (!s_jobchains[slot].kicked ||
            _InterlockedCompareExchange(&s_jobchains[slot].running, 1, 0) != 0)
            break;
    }
    /* Tell the application the chain is done. Without this the walk finishes
     * in silence and a thread waiting on the attached queue never runs again. */
    jc_signal_done(s_jobchains[slot].jc_ea, -1);
    return 0;
}


/* cellSpursRunJobChain -- start job chain execution (async, like the real one). */
/* cellSpursRunJobChain(const CellSpursJobChain* jobChain) -- ONE argument.
 *
 * This was declared (spurs, jobChain), so the ABI adapter fed it r3=spurs,
 * r4=<whatever>, and the chain it looked up was r4 -- never the handle
 * CreateJobChainWithAttribute registered. Every run logged
 * "UNKNOWN chain (no Create seen)" and returned CELL_OK without walking
 * anything, so the title sat in event_queue_receive waiting for SPU work that
 * was never started. Tokyo Jungle blocks its whole boot there.
 *
 * Verified against the guest: Create takes the chain in r4 (r3 is the CellSpurs)
 * and passes 0x02932A80; Run then arrives with r3=0x02932A80. Join and Shutdown
 * are the same one-argument shape. */

#ifndef _WIN32
/* mnc: the threads that walk the chains, one for each chain that has been run. A walk ends at the
 * chain's END and the next Run starts another; Midnight Club LA's chains see over 20 of those a
 * frame, and each used to be a new host thread: a stack to map and to give back, which holds up
 * every other thread's page faults, and empty lookup tables for the jobs it runs. The thread of a
 * chain now waits for that chain's next walk instead. */
static struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int started;    /* the thread exists */
    int asked;      /* a walk to do that it has not taken yet */
} s_jc_walkers[MAX_JOBCHAINS] = { [0 ... MAX_JOBCHAINS - 1] = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0 } };

static void* jc_walker_main(void* p)
{
    const int slot = (int)(intptr_t)p;
    prctl(PR_SET_TIMERSLACK, 1000, 0, 0, 0);   /* a usleep(20) here is 20 us, not 70 */
    for (;;) {
        pthread_mutex_lock(&s_jc_walkers[slot].mu);
        while (!s_jc_walkers[slot].asked) pthread_cond_wait(&s_jc_walkers[slot].cv, &s_jc_walkers[slot].mu);
        s_jc_walkers[slot].asked = 0;
        pthread_mutex_unlock(&s_jc_walkers[slot].mu);
        jc_thread((LPVOID)(intptr_t)slot);
    }
    return NULL;
}

/* Hand the walk of chain `slot` to its thread, made on the first one; 0 when there is none. */
static int jc_walker_ask(int slot)
{
    pthread_mutex_lock(&s_jc_walkers[slot].mu);
    if (!s_jc_walkers[slot].started) {
        pthread_attr_t attr;
        pthread_t th;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 4u << 20);   /* as the pool's: a job's context is on it */
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        s_jc_walkers[slot].started = pthread_create(&th, &attr, jc_walker_main, (void*)(intptr_t)slot) == 0;
        pthread_attr_destroy(&attr);
    }
    const int ok = s_jc_walkers[slot].started;
    if (ok) {
        s_jc_walkers[slot].asked = 1;
        pthread_cond_signal(&s_jc_walkers[slot].cv);
    }
    pthread_mutex_unlock(&s_jc_walkers[slot].mu);
    return ok;
}
#endif

/* Start walking chain `slot`, whose `running` the caller has just set; 0 when no thread could be had. */
static int jc_walk_start(int slot)
{
#ifndef _WIN32
    static int s_kept = -1;   /* SPURS_JC_WALKERS=0: a new thread for every walk */
    if (s_kept < 0) { const char* e = getenv("SPURS_JC_WALKERS"); s_kept = !(e && *e == '0'); }
    if (s_kept && !jc_ab_off(JC_AB_WALKER) && jc_walker_ask(slot)) return 1;
#endif
    HANDLE th = CreateThread(NULL, 1u << 20, jc_thread, (LPVOID)(intptr_t)slot, 0, NULL);
    if (th) CloseHandle(th);
    return th != NULL;
}

static s32 jc_start(u64 jc_ea, const char* who)
{
    static int s_off = -1;
    if (s_off < 0) s_off = getenv("PS3_NO_JOBCHAIN") ? 1 : 0;

    for (int i = 0; i < MAX_JOBCHAINS; i++) {
        if (s_jobchains[i].jc_ea != (u32)jc_ea) continue;
        s_jobchains[i].run_count++;
        if (s_jobchains[i].run_count <= 3) {
            printf("[cellSpurs] %s(jc=0x%08X) run#%d entry=0x%08X\n",
                   who, (u32)jc_ea, s_jobchains[i].run_count, s_jobchains[i].entry_ea);
            jc_dump_commands(who, s_jobchains[i].entry_ea, 16);
        }
        if (s_off || !s_jobchains[i].entry_ea) return CELL_OK;
        jc_tl_chain((u32)jc_ea, 'R', 0, 0, 0);
        /* A chain is never walked twice at once: a Run that finds it busy is
         * taken up by the walk in progress (jc_thread), not dropped. */
        _InterlockedExchange(&s_jobchains[i].kicked, 1);
        if (_InterlockedCompareExchange(&s_jobchains[i].running, 1, 0) == 0) {
            if (!jc_walk_start(i)) s_jobchains[i].running = 0;
        }
        return CELL_OK;
    }
    printf("[cellSpurs] %s(jc=0x%08X) -- UNKNOWN chain (no Create seen)\n", who, (u32)jc_ea);
    return CELL_OK;
}

s32 cellSpursRunJobChain(u64 jc_ea)
{
    return jc_start(jc_ea, "RunJobChain");
}

/* cellSpursShutdownJobChain(CellSpursJobChain*) -- the other half of the pair.
 *
 * A title that starts a chain with Run/Kick ends it with Shutdown, then blocks
 * in Join until the chain has actually stopped. Leaving Shutdown unimplemented
 * is not harmless: the import logs UNIMPLEMENTED and returns whatever was in
 * r3, so the caller reads a garbage result for "did the shutdown take?" and a
 * title that checks it can decide the subsystem failed and tear itself down.
 *
 * Clearing `running` is what makes the pair honest: the host walker stops
 * grabbing new work, and the Join that follows has something true to observe.
 * Found in Tokyo Jungle, whose sound engine shuts its chain down during init
 * and then reports "failed to recv data from SPU" when the handshake does not
 * complete. */
s32 cellSpursShutdownJobChain(u64 jc_ea)
{
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8)) printf("[cellSpurs] ShutdownJobChain(jc=0x%08X)\n", (u32)jc_ea);
    for (int i = 0; i < MAX_JOBCHAINS; i++) {
        if (s_jobchains[i].jc_ea == (u32)jc_ea) {
            /* No more passes for Runs that have not been taken up, and a later
             * Run starts at the entry, as it did before chains kept their pc. */
            _InterlockedExchange(&s_jobchains[i].kicked, 0);
            _InterlockedExchange(&s_jobchains[i].from_entry, 1);
            s_jobchains[i].running = 0;   /* stop the walker; Join can now succeed */
            return CELL_OK;
        }
    }
    /* Not one of ours: still CELL_OK -- the chain is, trivially, not running. */
    return CELL_OK;
}

/* cellSpursJoinJobChain(const CellSpursJobChain*) -- one argument, as above. */
s32 cellSpursJoinJobChain(u64 jc_ea)
{
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8)) printf("[cellSpurs] JoinJobChain(jc=0x%08X)\n", (u32)jc_ea);
    /* Run/Kick walk the chain on a host thread, so Join has to wait for it.
     * Returning at once told the title its jobs were done while they were
     * still running. The Simpsons Arcade Game runs and joins a chain every
     * frame, and those jobs DMA the fragment programs and vertices of draws
     * already queued in the FIFO: the RSX drain then reached the draws first
     * (black frames, glyph quads built from half-written vertices), and the
     * next frame's Run was coalesced away while this walker was still busy,
     * so that frame's data was never written at all. */
    for (int i = 0; i < MAX_JOBCHAINS; i++) {
        if (s_jobchains[i].jc_ea != (u32)jc_ea) continue;
        while (s_jobchains[i].running) {
#ifdef _WIN32
            Sleep(0);
#else
            usleep(0);
#endif
        }
        /* Joined: the chain is finished, and a later Run starts it at its
         * entry again, as every Run did before chains kept their pc. */
        _InterlockedExchange(&s_jobchains[i].from_entry, 1);
    }
    return CELL_OK;
}

s32 cellSpursJobChainGetError(u64 jc_ea, u64 cause_out_ea)
{
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8)) printf("[cellSpurs] JobChainGetError(jc=0x%08X)\n", (u32)jc_ea);
    if (cause_out_ea) vm_write32((u32)cause_out_ea, 0);
    return CELL_OK;
}

s32 cellSpursGetJobChainId(u64 jc_ea, u64 id_out_ea)
{
    if (!jc_ea || !id_out_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    for (int i = 0; i < MAX_JOBCHAINS; i++) {
        if (s_jobchains[i].jc_ea == (u32)jc_ea) {
            vm_write32((u32)id_out_ea, (u32)i);
            return CELL_OK;
        }
    }
    vm_write32((u32)id_out_ea, 0);
    return CELL_OK;
}

/* cellSpursKickJobChain(CellSpursJobChain* jobChain, u8 numReadyCount)
 *
 * Two arguments, jobChain in r3 -- the same one-handle shape as Run/Join, not
 * (spurs, jobChain). It is the *other* way a title starts a chain: Run for one
 * that was created ready to go, Kick to hand the SPUs another `numReadyCount`
 * units of an already-created chain. Titles built on the WWS job manager use
 * Kick, so leaving this a no-op meant their chains were created and then never
 * walked -- which looks exactly like a hang with no error anywhere. */
s32 cellSpursKickJobChain(u64 jc_ea, u32 numReadyCount)
{
    (void)numReadyCount;
    return jc_start(jc_ea, "KickJobChain");
}

/* mnc: resume chains whose walk gave up on a guard that an SPU job has since
 * released. jg_wait gives up after 20 s, and from then on only a PPU Run moves
 * the chain. Midnight Club LA runs its segment chain once at boot and from then
 * on releases its guards only from the SPU (job 0x7D4D notifies, then calls
 * cellSpursRunJobChain on the SPU), long after the walk gave up. spurs_job.c
 * calls this after every job: a parked chain whose guard reads 0 in guest memory
 * is started again, and jg_wait passes the guard. Cheap: a scan of 32 slots. */
static void jc_poll_parked_guards(void)
{
    for (int i = 0; i < MAX_JOBCHAINS; i++) {
        const u32 g_ea = (u32)s_jobchains[i].parked_guard;
        if (!g_ea || s_jobchains[i].running) continue;
        const int k = jg_find(g_ea);
        /* Only a release the host credits do not account for (pending < reset):
         * PPU-notified guards keep their old behaviour, resumed by the next Run. */
        if (k < 0 || !s_jobguards[k].reset || vm_read32(g_ea) != 0 ||
            s_jobguards[k].pending >= s_jobguards[k].reset)
            continue;
        if (_InterlockedCompareExchange(&s_jobchains[i].parked_guard, 0, (long)g_ea) != (long)g_ea)
            continue;
        { static int _n = 0;
          if (PS3_LOG_FIRST(_n, 8))
              printf("[cellSpurs] chain 0x%08X: guard 0x%08X released by an SPU job -- resuming\n",
                     s_jobchains[i].jc_ea, g_ea); }
        s_jobchains[i].spu_guards = 1;
        jc_start(s_jobchains[i].jc_ea, "SpuGuardRelease");
    }
}

static int jc_wid_taken(u32 spurs_ea, u32 jc_ea, u32 wid)
{
    for (int i = 0; i < MAX_JOBCHAINS; i++)
        if (s_jobchains[i].jc_ea && s_jobchains[i].jc_ea != jc_ea && s_jobchains[i].has_wid &&
            s_jobchains[i].spurs_ea == spurs_ea && s_jobchains[i].wid == wid)
            return 1;
    return 0;
}

/* mnc: cellSpursRunJobChain called on the SPU. The SPU library does not touch
 * the chain's commands: it sets the chain workload's bit in CellSpurs+0x70
 * (wklSignal1, 0x8000 >> wid) with GETLLAR/PUTLLC (EBOOT job 0x7D4D SPU 0xE5E0)
 * and leaves the rest to the SPURS kernel. Our chains are walked by host threads,
 * so the runtime calls this after every committed PUTLLC: a bit set for one of
 * our chains is consumed and the chain is run, as a PPU Run would. Without it a
 * chain the producer job restarts from the SPU stays stopped, and the producer
 * then waits forever on an event flag that the chain's jobs set.
 * Cheap: one compare per chain against the committed line. */
static void jc_spurs_line_committed(uint32_t line_ea)
{
    if (s_jc_tl.state == 2 && line_ea == (s_jc_tl.flag_ea & ~127u)) jc_tl_put('C', ef_r16(s_jc_tl.flag_ea + EF_EVENTS), 0, 0);
    for (int i = 0; i < MAX_JOBCHAINS; i++) {
        const u32 spurs_ea = s_jobchains[i].spurs_ea;
        if (!s_jobchains[i].jc_ea || !s_jobchains[i].has_wid || !spurs_ea ||
            (spurs_ea & ~127u) != line_ea)
            continue;
        const u16 bit = (u16)(0x8000u >> (s_jobchains[i].wid & 15u));
        const u32 sig_ea = spurs_ea + SPURS_WKL_SIGNAL1;
        if (!(ef_r16(sig_ea) & bit)) continue;
        spu_lockline_lock();
        const u16 sig = ef_r16(sig_ea);
        if (sig & bit) ef_w16(sig_ea, (u16)(sig & ~bit));
        /* mnc: taking the chain's run signal is the scheduler's own bookkeeping, like the
         * coordinator's "consumed request" store, not a request: it must not wake the
         * coordinator through the store watch (spurs_request_line_written). */
        const int outer_write = t_spurs_scheduler_write;
        if (!s_spurs_store_wake_all) t_spurs_scheduler_write = 1;
        ef_line_end(sig_ea);
        t_spurs_scheduler_write = outer_write;
        if (!(sig & bit)) continue;
        { static int _n = 0;
          if (PS3_LOG_FIRST(_n, 8))
              fprintf(stderr, "[cellSpurs] chain 0x%08X: run by an SPU job (wid %u signal)\n",
                      s_jobchains[i].jc_ea, (unsigned)s_jobchains[i].wid); }
        jc_start(s_jobchains[i].jc_ea, "SpuRunJobChain");
    }
}

/* =========================================================================
 * SPURS queues (PPU<->SPU bounded FIFO; LBP's audio instance uses these).
 * Log-only bring-up: capture the shapes before wiring real state.
 * =====================================================================*/

/* SDK ABI (cell/spurs/queue.h):
 *   _cellSpursQueueInitialize(CellSpurs*, CellSpursTaskset*, CellSpursQueue*,
 *       const void* buffer, u32 size, u32 depth, CellSpursQueueDirection) */
s32 _cellSpursQueueInitialize(u64 spurs_ea, u64 taskset_ea, u64 queue_ea,
                              u64 buffer_ea, u32 size, u32 depth, u32 direction)
{
    (void)spurs_ea;
    if (!queue_ea || !buffer_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    if (!size || !depth)         return CELL_SPURS_TASK_ERROR_INVAL;

    /* Same 128-byte big-endian line as the LF variant below, and the title's
     * own call says so: it passes q=0x032B2980 with buffer=0x032B2A00, exactly
     * 0x80 apart, just as its LFQueue passes 0x4059FD00/0x4059FD80. The
     * consumer is task 5 (image 1), whose CellSpursTaskArgument points into
     * this same 0x032B2xxx block and which reads the line with GETLLAR/PUTLLC,
     * so leaving it uninitialised handed recompiled SPU code a zero-depth
     * queue to reason about. */
    uint32_t q = (uint32_t)queue_ea;
    for (uint32_t o = 0; o < 128; o += 4) vm_write32(q + o, 0);
    /* Official PS3 SDK CellSpursQueue 128-byte BE layout (verified from
     * SPU cellSpursQueueTryPushBegin / PushEnd):
     *   +0x00 s32 pop       +0x04 s32 push
     *   +0x08 u32 size      +0x0C u32 depth
     *   +0x10 u64 buffer    +0x18 u32 eventPort (0xFFFFFFFF = none)
     *   +0x1C u32 direction (+0x70 u64 eaTaskset) */
    vm_write32(q + 0x08, size);
    vm_write32(q + 0x0C, depth);
    vm_write64(q + 0x10, (u64)(uint32_t)buffer_ea);
    vm_write32(q + 0x18, 0xFFFFFFFFu);
    vm_write32(q + 0x1C, direction);
    vm_write64(q + 0x70, (u64)(uint32_t)taskset_ea);
    memset(vm_base + (uint32_t)buffer_ea, 0, (size_t)size * depth);

    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8))
        printf("[cellSpurs] _QueueInitialize(taskset=0x%08X q=0x%08X buf=0x%08X size=%u depth=%u dir=%u) -> BE line written\n",
               (u32)taskset_ea, (u32)queue_ea, (u32)buffer_ea, size, depth, direction);
    return CELL_OK;
}

s32 cellSpursQueueClear(u64 queue_ea)
{
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8)) printf("[cellSpurs] QueueClear(q=0x%08X)\n", (u32)queue_ea);
    return CELL_OK;
}

/* SDK ABI: cellSpursQueueSize(CellSpursQueue*, unsigned int* size): the number of entries in the queue.
 *
 * Without a handler the import was unresolved: it returned CELL_OK without writing *size, so a title that waits for a
 * queue to drain (QueueSize, then a short sleep while the size is above zero) read stale stack and waited out its whole
 * retry budget every frame. The occupancy is the ring's: W0 (+0x00) the pop index, W1 (+0x04) the push index, both
 * normalised (~v marks an operation in progress) and running modulo 2*W3 (+0x0C, the depth), the same model
 * cellSpursQueuePushBody uses. A queue with no depth was never initialised. */
s32 cellSpursQueueSize(u64 queue_ea, u64 size_ea)
{
    if (!queue_ea || !size_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    if (queue_ea & 0x7F)       return CELL_SPURS_TASK_ERROR_ALIGN;

    uint32_t q   = (uint32_t)queue_ea;
    int32_t  w0  = (int32_t)vm_read32(q + 0x00);
    int32_t  w1  = (int32_t)vm_read32(q + 0x04);
    int32_t  mod = (int32_t)vm_read32(q + 0x0C);
    if (mod <= 0) return CELL_SPURS_TASK_ERROR_INVAL;

    int32_t  pop  = (w0 < 0) ? ~w0 : w0;
    int32_t  push = (w1 < 0) ? ~w1 : w1;
    uint32_t n    = (uint32_t)((pop > push) ? push - pop + 2 * mod : push - pop);
    vm_write32((uint32_t)size_ea, n);

    static int _n = 0;
    if (_n < 8 || (n && _n < 64))
        printf("[cellSpurs] QueueSize(q=0x%08X) -> %u (pop=%d push=%d mod=%d)\n", q, n, pop, push, mod);
    _n++;
    return CELL_OK;
}

/* SDK ABI: cellSpursQueuePushBody(CellSpursQueue*, const void* buffer, bool isBlocking) */
s32 cellSpursQueuePushBody(u64 queue_ea, u64 data_ea, u32 isBlocking)
{
    /* SPURS_QUEUE_PUSH=1 -- EXPERIMENT, off by default.
     *
     * A deliberately self-revealing probe rather than a finished push. The
     * waiter half of the protocol is known (see PROGRESS.md phase 19): the
     * 16-byte group at queue+0x20 is a ring of blocked task ids, byte[0] the
     * count and byte[13] the cursor. The DATA half is not: which ring slot an
     * element belongs in has never been observed, because nothing has ever
     * pushed and so the consumer has never taken its non-empty path.
     *
     * So push into a CANDIDATE slot (a counter kept in the push1 half of the
     * line at +0x0C), wake the registered waiter, and let the consumer's own
     * DMA say where it actually looks. Its read address names the correct slot
     * whether or not the guess was right, which turns one run into the answer.
     * Everything is logged for that reason. */
    static int s_exp = -1;
    if (s_exp < 0) s_exp = getenv("SPURS_QUEUE_PUSH") ? 1 : 0;

    static int _n = 0;
    if (!s_exp) {
        if (_n < 8)
            printf("[cellSpurs] QueuePushBody(q=0x%08X data=0x%08X blocking=%u)\n",
                   (u32)queue_ea, (u32)data_ea, isBlocking);
        else if (_n == 8)
            printf("[cellSpurs] QueuePushBody further logs suppressed\n");
        _n++;
        return CELL_OK;
    }

    if (!queue_ea || !data_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    uint32_t q   = (uint32_t)queue_ea;
    uint32_t sz  = vm_read32(q + 0x08);
    uint32_t dep = vm_read32(q + 0x0C);
    uint32_t buf = (uint32_t)vm_read64(q + 0x10);
    uint32_t tsp = (uint32_t)vm_read64(q + 0x70);      /* eaSignal: taskset */
    if (!sz || !dep || !buf) return CELL_SPURS_TASK_ERROR_INVAL;

    /* Derived ring model (see PROGRESS.md phase 22). Working the dataflow of
     * the consumer's decision at 0x12914..0x129D0 backwards:
     *
     *   r11 = normalise(W0)        W0 = queue+0x00
     *   r2  = normalise(W1)        W1 = queue+0x04
     *   r60 = W3                   W3 = queue+0x0C
     *     where normalise(v) is  cgti/nor/selb  ==  (v >= 0 ? v : ~v)
     *
     *   r81 = r2 - r11
     *   r79 = (r2 + r60) - (r11 - r60)  =  r2 - r11 + 2*r60
     *   r68 = (r11 > r2) ? r79 : r81    =  (r2 - r11) mod 2*r60
     *   ceqi r77, r68, 0                -> the EMPTY test
     *
     * and, separately at 0x129A8..0x129B8,
     *
     *   r14 = (r60 > r11) ? r11 : r11 - r60   =  index mod r60
     *
     * which is the buffer slot. So this is an ordinary ring: W0 is the pop
     * index, W1 the push index, indices run modulo 2*W3, and the slot is the
     * index modulo W3 -- the standard scheme that keeps "full" distinguishable
     * from "empty". W3 is therefore the depth.
     *
     * And that is the bug: the initialiser left queue+0x0C at ZERO, so r60 = 0
     * and the whole computation degenerates -- occupancy is (W1-W0) mod 0 and
     * the slot is index mod 0. With both indices at 0 the empty test is
     * trivially true, which is precisely why the consumer parked every time and
     * never once read the element buffer, whatever the producer wrote. */
    uint8_t* qp = vm_base + q;

    int32_t  sync  = (int32_t)vm_read32(q + 0x00);          /* W0, pop  */
    int32_t  tail  = (int32_t)vm_read32(q + 0x04);          /* W1, push */
    int32_t  mod   = (int32_t)vm_read32(q + 0x0C);          /* W3       */
    if (mod <= 0) mod = (int32_t)dep;                       /* pre-fix queues */

    int32_t  nsync = (sync < 0) ? ~sync : sync;             /* normalise */
    int32_t  cur   = (tail < 0) ? ~tail : tail;
    uint32_t slot  = (uint32_t)(cur % mod);

    memcpy(vm_base + buf + (size_t)slot * sz, vm_base + (uint32_t)data_ea, sz);

    int32_t  nxt   = (cur + 1) % (2 * mod);
    int32_t  ntail = nxt;
    vm_write32(q + 0x04, (uint32_t)ntail);

    /* Waiter ring at +0x20: byte[0] = count, byte[1..12] = task ids. */
    uint32_t waiters = qp[0x20];
    int woke = -1;
    if (waiters > 0 && waiters <= 3 && tsp) {
        /* The entry area is m_bs[1..3] ONLY -- bytes 0x21..0x23. Shifting the
         * whole 16-byte group (as a first cut of this did) walks straight over
         * direction at +0x24 and init at +0x2C and corrupts the header; the
         * trace caught it as direction turning from 00000002 into 00020000. */
        woke = qp[0x21];
        qp[0x21] = qp[0x22];
        qp[0x22] = qp[0x23];
        qp[0x23] = 0;
        qp[0x20] = (uint8_t)(waiters - 1);
        extern void spu_taskset_signal_task(uint32_t taskset_ea, uint32_t taskId);
        spu_taskset_signal_task(tsp, (uint32_t)woke);
    }

    if (PS3_LOG_FIRST(_n, 16))
        printf("[cellSpurs] QueuePush#%d q=0x%08X slot=%u (cur=%u->%u) buf=0x%08X+0x%X "
               "size=%u depth=%u waiters=%u woke=%d sync=%d/%d tail=%d->%d taskset=0x%08X\n",
               _n, q, slot, cur, nxt, buf, slot * sz, sz, dep, waiters, woke, sync, nsync, tail, ntail, tsp);
    return CELL_OK;
}

#ifndef _WIN32
/* mnc: the pause between two looks of a blocked pop. The title's thread is waiting for SPU tasks
 * that answer within a millisecond or two, several times a frame: the fixed usleep(200) (about
 * 250 us with the kernel's timer slack) let it sleep on past the answer every time. It now spins for
 * the first microseconds and then sleeps in short steps, with this thread's slack turned down
 * until the pop returns (spurs_queue_pop_end). waited_ns: how long this pop has waited. */
static void spurs_queue_pop_pause(long long waited_ns, int* slack)
{
    enum { POP_SPIN_NS = 20000, POP_SLEEP_US = 10, POP_LONG_NS = 5000000 };
    if (jc_ab_off(JC_AB_QPOP) || waited_ns > POP_LONG_NS) { usleep(200); return; }
    if (waited_ns < POP_SPIN_NS) {
        for (int i = 0; i < 16; i++) {
#if defined(__x86_64__) || defined(__i386__)
            __builtin_ia32_pause();
#endif
        }
        return;
    }
#ifdef __linux__
    if (*slack < 0) { *slack = prctl(PR_GET_TIMERSLACK, 0, 0, 0, 0); prctl(PR_SET_TIMERSLACK, 1000, 0, 0, 0); }
#else
    (void)slack;
#endif
    usleep(POP_SLEEP_US);
}

/* The pop is done: put the thread's timer slack back and count the wait. */
static void spurs_queue_pop_end(long long from_ns, int slack)
{
#ifdef __linux__
    if (slack >= 0) prctl(PR_SET_TIMERSLACK, slack, 0, 0, 0);
#else
    (void)slack;
#endif
    if (spu_task_stats_on()) spu_task_stats_pop(from_ns ? jc_stats_now_ns() - from_ns : 0, from_ns != 0);
}
#endif

/* SDK ABI: cellSpursQueuePopBody(CellSpursQueue* queue, void* buffer,
 *                                unsigned int isPeek, unsigned int isBlocking)
 * NID 0x91066667. Counterpart to SPU cellSpursQueueTryPushBegin / PushEnd. */
s32 cellSpursQueuePopBody(u64 queue_ea, u64 data_ea, u32 isPeek, u32 isBlocking)
{
    if (!queue_ea || !data_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    if (queue_ea & 0x7Fu)      return CELL_SPURS_TASK_ERROR_ALIGN;

    const uint32_t q   = (uint32_t)queue_ea;
    const uint32_t sz  = vm_read32(q + 0x08);
    const int32_t  mod = (int32_t)vm_read32(q + 0x0C);
    const uint32_t buf = (uint32_t)vm_read64(q + 0x10);
    if (!sz || mod <= 0 || !buf) return CELL_SPURS_TASK_ERROR_INVAL;

    int32_t pop = 0;
#ifndef _WIN32
    long long blocked_from_ns = 0;   /* mnc: when this pop first found the queue empty */
    int slack = -1;                  /* mnc: the thread's timer slack before spurs_queue_pop_pause changed it */
#endif
    for (;;) {
        const int32_t w0   = (int32_t)vm_read32(q + 0x00);
        const int32_t w1   = (int32_t)vm_read32(q + 0x04);
        const int32_t npop = (w0 < 0) ? ~w0 : w0;
        const int32_t npsh = (w1 < 0) ? ~w1 : w1;
        const int32_t occ  = (npop > npsh) ? (npsh - npop + 2 * mod) : (npsh - npop);
        if (w0 >= 0 && occ > 0) {
            pop = npop;
            break;
        }
        if (!isBlocking) return CELL_SPURS_TASK_ERROR_BUSY;
#ifdef _WIN32
        Sleep(1);
#else
        const long long now_ns = jc_stats_now_ns();   /* mnc */
        if (!blocked_from_ns) blocked_from_ns = now_ns;
        spurs_queue_pop_pause(now_ns - blocked_from_ns, &slack);
#endif
    }
#ifndef _WIN32
    spurs_queue_pop_end(blocked_from_ns, slack);   /* mnc */
#endif

    const uint32_t slot = (uint32_t)(pop % mod);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    memcpy(vm_base + (uint32_t)data_ea, vm_base + buf + (size_t)slot * sz, sz);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    const int32_t nxt = isPeek ? pop : ((pop + 1) % (2 * mod));
    if (!isPeek) vm_write32(q + 0x00, (uint32_t)nxt);

    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 16))
        printf("[cellSpurs] QueuePop#%d q=0x%08X slot=%u (%d->%d) size=%u depth=%d peek=%u blk=%u\n",
               _n, q, slot, pop, nxt, sz, mod, isPeek, isBlocking);
    return CELL_OK;
}

/* =========================================================================
 * Misc SPURS surface the title links (logged CELL_OK stubs).
 * =====================================================================*/

/* cellSpursRequestIdleSpu(spurs, wid, count): the workload may also run on up to
 * `count` SPUs beyond its ready count. Stored in the instance byte the
 * kernel reads (SPURS_WKL_IDLE2). */
s32 cellSpursRequestIdleSpu(u64 spurs_ea, u64 wid64, u64 count64)
{
    const u32 wid = (u32)wid64, count = (u32)count64;
    if (!spurs_ea) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    if (wid >= CELL_SPURS_MAX_WORKLOAD) return CELL_SPURS_CORE_ERROR_INVAL;
    struct SpursInst* si;
    s32 rc = spurs_api_lock((u32)spurs_ea, &si);
    if (rc) return rc;
    if (!s_workloads[wid].in_use || s_workloads[wid].spurs_ea != si->ea) {
        spurs_api_unlock(si); return CELL_SPURS_CORE_ERROR_SRCH;   /* same as SetMaxContention */
    }
    vm_write8(si->ea + SPURS_WKL_IDLE2 + wid, (u8)count);
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8))
        printf("[cellSpurs] RequestIdleSpu(spurs=0x%08X wid=%u count=%u)\n", (u32)spurs_ea, wid, count);
    spurs_api_unlock(si);
    return CELL_OK;
}

s32 cellSpursGetInfo(u64 spurs_ea, u64 info_ea)
{
    struct SpursInst* si = spurs_inst_find((u32)spurs_ea);
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 4)) printf("[cellSpurs] GetInfo(spurs=0x%08X info=0x%08X)\n", (u32)spurs_ea, (u32)info_ea);
    if (info_ea) {
        vm_write32((u32)info_ea, si ? si->nspus : 1);   /* nSpus */
        for (int o = 4; o < 0x48; o += 4) vm_write32((u32)info_ea + o, 0);
        /* spuThreadGroup (0x24) and spuThreads[8] (0x28): ids the game passes to sys_spu_thread_write_snr to wake the
         * policy module of its own workload. They are pseudo ids that cellSpurs_post_snr resolves. */
        if (si) {
            u32 idx = (u32)(si - s_inst);
            vm_write32((u32)info_ea + 0x24, SPURS_SPU_TID(idx, 0xF));
            for (u32 n = 0; n < si->nspus && n < 8; n++)
                vm_write32((u32)info_ea + 0x28 + 4 * n, SPURS_SPU_TID(idx, n));
        }
    }
    return CELL_OK;
}

/* sys_spu_thread_write_snr on a pseudo SPU thread id of cellSpursGetInfo (see SPURS_SPU_TID). */
int cellSpurs_post_snr(u32 tid, u32 num, u32 val)
{
    if ((tid & 0xFF000000u) != SPURS_SPU_TID_BASE) return -1;
    u32 idx = (tid >> 4) & 0xF, n = tid & 0xF;
    if (idx >= MAX_SPURS_INST) return -1;
    u32 ea = __atomic_load_n(&s_inst[idx].ea, __ATOMIC_ACQUIRE);
    if (!ea || n >= s_inst[idx].nspus) return -1;
    return spurs_policy_post_snr(ea, n, num, val);
}

s32 cellSpursSetExceptionEventHandler(u64 spurs_ea, u64 handler_ea, u64 arg_ea)
{
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 4))
        printf("[cellSpurs] SetExceptionEventHandler(spurs=0x%08X handler=0x%08X)\n",
               (u32)spurs_ea, (u32)handler_ea);
    return CELL_OK;
}

s32 cellSpursGetWorkloadInfo(u64 spurs_ea, u32 wid, u64 info_ea)
{
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8)) printf("[cellSpurs] GetWorkloadInfo(wid=%u info=0x%08X)\n", wid, (u32)info_ea);

    if (!spurs_ea || !info_ea)
        return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    if (wid >= SPURS_MAX_WID || !s_workloads[wid].in_use)
        return CELL_SPURS_CORE_ERROR_INVAL;

    /* CellSpursWorkloadInfo is a GUEST out-buffer (cell/spurs/workload_types.h),
     * big-endian, 32-bit pointers. This used to return CELL_OK writing NOTHING,
     * so the guest read whatever stale bytes sat at info_ea as the descriptor.
     * Fill the header from our workload mirror + the live BE instance counters;
     * zero the pointer/name/hook fields we do not track. Byte fields are single
     * bytes (endian-neutral); multi-byte fields go through vm_write* (BE). */
    const SpursWorkload* w = &s_workloads[wid];
    u32 base = (u32)info_ea;
    for (u32 o = 0; o < 0x30; o += 4) vm_write32(base + o, 0);   /* header clean */

    vm_write64(base + 0x00, w->data);                            /* data        */
    for (int b = 0; b < 8 && b < CELL_SPURS_MAX_SPU; b++)
        *(vm_base + base + 0x08 + b) = w->priority[b];           /* priority[8] */
    vm_write32(base + 0x10, (u32)(uintptr_t)w->pm);              /* policyModule (32-bit EA) */
    vm_write32(base + 0x14, w->sizePm);                          /* sizePolicyModule */
    /* nameClass/nameInstance (0x18/0x1C): not tracked -> left 0 by the zero above. */

    u32 se = (u32)spurs_ea;
    const struct SpursInst* si = spurs_inst_find(se);
    const int is2 = si && si->is2;
    *(vm_base + base + 0x20) = wkl_count_get(se, SPURS_WKL_CURCONT, wid, is2); /* contention */
    *(vm_base + base + 0x21) = (u8)w->minContention;                       /* minContention */
    *(vm_base + base + 0x22) = (u8)w->maxContention;                       /* maxContention */
    *(vm_base + base + 0x23) = *(vm_base + se + wkl_ready_off(wid));       /* readyCount   */
    /* idleSpuRequest; a CellSpurs2 uses those bytes for readyCount2. */
    *(vm_base + base + 0x24) = is2 ? 0 : *(vm_base + se + SPURS_WKL_IDLE2 + wid);
    *(vm_base + base + 0x25) = (vm_read16(se + wkl_signal_off(wid)) & wkl_signal_bit(wid)) ? 1 : 0;
    return CELL_OK;
}

static u32 spurs_shutdown_timeout_ms(void)
{
    static u32 v;
    if (!v) {
        const char* e = getenv("SPURS_SHUTDOWN_MS");
        long n = e ? atol(e) : 0;
        v = (n > 0) ? (u32)n : 2000u;
    }
    return v;
}

/* Shutdown stops new dispatch: the coordinator only starts a workload that is
 * enabled and in the runnable state. A policy already running carries on, and
 * WaitForWorkloadShutdown drains it, bounded by SPURS_SHUTDOWN_MS (default
 * 2000), so a title's teardown cannot free memory a policy is still using. */
s32 cellSpursShutdownWorkload(u64 spurs_ea, u32 wid)
{
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8)) printf("[cellSpurs] ShutdownWorkload(wid=%u)\n", wid);
    if (wid >= SPURS_MAX_WID) return CELL_SPURS_CORE_ERROR_INVAL;

    struct SpursInst* si;
    s32 rc = spurs_api_lock((u32)spurs_ea, &si);
    if (rc) return rc;
    if (!s_workloads[wid].in_use || s_workloads[wid].spurs_ea != si->ea) {
        spurs_api_unlock(si); return CELL_SPURS_CORE_ERROR_SRCH;
    }
    spu_lockline_lock();
    vm_base[si->ea + wkl_ready_off(wid)] = 0;
    ef_w16(si->ea + wkl_signal_off(wid),
           (u16)(vm_read16(si->ea + wkl_signal_off(wid)) & ~wkl_signal_bit(wid)));
    ef_line_end(si->ea);
    si->idle[wid] = 0;
    vm_write8(si->ea + wkl_state_off(wid), 3);
    vm_write32(si->ea + SPURS_WKL_ENABLED,
               vm_read32(si->ea + SPURS_WKL_ENABLED) & ~(0x80000000u >> wid));
    spurs_api_unlock(si);
    return CELL_OK;
}

s32 cellSpursWaitForWorkloadShutdown(u64 spurs_ea, u32 wid)
{
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8)) printf("[cellSpurs] WaitForWorkloadShutdown(wid=%u)\n", wid);
    if (wid >= SPURS_MAX_WID) return CELL_SPURS_CORE_ERROR_INVAL;

    struct SpursInst* si;
    s32 rc = spurs_api_lock((u32)spurs_ea, &si);
    if (rc) return rc;
    if (!s_workloads[wid].in_use || s_workloads[wid].spurs_ea != si->ea) {
        spurs_api_unlock(si); return CELL_SPURS_CORE_ERROR_SRCH;
    }
    /* Drop the registry lock while waiting: a policy on its way out takes
     * si->lock and then the registry lock, so holding it would stop the drain. */
    ReleaseSRWLockExclusive(&s_workload_registry_lock);
    const u32 timeout_ms = spurs_shutdown_timeout_ms();
    const DWORD t0 = GetTickCount();
    while (si->active[wid]) {
        const DWORD elapsed = GetTickCount() - t0;
        if (elapsed >= timeout_ms) { rc = CELL_SPURS_POLICY_MODULE_ERROR_BUSY; break; }
        SleepConditionVariableSRW(&si->wake, &si->lock, timeout_ms - elapsed, 0);
    }
    ReleaseSRWLockExclusive(&si->lock);
    return rc;
}

/* =========================================================================
 * Task LS patterns and context save area sizing.
 *
 * Saints Row 2 builds every taskset through this sequence (func_009F56E0):
 *
 *   _cellSpursTasksetAttributeInitialize(attr, ...)
 *   cellSpursTasksetAttributeSetName(attr, name)
 *   cellSpursTasksetAttributeSetTasksetSize(attr, size)
 *   cellSpursCreateTasksetWithAttribute(spurs, taskset, attr)
 *   ...
 *   _cellSpursQueueInitialize(...) / cellSpursQueueAttachLv2EventQueue(q)
 *   cellSpursTaskGetReadOnlyAreaPattern(&ro,   elf)
 *   cellSpursTaskGetContextSaveAreaSize (&size, &ls)   ls = default & ~ro
 *   _cellSpursTaskAttributeInitialize(attr2, .., size, &ls, ..)
 *
 * The ABI of the last two is not guesswork -- it is readable straight off the
 * call site. At 0x009F5878 the caller sets r3 = sp+0x70 and r4 = r25, where
 * r25 = sp+0x90 (set at 0x009F5744) is exactly the 16-byte pattern the two
 * `andc`+`std` pairs at 0x009F5888..0x009F5894 had just built. After the call
 * it does `lwz r11, 0x70(r1)` -- reading a u32 back out of r3 -- checks it
 * against 0x2D400 and bails if it does not fit, then stores the size and the
 * pattern pointer side by side at sp+0x84/sp+0x88 for the task attribute. So:
 *
 *   s32 cellSpursTaskGetContextSaveAreaSize(u32* size_out,
 *                                           const CellSpursTaskLsPattern* ls);
 *
 * A task's context save area holds the SPU register file plus every 2 KB local
 * store block the task may dirty; the read-only blocks (its code/rodata, which
 * can simply be reloaded from the ELF) are masked out by the caller first.
 * Local store is 256 KB and the pattern is 128 bits, so one bit == 2 KB.
 * =====================================================================*/

#define SPURS_LS_BLOCK      2048u    /* 256 KB local store / 128 pattern bits */
#define SPURS_CTX_HDR       2048u    /* 128 SPU registers x 16 bytes          */
#define SPURS_CTX_ALIGN     128u     /* CELL_SPURS_TASK_CONTEXT_SAVE_AREA_ALIGN */

/* cellSpursTaskGetReadOnlyAreaPattern(CellSpursTaskLsPattern* pattern,
 *                                     const void* elf)
 *
 * Mark the local-store blocks covered by the image's NON-writable PT_LOAD
 * segments. The caller clears these out of its default pattern, so anything we
 * fail to report simply ends up saved as well -- costing context space, never
 * correctness. Bit numbering is PPC-style (bit 0 = MSB of the first word), and
 * the size path below only ever popcounts the result, so a bit-order mistake
 * here cannot change the computed size.
 */
s32 cellSpursTaskGetReadOnlyAreaPattern(u64 pattern_ea, u64 elf_ea)
{
    if (!pattern_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    u64 word[2] = { 0, 0 };

    if (elf_ea) {
        const uint8_t* img = vm_base + (uint32_t)elf_ea;
        if (img[0] == 0x7F && img[1] == 'E' && img[2] == 'L' && img[3] == 'F' &&
            img[4] == 1 /*ELFCLASS32*/ && img[5] == 2 /*ELFDATA2MSB*/) {
            uint32_t e_phoff = ((uint32_t)img[0x1C] << 24) | ((uint32_t)img[0x1D] << 16) |
                               ((uint32_t)img[0x1E] << 8)  |  (uint32_t)img[0x1F];
            uint16_t e_phentsize = (uint16_t)((img[0x2A] << 8) | img[0x2B]);
            uint16_t e_phnum     = (uint16_t)((img[0x2C] << 8) | img[0x2D]);
            if (e_phentsize < 0x20) e_phentsize = 0x20;

            for (uint16_t i = 0; i < e_phnum; i++) {
                const uint8_t* ph = img + e_phoff + (size_t)i * e_phentsize;
                #define BE32(p) (((uint32_t)(p)[0] << 24) | ((uint32_t)(p)[1] << 16) | \
                                 ((uint32_t)(p)[2] << 8)  |  (uint32_t)(p)[3])
                uint32_t p_type  = BE32(ph + 0x00);
                uint32_t p_vaddr = BE32(ph + 0x08);
                uint32_t p_memsz = BE32(ph + 0x14);
                uint32_t p_flags = BE32(ph + 0x18);
                #undef BE32
                if (p_type != 1 /*PT_LOAD*/ || !p_memsz) continue;
                if (p_flags & 2 /*PF_W*/)                continue;   /* writable: must be saved */
                if ((uint64_t)p_vaddr + p_memsz > SPU_LS_SIZE) continue;

                uint32_t first = p_vaddr / SPURS_LS_BLOCK;
                uint32_t last  = (p_vaddr + p_memsz - 1) / SPURS_LS_BLOCK;
                for (uint32_t b = first; b <= last && b < 128; b++)
                    word[b >> 6] |= (u64)1 << (63 - (b & 63));
            }
        }
    }

    vm_write64((uint32_t)pattern_ea,     word[0]);
    vm_write64((uint32_t)pattern_ea + 8, word[1]);

    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8))
        printf("[cellSpurs] TaskGetReadOnlyAreaPattern(elf=0x%08X) -> %016llX %016llX\n",
               (u32)elf_ea, (unsigned long long)word[0], (unsigned long long)word[1]);
    return CELL_OK;
}

/* cellSpursTaskGetContextSaveAreaSize(u32* size_out,
 *                                     const CellSpursTaskLsPattern* lsPattern) */
s32 cellSpursTaskGetContextSaveAreaSize(u64 size_out_ea, u64 pattern_ea)
{
    if (!size_out_ea || !pattern_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;

    u64 hi = vm_read64((uint32_t)pattern_ea);
    u64 lo = vm_read64((uint32_t)pattern_ea + 8);

    uint32_t blocks = 0;
    for (int i = 0; i < 64; i++) {
        if (hi & ((u64)1 << i)) blocks++;
        if (lo & ((u64)1 << i)) blocks++;
    }

    uint32_t size = SPURS_CTX_HDR + blocks * SPURS_LS_BLOCK;
    size = (size + (SPURS_CTX_ALIGN - 1)) & ~(SPURS_CTX_ALIGN - 1);

    vm_write32((uint32_t)size_out_ea, size);

    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8))
        printf("[cellSpurs] TaskGetContextSaveAreaSize(ls=%016llX %016llX, %u blocks) -> %u (0x%X)\n",
               (unsigned long long)hi, (unsigned long long)lo, blocks, size, size);
    return CELL_OK;
}

/* cellSpursBarrierInitialize(CellSpursTaskset* taskset, CellSpursBarrier* barrier,
 *                            u32 total)
 *
 * A barrier is 128 bytes, 128-aligned, opaque in the SDK: the PPU only
 * initialises it, and the tasks of `taskset` meet at it from the SPU through
 * the barrier code linked into their own images. That code reads the count
 * of tasks still to arrive as a u32 at +0x04 and the owning taskset's EA at
 * +0x34, the layout reverse engineering of the SPU side has found; the rest
 * starts zeroed. Up to 128 tasks, one per taskset slot.
 */
s32 cellSpursBarrierInitialize(u64 taskset_ea, u64 barrier_ea, u32 total)
{
    if (!taskset_ea || !barrier_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    if ((taskset_ea & 127u) || (barrier_ea & 127u)) return CELL_SPURS_TASK_ERROR_ALIGN;
    if (!total || total > 128u) return CELL_SPURS_TASK_ERROR_INVAL;

    for (uint32_t o = 0; o < 128u; o += 8u) vm_write64((uint32_t)barrier_ea + o, 0);
    vm_write32((uint32_t)barrier_ea + 0x04, total);
    vm_write32((uint32_t)barrier_ea + 0x34, (uint32_t)taskset_ea);

    printf("[cellSpurs] BarrierInitialize(taskset=0x%08X, barrier=0x%08X, total=%u)\n",
           (u32)taskset_ea, (u32)barrier_ea, total);
    return CELL_OK;
}

/* cellSpursGetTasksetInfo(const CellSpursTaskset* taskset, CellSpursTasksetInfo* info)
 *
 * CellSpursTasksetInfo is 128 per-task entries of 0x48 bytes, then the
 * taskset's own fields: argument (u64, +0x2400), workload id (+0x2408), last
 * scheduled task (+0x240C), name, exception handler and its argument
 * (+0x2410..+0x241B), and the taskset's size (+0x241C). The taskset-level
 * fields are filled from the taskset itself; the per-task entries are left
 * zeroed, which reads as "no task", since nothing here tracks a task's state
 * the way the SPU kernel does. Twisted Metal's post-FX init reads the
 * workload id back from it.
 */
#define TSI_ARGUMENT     0x2400u
#define TSI_WORKLOAD     0x2408u
#define TSI_LAST_TASK    0x240Cu
#define TSI_SIZE         0x241Cu
#define TSI_BYTES        0x2420u

s32 cellSpursGetTasksetInfo(u64 taskset_ea, u64 info_ea)
{
    if (!taskset_ea || !info_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    if (taskset_ea & 127u) return CELL_SPURS_TASK_ERROR_ALIGN;

    const uint32_t ts = (uint32_t)taskset_ea, info = (uint32_t)info_ea;
    for (uint32_t o = 0; o < TSI_BYTES; o += 4u) vm_write32(info + o, 0);
    vm_write64(info + TSI_ARGUMENT, vm_read64(ts + CSTS_ARGS));
    vm_write32(info + TSI_WORKLOAD, vm_read32(ts + CSTS_WID));
    vm_write32(info + TSI_LAST_TASK, 0);
    vm_write32(info + TSI_SIZE, vm_read32(ts + CSTS_SIZE_FIELD));
    return CELL_OK;
}

/* NID 0x8F122EF8: the SDK supports the base and extended taskset sizes.
 * Attributes retain the existing host layout; creation writes guest BE fields. */
s32 cellSpursTasksetAttributeSetTasksetSize(CellSpursTasksetAttribute* attr, u32 size)
{
    u32 ea = (u32)(uintptr_t)attr;
    if (!ea) return (s32)0x80410911u;
    if (ea & 7u) return (s32)0x80410910u;
    if (size != 0x1900u && size != 0x2900u) return (s32)0x80410902u;
    if (!spurs_guest_range_valid(ea, sizeof(*attr))) return (s32)0x8041090Du;
    attr = GUEST_PTR(attr, CellSpursTasksetAttribute*);
    attr->tasksetSize = size;
    return CELL_OK;
}

/* cellSpursQueueAttachLv2EventQueue(CellSpursQueue*)
 * The queue's completion signalling runs through our own event-flag path, so
 * there is no lv2 queue to bind; accept and log. */
s32 cellSpursQueueAttachLv2EventQueue(u64 queue_ea)
{
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8)) printf("[cellSpurs] QueueAttachLv2EventQueue(q=0x%08X)\n", (u32)queue_ea);
    return CELL_OK;
}

/* _cellSpursLFQueueInitialize(void* pTasksetOrSpurs, CellSpursLFQueue* pQueue,
 *      const void* buffer, u32 size, u32 depth, u32 direction)
 *
 * This one CANNOT be a stub, because the consumer is recompiled SPU code that
 * reads the queue out of main memory itself. Disassembling image 1 around the
 * task's WAIT_SIGNAL call site (LS 0x12B80) shows the real protocol: it builds
 * a 128-byte line at LS 0x80 and commits it with
 *
 *   wrch MFC_LSA,0x80 / MFC_EAH / MFC_EAL / MFC_Size,128 / MFC_Cmd,0xB4 (PUTLLC)
 *   rdch MFC_RdAtomicStat ; brnz -> retry
 *
 * i.e. a GETLLAR/PUTLLC lock-line atomic on the queue's own cache line. So the
 * bytes in guest memory ARE the interface, and they have to be the real
 * big-endian CellSyncLFQueue: one 128-byte, 128-aligned line.
 *
 *   0x00 pop1     0x10 size     0x18 buffer(u64)  0x24 direction  0x2C init
 *   0x08 push1    0x14 depth    0x20 bs[4]        0x28 v1         0x70 eaSignal
 *
 * The title's own call corroborates the size: it passes q=0x4059FD00 with
 * buffer=0x4059FD80, exactly 128 bytes later.
 *
 * NOTE: libs/sync/cellSync.c has a CellSyncLFQueue too, but that one is a
 * HOST-native struct (atomic_uint, a 64-bit host buffer pointer). It is fine
 * for a queue both of whose ends are HLE, and completely wrong here -- writing
 * it into guest memory would hand the SPU a host pointer where a 32-bit big-
 * endian EA belongs. Hence a separate, guest-accurate initializer rather than
 * delegating to it.
 *
 * What is set here is only what the arguments determine outright: size, depth,
 * buffer, direction, and the init flag, over a zeroed line (the documented
 * empty state). The bs[]/v1 slot state machine is left zero -- see PROGRESS.md;
 * it is not guessed at. */
s32 _cellSpursLFQueueInitialize(u64 owner_ea, u64 queue_ea, u64 buffer_ea,
                                u32 size, u32 depth, u32 direction)
{
    if (!queue_ea || !buffer_ea) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    if (!size || !depth)         return CELL_SPURS_TASK_ERROR_INVAL;

    uint32_t q = (uint32_t)queue_ea;
    for (uint32_t o = 0; o < 128; o += 4) vm_write32(q + o, 0);

    /* W3 at +0x0C is the ring modulus the consumer reduces indices by: the
     * empty test is (W1-W0) mod 2*W3 and the buffer slot is index mod W3
     * (derived at 0x12914..0x129B8). Leaving it zero degenerated both and made
     * the queue look permanently empty no matter what a producer wrote. */
    vm_write32(q + 0x0C, depth);
    vm_write32(q + 0x10, size);
    vm_write32(q + 0x14, depth);
    vm_write64(q + 0x18, (u64)(uint32_t)buffer_ea);   /* bcptr<void,u64> */
    /* NOT direction at +0x24 and NOT init at +0x2C. Both sit inside the
     * 16-byte group at +0x20..+0x2F that the consumer owns and shifts wholesale
     * (shlqbyi <group>,1 at 0x12A0C). The trace shows the two values we used to
     * write there marching through it one byte per dequeue --
     *   +0x24: 00000002 -> 00000200 -> 00020000 -> 02000000
     *   +0x2C: 00000001 -> 00000100 -> 00010000 -> 01000000
     * -- i.e. we were feeding garbage into the SPU's own state every cycle.
     * Whatever holds direction/init, it is not these offsets. */                          /* init: constructed */
    vm_write64(q + 0x70, (u64)(uint32_t)owner_ea);    /* eaSignal <- taskset/spurs */

    memset(vm_base + (uint32_t)buffer_ea, 0, (size_t)size * depth);

    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8))
        printf("[cellSpurs] _LFQueueInitialize(owner=0x%08X q=0x%08X buf=0x%08X size=%u depth=%u dir=%u) -> BE line written\n",
               (u32)owner_ea, (u32)queue_ea, (u32)buffer_ea, size, depth, direction);
    return CELL_OK;
}

s32 cellSpursLFQueueAttachLv2EventQueue(u64 queue_ea)
{
    static int _n = 0;
    if (PS3_LOG_FIRST(_n, 8)) printf("[cellSpurs] LFQueueAttachLv2EventQueue(q=0x%08X)\n", (u32)queue_ea);
    return CELL_OK;
}
