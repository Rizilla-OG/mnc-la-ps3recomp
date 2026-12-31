/*
 * mnc: rsx_draw_queue.h: a thread that decodes draws' vertices behind the thread that executes RSX
 * commands, for rsx_draw_engine.c (the only file that includes this).
 *
 * Reading a draw's vertices and indices out of guest memory is about a third of the RSX thread's
 * work, and nothing else in the engine needs the result: the host draw is recorded with its place
 * in the vertex ring, and what goes there only has to be there when the batch is submitted. So
 * that work is queued here and done in order on a second thread, several draws behind.
 *
 * What must not change is what the guest can see. It uses a piece of vertex memory again once the
 * RSX says it is past it: through GET, or through a label. Both are therefore written in turn with
 * the work: while any is outstanding, a guest-visible write goes into the same queue
 * (rsx_queue_write) and lands after every read queued before it. Whatever else could tell the
 * guest that a draw is over waits for the queue to run empty (rsx_queue_drain).
 *
 * One producer, the RSX thread, and two consumers, the threads started here. Two rings: short
 * entries, and slots for the work itself, which is too large to copy twice.
 *
 * Both consumers go through every entry in order, the second behind the first. The first one runs
 * the work. When the engine also records its host draws there, that alone fills a thread, so a
 * piece of work can leave its second half, the reading and moving of vertices, to the thread
 * behind (rsx_queue_fill). That one also does the guest-visible writes, because it is the last to
 * read guest memory. So an entry counts as started when the first thread is past it, and as done
 * when the second is.
 *
 * A consumer spins while there is work about, and sleeps when none has come for about a fifth of
 * a millisecond (or sooner, see rsx_queue_spins). It is woken when a few entries have come together or
 * when somebody waits for one, and otherwise gets up by itself (rsx_queue_should_wake). The RSX thread, when it
 * has to wait for the two, spins for a while and then sleeps too. Both keep to the CPUs that share an L3 cache with the RSX thread's, because the
 * entries travel between them.
 *
 * Linux only (futex, sched_setaffinity). Elsewhere rsx_queue_start says no, and the engine does
 * all of it on the RSX thread.
 */
#ifndef RSX_DRAW_QUEUE_H
#define RSX_DRAW_QUEUE_H

#include "ps3emu/ps3types.h"

typedef void (*rsx_queue_fn)(void* work);

/* One write to guest memory and whatever goes with it. Called on the queue's thread. */
typedef void (*rsx_queue_write_fn)(u32 ea, u32 value);

/* Set on the queue's own threads only: what they call can tell where it runs. */
enum { RSX_QUEUE_NOT = 0, RSX_QUEUE_FIRST = 1, RSX_QUEUE_FILL = 2 };
static _Thread_local int t_rsx_queue;

/* in-run comparison SPURS_AB=fill (libs/spurs/cellSpurs.c): nonzero = the first thread does whole pieces of work */
volatile int g_rsx_queue_fill_off;
/* the same for SPURS_AB=look: nonzero = the threads look for work as long as RSX_QUEUE_SPINS says, whatever is set */
volatile int g_rsx_queue_spins_off;

/* Fewer pieces of work outstanding than there are slots for, 0 = all: for comparing within one run
 * (SPURS_AB=qslots). A title hands its draws over in bursts. With 256, the RSX thread of Midnight Club LA
 * finds no room some twenty times a frame and spends a tenth of its time waiting for it. 1024 slots took
 * that wait away, but the frames came no faster: whatever waits here is not what the frame waits for. */
volatile unsigned int g_rsx_queue_limit;
/* the same for SPURS_AB=qwake: nonzero = a sleeping thread is woken for every entry, and the RSX thread never sleeps
 * while it waits */
volatile int g_rsx_queue_wake_each;
/* the same for SPURS_AB=qlabel: nonzero = a write the guest may wait for (a label) wakes both threads at once */
volatile int g_rsx_queue_labels_urgent;
/* In-run comparisons SPURS_AB=qbatch and =qspin: nonzero = a consumer is woken for each entry before the one somebody waits
 * for, and the RSX thread looks RSX_QUEUE_WAIT_SPINS times whatever PS3RECOMP_ENG_DRAW_HELPER_WAIT_SPINS says. */
volatile int g_rsx_queue_urgent_each;
volatile int g_rsx_queue_wait_spins_off;

/* Pieces of work handed over since the start: the RSX thread counts, whoever wants reads (SPURS_AB=same). */
unsigned long g_rsx_draw_count;

#define RSX_QUEUE_WORK_BYTES 16384u  /* room for one piece of work; only what is used of it is touched */

#if defined(__linux__) && defined(__x86_64__)
#include <emmintrin.h>
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define RSX_QUEUE_ENTRIES     4096u    /* a power of two */
#define RSX_QUEUE_SLOTS       256u     /* pieces of work outstanding at most; fewer than entries */
#define RSX_QUEUE_LOOK_EVERY  32u      /* pieces of work between two looks for slots that are free again */
#define RSX_QUEUE_SPINS       12000u   /* pauses without work before the thread sleeps: ~0.2 ms, see rsx_queue_spins */
#define RSX_QUEUE_WAIT_SPINS  4000u    /* pauses in a wait before it starts giving its CPU away */
#define RSX_QUEUE_SLEEP_NS    100000   /* how long it sleeps at a time, see rsx_queue_post_one */
#define RSX_QUEUE_SLACK_NS    5000     /* and how much later than that it may be; usual is 50000 */
#define RSX_QUEUE_REST_NS     1000000  /* and once nothing has come for RSX_QUEUE_NAPS of those */
#define RSX_QUEUE_NAPS        3u
#define RSX_QUEUE_WAKE_AT     8u       /* entries that wake a thread from a short sleep, see rsx_queue_should_wake */
#define RSX_QUEUE_CPU_EVERY   1024u    /* pieces of work between two looks at the RSX thread's CPU */
#define RSX_QUEUE_CPU_WORDS   16u      /* CPU mask: 1024 CPUs */

typedef struct rsx_queue_entry {
    rsx_queue_write_fn write;   /* what does the write; NULL: this is a piece of work */
    u32 a, b;                   /* a write's address and value; a piece of work's slot */
} rsx_queue_entry;

static struct {
    /* the producer's line */
    _Alignas(64) _Atomic u32 posted;   /* entries handed over so far (wraps) */
    _Atomic int cpu;                   /* the RSX thread's CPU when it last looked, -1 at first */
    _Atomic u32 urgent;                /* somebody waits for the entries before this one */
    /* the first consumer's line */
    _Alignas(64) _Atomic u32 begun;    /* entries it is past (wraps): run, or for a write only looked at */
    /* the second consumer's line */
    _Alignas(64) _Atomic u32 done;     /* entries carried out so far (wraps) */
    /* their sleep */
    _Alignas(64) _Atomic u32 asleep;   /* futex: RSX_QUEUE_NAP or RSX_QUEUE_REST while the first sleeps or is about to */
    _Alignas(64) _Atomic u32 fill_asleep;   /* the same for the second */
    _Alignas(64) _Atomic u32 producer_asleep;   /* futex: 1 while the RSX thread sleeps in rsx_queue_wait_count, ... */
    _Atomic u32 producer_entry;        /* ... until this many entries are begun or done */
    /* the first consumer's own */
    _Alignas(64) u32 running;          /* the entry it is at */
    /* the producer's own */
    _Alignas(64) int started;          /* 0 not tried, 1 running, -1 cannot */
    u32 next;                          /* = posted */
    u32 seen_done;                     /* done when it last looked: often enough to know */
    u32 seen_begun;                    /* the same for begun */
    u32 free_slots[RSX_QUEUE_SLOTS];   /* a stack: the slot freed last goes first, it is still in the caches */
    u32 n_free;
    u32 taken;                         /* the slot rsx_queue_slot gave last, not handed over yet; else RSX_QUEUE_SLOTS */
    u32 reclaimed;                     /* entries whose slots are back in free_slots (wraps) */
    u32 mark;                          /* entries that must be done for rsx_queue_finish_marked */
    int stats_on;                      /* PS3RECOMP_ENG_DRAW_HELPER_STATS=1 */
    u32 stat_work, stat_writes, stat_drains, stat_drain_waits, stat_full;
    unsigned long long stat_pauses;
    u32 stat_wakes, stat_sleeps;       /* system calls of the RSX thread: to wake the first consumer, and to sleep itself */
    rsx_queue_entry latest;            /* a write held back, see rsx_queue_write_latest; write NULL: none */
    rsx_queue_entry entries[RSX_QUEUE_ENTRIES];
    struct {
        _Alignas(64) rsx_queue_fn fn;
        rsx_queue_fn fill;             /* its second half, set by the first consumer; NULL: none */
        _Alignas(64) unsigned char work[RSX_QUEUE_WORK_BYTES];
    } slots[RSX_QUEUE_SLOTS];
} s_queue;

static long rsx_queue_futex(_Atomic u32* word, int op, u32 value)
{
    return syscall(SYS_futex, word, op | FUTEX_PRIVATE_FLAG, value, NULL, NULL, 0);
}

/* Keep the calling thread to the CPUs that share an L3 cache with `cpu`, among those it may use
 * at all (`allowed`). Nothing changes when the machine does not say. */
static void rsx_queue_stay_near(int cpu, const unsigned long* allowed)
{
    char path[96], list[256];
    snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cache/index3/shared_cpu_list", cpu);
    FILE* f = fopen(path, "r");
    if (!f) return;
    const int got = fgets(list, sizeof list, f) != NULL;
    fclose(f);
    if (!got) return;
    unsigned long mask[RSX_QUEUE_CPU_WORDS] = { 0 }, any = 0;
    const u32 bits = (u32)(8u * sizeof mask[0]);
    for (char* p = list; *p >= '0' && *p <= '9';) {   /* "0-5,12-17" */
        const unsigned long first = strtoul(p, &p, 10);
        const unsigned long last = *p == '-' ? strtoul(p + 1, &p, 10) : first;
        for (unsigned long c = first; c <= last && c < RSX_QUEUE_CPU_WORDS * bits; c++)
            mask[c / bits] |= 1ul << (c % bits);
        if (*p == ',') p++;
    }
    for (u32 i = 0; i < RSX_QUEUE_CPU_WORDS; i++) any |= mask[i] &= allowed[i];
    if (any) syscall(SYS_sched_setaffinity, 0, sizeof mask, mask);
}

/* What a consumer keeps to itself while it waits for entries. */
typedef struct rsx_queue_waiter {
    _Atomic u32* head;                 /* it may take entries before this one */
    _Atomic u32* asleep;               /* its futex */
    u32 idle;                          /* pauses since the last entry */
    int near;                          /* the CPU it keeps near to, -1 none yet */
    int may_move;                      /* allowed is known */
    unsigned long allowed[RSX_QUEUE_CPU_WORDS];
} rsx_queue_waiter;

static void rsx_queue_waiter_init(rsx_queue_waiter* w, _Atomic u32* head, _Atomic u32* asleep)
{
    memset(w, 0, sizeof *w);
    w->head = head;
    w->asleep = asleep;
    w->near = -1;
    prctl(PR_SET_TIMERSLACK, RSX_QUEUE_SLACK_NS, 0, 0, 0);
    w->may_move = syscall(SYS_sched_getaffinity, 0, sizeof w->allowed, w->allowed) > 0;
}

/* PS3RECOMP_ENG_DRAW_HELPER_SPINS=<pauses> (default RSX_QUEUE_SPINS): how long the two threads look for work before
 * they sleep. Looking saves the wake where a CPU is free for it. On a machine with few cores, or with one limit of
 * power for CPU and GPU, it takes time and power from the others. */
static u32 s_queue_spins = RSX_QUEUE_SPINS;
/* PS3RECOMP_ENG_DRAW_HELPER_WAIT_SPINS=<pauses> (default RSX_QUEUE_WAIT_SPINS): the same for the RSX thread when it
 * waits for these two. */
static u32 s_queue_wait_spins = RSX_QUEUE_WAIT_SPINS;
static u32 rsx_queue_spins(void)
{
    return g_rsx_queue_spins_off ? RSX_QUEUE_SPINS : s_queue_spins;
}

/* The two ways a consumer sleeps, the values of its futex. From a nap it gets up by itself so soon that whoever hands
 * it an entry can leave it asleep until there are a few. */
enum { RSX_QUEUE_AWAKE, RSX_QUEUE_NAP, RSX_QUEUE_REST };

/* Whether a consumer that is past `tail` should be woken now that there are entries up to `head`. A wake is a system
 * call here and a switch of threads there. With no CPU free to look for work all the time, a consumer goes to sleep
 * after nearly every draw, and was woken for the next one. */
static int rsx_queue_should_wake(_Atomic u32* asleep, u32 head, _Atomic u32* tail)
{
    const u32 sleep = atomic_load_explicit(asleep, memory_order_relaxed);
    if (sleep == RSX_QUEUE_AWAKE) return 0;
    if (sleep == RSX_QUEUE_REST || g_rsx_queue_wake_each) return 1;
    const u32 past = atomic_load_explicit(tail, memory_order_relaxed);
    if (head - past >= RSX_QUEUE_WAKE_AT) return 1;
    /* The one that somebody waits for wakes it when it is there, not each one before it: those would be a wake each,
     * for a consumer that is quicker than the one before it. */
    const u32 urgent = atomic_load_explicit(&s_queue.urgent, memory_order_relaxed);
    return (s32)(urgent - past) > 0 && (g_rsx_queue_urgent_each || (s32)(head - urgent) >= 0);
}

/* Returns once there is an entry `at`. */
static void rsx_queue_wait_entry(rsx_queue_waiter* w, u32 at)
{
    u32 naps = 0;   /* in a row that nobody ended */
    while (atomic_load_explicit(w->head, memory_order_acquire) == at) {
        const u32 spins = rsx_queue_spins();
        if (++w->idle < spins) { _mm_pause(); continue; }
        const u32 sleep = naps >= RSX_QUEUE_NAPS && !g_rsx_queue_wake_each ? RSX_QUEUE_REST : RSX_QUEUE_NAP;
        atomic_store(w->asleep, sleep);
        int timed_out = 0;
        if (atomic_load(w->head) == at) {
            const struct timespec limit = { 0, sleep == RSX_QUEUE_REST ? RSX_QUEUE_REST_NS : RSX_QUEUE_SLEEP_NS };
            timed_out = syscall(SYS_futex, w->asleep, FUTEX_WAIT | FUTEX_PRIVATE_FLAG, sleep, &limit, NULL, 0) != 0 &&
                        errno == ETIMEDOUT;
        }
        atomic_store(w->asleep, RSX_QUEUE_AWAKE);
        naps = timed_out ? naps + 1u : 0u;
        w->idle = timed_out && spins ? spins - 1u : 0;   /* nobody called: one look, and back to sleep */
    }
    w->idle = 0;
}

/* After a piece of work: go where the RSX thread went. */
static void rsx_queue_follow(rsx_queue_waiter* w)
{
    const int cpu = atomic_load_explicit(&s_queue.cpu, memory_order_relaxed);
    if (cpu == w->near || !w->may_move) return;
    w->near = cpu;
    if (cpu >= 0) rsx_queue_stay_near(cpu, w->allowed);
}

static void rsx_queue_wake(_Atomic u32* asleep)
{
    atomic_store(asleep, 0u);
    rsx_queue_futex(asleep, FUTEX_WAKE, 1u);
}

/* Somebody waits for the entries before `entry`: neither consumer is to be left asleep before it is past them. */
static void rsx_queue_hurry(u32 entry)
{
    if ((s32)(entry - atomic_load_explicit(&s_queue.urgent, memory_order_relaxed)) > 0)
        atomic_store_explicit(&s_queue.urgent, entry, memory_order_relaxed);
}

/* A consumer is past `at` entries: the RSX thread may sleep until it is. */
static void rsx_queue_tell_producer(u32 at)
{
    if (atomic_load_explicit(&s_queue.producer_asleep, memory_order_relaxed) &&
        (s32)(at - atomic_load_explicit(&s_queue.producer_entry, memory_order_relaxed)) >= 0)
        rsx_queue_wake(&s_queue.producer_asleep);
}

/* the first consumer */
static void* rsx_queue_main(void* unused)
{
    (void)unused;
    t_rsx_queue = RSX_QUEUE_FIRST;
    prctl(PR_SET_NAME, "rsx vertices");
    rsx_queue_waiter waiter;
    rsx_queue_waiter_init(&waiter, &s_queue.posted, &s_queue.asleep);
    for (u32 at = 0;;) {
        rsx_queue_wait_entry(&waiter, at);
        const rsx_queue_entry e = s_queue.entries[at & (RSX_QUEUE_ENTRIES - 1u)];
        if (!e.write) {
            s_queue.running = at;
            s_queue.slots[e.a].fill = NULL;
            s_queue.slots[e.a].fn(s_queue.slots[e.a].work);
            /* Vertices went to write-combined memory: out of this core's buffers with them,
             * before another core tells the GPU to read them. */
            _mm_sfence();
            rsx_queue_follow(&waiter);
        }
        atomic_store_explicit(&s_queue.begun, ++at, memory_order_release);
        /* as in rsx_queue_post_one: a wake that is missed costs RSX_QUEUE_REST_NS at most. None is, for what
         * somebody waits for: with the fence, either the other thread sees the entry or this one that it sleeps. */
        if (e.write || (s32)(atomic_load_explicit(&s_queue.urgent, memory_order_relaxed) - at) >= 0)
            atomic_thread_fence(memory_order_seq_cst);
        if (rsx_queue_should_wake(&s_queue.fill_asleep, at, &s_queue.done)) rsx_queue_wake(&s_queue.fill_asleep);
        rsx_queue_tell_producer(at);
    }
    return NULL;
}

/* the second consumer */
static void* rsx_queue_fill_main(void* unused)
{
    (void)unused;
    t_rsx_queue = RSX_QUEUE_FILL;
    prctl(PR_SET_NAME, "rsx fill");
    rsx_queue_waiter waiter;
    rsx_queue_waiter_init(&waiter, &s_queue.begun, &s_queue.fill_asleep);
    for (u32 at = 0;;) {
        rsx_queue_wait_entry(&waiter, at);
        const rsx_queue_entry e = s_queue.entries[at & (RSX_QUEUE_ENTRIES - 1u)];
        if (e.write) {
            e.write(e.a, e.b);
        } else if (s_queue.slots[e.a].fill) {
            s_queue.slots[e.a].fill(s_queue.slots[e.a].work);
            _mm_sfence();   /* as above */
            rsx_queue_follow(&waiter);
        }
        atomic_store_explicit(&s_queue.done, ++at, memory_order_release);
        rsx_queue_tell_producer(at);
    }
    return NULL;
}

/* For a piece of work under way on the first thread: the second one runs fill(work) on the same slot, in
 * turn with everything before and after. 0: it does not, and the caller does it itself. */
static int rsx_queue_fill(rsx_queue_fn fill)
{
    if (t_rsx_queue != RSX_QUEUE_FIRST || g_rsx_queue_fill_off) return 0;
    s_queue.slots[s_queue.entries[s_queue.running & (RSX_QUEUE_ENTRIES - 1u)].a].fill = fill;
    return 1;
}

/* 1 when the threads run. The first call starts them. They live as long as the process. */
static int rsx_queue_start(void)
{
    if (!s_queue.started) {
        const char* e = getenv("PS3RECOMP_ENG_DRAW_HELPER_STATS");
        s_queue.stats_on = e && *e == '1';
        e = getenv("PS3RECOMP_ENG_DRAW_HELPER_SPINS");
        if (e && *e) s_queue_spins = (u32)strtoul(e, NULL, 10);
        e = getenv("PS3RECOMP_ENG_DRAW_HELPER_WAIT_SPINS");
        if (e && *e) s_queue_wait_spins = (u32)strtoul(e, NULL, 10);
        s_queue.cpu = -1;
        for (u32 i = 0; i < RSX_QUEUE_SLOTS; i++) s_queue.free_slots[i] = RSX_QUEUE_SLOTS - 1u - i;
        s_queue.n_free = RSX_QUEUE_SLOTS;
        s_queue.taken = RSX_QUEUE_SLOTS;
        pthread_t thread;
        /* The second one first: alone it does no harm, and the first one alone would never be done. */
        s_queue.started = pthread_create(&thread, NULL, rsx_queue_fill_main, NULL) ? -1 : 1;
        if (s_queue.started > 0) {
            pthread_detach(thread);
            s_queue.started = pthread_create(&thread, NULL, rsx_queue_main, NULL) ? -1 : 1;
        }
        if (s_queue.started > 0) pthread_detach(thread);
        fprintf(stderr, "[rsx engine] draw helper %s\n", s_queue.started > 0 ? "on" : "could not start");
    }
    return s_queue.started > 0;
}

/* The RSX thread sleeps until `count` says every entry before `entry`, but not for longer than RSX_QUEUE_SLEEP_NS: the
 * consumer may just miss that it does. rsx_queue_tell_producer looks at the entry only, not at which of the two counts
 * is meant: `begun` gets there first, and then it wakes once for nothing. */
static void rsx_queue_sleep_until(_Atomic u32* count, u32 entry)
{
    atomic_store_explicit(&s_queue.producer_entry, entry, memory_order_relaxed);
    atomic_store(&s_queue.producer_asleep, 1u);
    if ((s32)(atomic_load(count) - entry) < 0) {
        const struct timespec limit = { 0, RSX_QUEUE_SLEEP_NS };
        syscall(SYS_futex, &s_queue.producer_asleep, FUTEX_WAIT | FUTEX_PRIVATE_FLAG, 1u, &limit, NULL, 0);
        s_queue.stat_sleeps++;
    }
    atomic_store(&s_queue.producer_asleep, 0u);
}

/* Wait until `count`, begun or done, says every entry before `entry`. Returns what it says then. */
static u32 rsx_queue_wait_count(_Atomic u32* count, u32 entry)
{
    u32 pauses = 0, seen;
    const u32 spins = g_rsx_queue_wake_each || g_rsx_queue_wait_spins_off ? RSX_QUEUE_WAIT_SPINS : s_queue_wait_spins;
    if (!t_rsx_queue) rsx_queue_hurry(entry);
    atomic_thread_fence(memory_order_seq_cst);
    if (atomic_load_explicit(&s_queue.asleep, memory_order_relaxed)) rsx_queue_wake(&s_queue.asleep);
    if (atomic_load_explicit(&s_queue.fill_asleep, memory_order_relaxed)) rsx_queue_wake(&s_queue.fill_asleep);
    while ((s32)((seen = atomic_load_explicit(count, memory_order_acquire)) - entry) < 0) {
        _mm_pause();
        if (++pauses <= spins) continue;
        if (t_rsx_queue || g_rsx_queue_wake_each) sched_yield();
        else rsx_queue_sleep_until(count, entry);
    }
    if (!t_rsx_queue) s_queue.stat_pauses += pauses;
    return seen;
}

/* On the RSX thread: wait until every entry before `entry` has been carried out. */
static void rsx_queue_wait_past(u32 entry)
{
    s_queue.seen_done = rsx_queue_wait_count(&s_queue.done, entry);
}

/* The slots of the work that is done, as far as seen_done says, are free again. */
static void rsx_queue_reclaim(void)
{
    for (; s_queue.reclaimed != s_queue.seen_done; s_queue.reclaimed++) {
        const rsx_queue_entry* e = &s_queue.entries[s_queue.reclaimed & (RSX_QUEUE_ENTRIES - 1u)];
        if (!e->write) s_queue.free_slots[s_queue.n_free++] = e->a;
    }
}

/* An ordinary store hands the entry over. A locked one (a store and a full fence) waited here for the
 * cache line, which the other thread looks at all the time: 3% of the RSX thread. Without the fence
 * the thread can fall asleep just as the entry comes and be missed. That is rare, one of the next entries
 * wakes it, a wait for it does too, and it looks by itself after RSX_QUEUE_REST_NS at most. */
static void rsx_queue_post_one(rsx_queue_write_fn write, u32 a, u32 b)
{
    if (s_queue.next - s_queue.reclaimed >= RSX_QUEUE_ENTRIES) {
        if (s_queue.next - s_queue.seen_done >= RSX_QUEUE_ENTRIES)
            rsx_queue_wait_past(s_queue.next - RSX_QUEUE_ENTRIES + 1u);
        rsx_queue_reclaim();
    }
    rsx_queue_entry* e = &s_queue.entries[s_queue.next & (RSX_QUEUE_ENTRIES - 1u)];
    e->write = write;
    e->a = a;
    e->b = b;
    atomic_store_explicit(&s_queue.posted, ++s_queue.next, memory_order_release);
    if (rsx_queue_should_wake(&s_queue.asleep, s_queue.next, &s_queue.begun)) {
        rsx_queue_wake(&s_queue.asleep);
        s_queue.stat_wakes++;
    }
}

/* The write held back goes first: it belongs before whatever comes now. */
static void rsx_queue_post_entry(rsx_queue_write_fn write, u32 a, u32 b)
{
    if (s_queue.latest.write) {
        const rsx_queue_entry held = s_queue.latest;
        s_queue.latest.write = NULL;
        rsx_queue_post_one(held.write, held.a, held.b);
    }
    rsx_queue_post_one(write, a, b);
}

/* Room for the next piece of work, RSX_QUEUE_WORK_BYTES of it. rsx_queue_post hands it over;
 * until then it may be filled, or left. */
static void* rsx_queue_slot(void)
{
    if (s_queue.taken < RSX_QUEUE_SLOTS) return s_queue.slots[s_queue.taken].work;
    const u32 limit = g_rsx_queue_limit ? g_rsx_queue_limit : RSX_QUEUE_SLOTS;
    if (s_queue.n_free + limit <= RSX_QUEUE_SLOTS || s_queue.stat_work % RSX_QUEUE_LOOK_EVERY == 0) {
        s_queue.seen_done = atomic_load_explicit(&s_queue.done, memory_order_acquire);
        rsx_queue_reclaim();
        if (s_queue.n_free + limit <= RSX_QUEUE_SLOTS) s_queue.stat_full++;
        while (s_queue.n_free + limit <= RSX_QUEUE_SLOTS) {
            rsx_queue_wait_past(s_queue.reclaimed + 1u);
            rsx_queue_reclaim();
        }
    }
    s_queue.taken = s_queue.free_slots[--s_queue.n_free];
    return s_queue.slots[s_queue.taken].work;
}

static void rsx_queue_post(rsx_queue_fn fn)
{
    const u32 slot = s_queue.taken;
    s_queue.taken = RSX_QUEUE_SLOTS;
    s_queue.slots[slot].fn = fn;
    __atomic_store_n(&g_rsx_draw_count, g_rsx_draw_count + 1u, __ATOMIC_RELAXED);
    if ((s_queue.stat_work & (RSX_QUEUE_CPU_EVERY - 1u)) == 0) {
        unsigned cpu = 0;
        if (syscall(SYS_getcpu, &cpu, NULL, NULL) == 0)
            atomic_store_explicit(&s_queue.cpu, (int)cpu, memory_order_relaxed);
    }
    rsx_queue_post_entry(NULL, slot, 0);
    if (++s_queue.stat_work >= 500000u) {
        if (s_queue.stats_on)
            fprintf(stderr, "[rsx engine] draw helper: %u draws, %u guest writes in turn, %u of %u drains waited, "
                            "%u times full, %llu pauses, %u wakes, %u sleeps\n",
                    s_queue.stat_work, s_queue.stat_writes, s_queue.stat_drain_waits, s_queue.stat_drains,
                    s_queue.stat_full, s_queue.stat_pauses, s_queue.stat_wakes, s_queue.stat_sleeps);
        s_queue.stat_wakes = s_queue.stat_sleeps = 0;
        s_queue.stat_work = s_queue.stat_writes = s_queue.stat_drains = s_queue.stat_drain_waits = s_queue.stat_full = 0;
        s_queue.stat_pauses = 0;
    }
}

/* Whether anything handed over is not carried out yet. */
static int rsx_queue_busy(void)
{
    if (s_queue.seen_done == s_queue.next) return 0;
    s_queue.seen_done = atomic_load_explicit(&s_queue.done, memory_order_acquire);
    return s_queue.seen_done != s_queue.next;
}

/* write(ea, value) once everything handed over so far is done. 0: all of it is, and the caller
 * does it itself. */
static int rsx_queue_write(rsx_queue_write_fn write, u32 ea, u32 value)
{
    if (!rsx_queue_busy()) {
        if (s_queue.latest.write) {
            s_queue.latest.write(s_queue.latest.a, s_queue.latest.b);
            s_queue.latest.write = NULL;
        }
        return 0;
    }
    /* The guest may be waiting for this one. Mostly it is not: Midnight Club LA has a label written after every second
     * draw and looks at it when its ring is full. With all of those urgent, the second thread was woken 40000 times
     * a second; a nap is over soon enough for the one that is waited for. */
    const int urgent = g_rsx_queue_labels_urgent || g_rsx_queue_wake_each;
    if (urgent) rsx_queue_hurry(s_queue.next + 1u + (s_queue.latest.write != NULL));
    rsx_queue_post_entry(write, ea, value);
    atomic_thread_fence(memory_order_seq_cst);   /* as in rsx_queue_main: from a long sleep it is woken for certain */
    const u32 sleep = atomic_load_explicit(&s_queue.asleep, memory_order_relaxed);
    if (sleep == RSX_QUEUE_REST || (urgent && sleep)) rsx_queue_wake(&s_queue.asleep);
    s_queue.stat_writes++;
    return 1;
}

/* The same for a word of which only the newest value matters, always the same word: it is held
 * back until something else is handed over, and a newer value takes its place. The RSX passes
 * several JUMPs for every draw, and each one moves GET. The caller's next rsx_queue_write or
 * rsx_queue_drain must not be long in coming. */
static int rsx_queue_write_latest(rsx_queue_write_fn write, u32 ea, u32 value)
{
    if (!rsx_queue_busy()) {
        s_queue.latest.write = NULL;   /* older than what the caller writes now */
        return 0;
    }
    s_queue.latest.write = write;
    s_queue.latest.a = ea;
    s_queue.latest.b = value;
    return 1;
}

/* The piece of work just handed over is one that others must be able to wait for. */
static void rsx_queue_mark(void) { s_queue.mark = s_queue.next; }

/* Every marked piece of work is done when this returns, but for what it left to rsx_queue_fill; what
 * came after the last one may not be. Returns whether it had to wait for that. */
static int rsx_queue_finish_marked(void)
{
    if ((s32)(s_queue.seen_begun - s_queue.mark) >= 0) return 0;
    s_queue.seen_begun = atomic_load_explicit(&s_queue.begun, memory_order_acquire);
    if ((s32)(s_queue.seen_begun - s_queue.mark) >= 0) return 0;
    s_queue.seen_begun = rsx_queue_wait_count(&s_queue.begun, s_queue.mark);
    return 1;
}

/* Everything handed over is done when this returns. On the queue's first thread, in the middle of
 * a piece of work, everything before that piece is. */
static void rsx_queue_drain(void)
{
    if (t_rsx_queue == RSX_QUEUE_FIRST && (s32)(atomic_load_explicit(&s_queue.done, memory_order_acquire) - s_queue.running) < 0)
        rsx_queue_wait_count(&s_queue.done, s_queue.running);
    if (t_rsx_queue) return;
    s_queue.stat_drains++;
    if (s_queue.latest.write) {
        const rsx_queue_entry held = s_queue.latest;
        s_queue.latest.write = NULL;
        rsx_queue_post_one(held.write, held.a, held.b);
    }
    if (!rsx_queue_busy()) return;
    s_queue.stat_drain_waits++;
    rsx_queue_wait_past(s_queue.next);
}

#else
static u64   s_queue_slot[RSX_QUEUE_WORK_BYTES / 8u];
static int   rsx_queue_start(void) { return 0; }
static void* rsx_queue_slot(void) { return s_queue_slot; }
static void  rsx_queue_post(rsx_queue_fn fn) { fn(s_queue_slot); }
static int   rsx_queue_fill(rsx_queue_fn fill) { (void)fill; return 0; }
static int   rsx_queue_write(rsx_queue_write_fn write, u32 ea, u32 value)
{
    (void)write; (void)ea; (void)value;
    return 0;
}
static int   rsx_queue_write_latest(rsx_queue_write_fn write, u32 ea, u32 value)
{
    return rsx_queue_write(write, ea, value);
}
static void  rsx_queue_mark(void) { }
static int   rsx_queue_finish_marked(void) { return 0; }
static void  rsx_queue_drain(void) { }
#endif

#endif /* RSX_DRAW_QUEUE_H */
