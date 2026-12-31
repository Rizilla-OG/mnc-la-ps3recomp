/* mnc: a record of the jobs that a title's task manager runs on its job chains, and a way out when one of them is lost.
 * Part of cellSpurs.c, which includes it once; it uses that file's chains and its jc_run_one_job.
 *
 * Why. Midnight Club LA's task manager (rage::sysTaskManager) queues jobs on its chains and waits for each one's end
 * word, eight bytes in the job's description that the job itself writes last. On a Steam Deck the main thread was seen
 * waiting for such a word for good, with every chain at its END and every lane asleep. The console's own way to notice
 * that would be a debugger. This is ours: for each of these jobs it is kept when it ran, on which thread, how it
 * stopped and whether its end word was there. When a wait has gone on for too long, spurs_task_rescue tells what is
 * known about the job, and has it run if nothing else will.
 *
 * Cost: two looks at the clock and a line of memory for a job of about 50 us or more. Only jobs whose description lies
 * in the range given to spurs_task_watch are kept. */
#ifndef SPURS_TASK_RECORD_H
#define SPURS_TASK_RECORD_H

#define SPURS_TASK_RECORDS 4096   /* a power of two; about two seconds of a race */

typedef struct {
    u32 job_ea;               /* the job's description, 0 = never used */
    u32 program;              /* its program's address */
    int thread;               /* host thread id */
    u32 stop, pc;             /* how the SPU program stopped, and where */
    int no_end_word;          /* its end word was still 0 then */
    long long start_ns;
    volatile long long end_ns;   /* 0 = still at work */
} spurs_task_run;

static spurs_task_run s_task_runs[SPURS_TASK_RECORDS];
static volatile unsigned s_task_runs_made;   /* atomic; the next one goes to this place */
static volatile u32 s_task_first, s_task_end;   /* where the descriptions lie; end 0 = nothing is watched */
static u32 s_task_end_word;                  /* offset of the end word in a description */

static s32 jc_start(u64 jc_ea, const char* who);
void spurs_job_set_spu_num(uint32_t n);
/* spurs_job.c: how the last job of this thread stopped */
extern SPURS_JOB_TLS uint32_t g_spurs_job_exit_stop, g_spurs_job_exit_pc;
extern SPURS_JOB_TLS uint32_t g_spurs_job_exit_dma[3];   /* its last transfer: main memory's address, the local store's, bytes */
extern SPURS_JOB_TLS uint64_t g_spurs_job_exit_dma_data;   /* the first eight bytes of that, as they lie in memory */

/* Descriptions from first to end belong to a task manager; each has its end word at the offset end_word. */
void spurs_task_watch(u32 first, u32 end, u32 end_word)
{
    s_task_first = first;
    s_task_end_word = end_word;
    __atomic_store_n(&s_task_end, end, __ATOMIC_RELEASE);
}

static int spurs_task_is_watched(u32 job_ea)
{
    return job_ea < __atomic_load_n(&s_task_end, __ATOMIC_ACQUIRE) && job_ea >= s_task_first;
}

/* A job is about to run. NULL for one that is not watched. */
static spurs_task_run* spurs_task_begin(u32 job_ea)
{
    if (!spurs_task_is_watched(job_ea)) return NULL;
    spurs_task_run* const run = &s_task_runs[__atomic_fetch_add(&s_task_runs_made, 1u, __ATOMIC_RELAXED) & (SPURS_TASK_RECORDS - 1)];
    /* At work from here on, before the record says whose it is: a rescue may look at it at the same time. */
    __atomic_store_n(&run->end_ns, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&run->job_ea, job_ea, __ATOMIC_RELEASE);
    run->program = vm_read32(job_ea + 4u);   /* CellSpursJobHeader.eaBinary, its low word */
    run->thread = (int)syscall(SYS_gettid);
    run->start_ns = jc_stats_now_ns();
    g_spurs_job_exit_stop = g_spurs_job_exit_pc = 0;
    return run;
}

static void spurs_task_ended(spurs_task_run* run)
{
    if (!run) return;
    run->stop = g_spurs_job_exit_stop;
    run->pc = g_spurs_job_exit_pc;
    /* Whoever waits can have given the description back by now, but the manager uses it again only after all
     * others, so the word is not cleared this soon. */
    run->no_end_word = vm_read64(run->job_ea + s_task_end_word) == 0;
    __atomic_store_n(&run->end_ns, jc_stats_now_ns(), __ATOMIC_RELEASE);
    static volatile long s_said;
    if (run->no_end_word && _InterlockedExchangeAdd(&s_said, 1) < 32)
        fprintf(stderr, "[lost task] job 0x%08X of program 0x%08X ended without its end word: ran %lld us, stop 0x%X at 0x%05X, "
                        "last transfer %u bytes, main memory 0x%08X, local store 0x%05X, there now %016llX\n",
                run->job_ea, run->program, (run->end_ns - run->start_ns) / 1000, run->stop, run->pc, g_spurs_job_exit_dma[2],
                g_spurs_job_exit_dma[0], g_spurs_job_exit_dma[1], (unsigned long long)__builtin_bswap64(g_spurs_job_exit_dma_data));
}

/* jc_run_one_job, with a record of it. */
static void spurs_task_run_job(u32 job_ea, int idx, u32 size_desc)
{
    /* SPURS_TASK_LOSE=<program address, hex>:<n> (test): every n-th job of that program is not run and not on record,
     * as if its command had been lost. */
    static u32 s_lose_program;
    static int s_lose_every = -1;
    static volatile long s_lose_seen;
    if (s_lose_every < 0) {
        const char* e = getenv("SPURS_TASK_LOSE");
        unsigned program = 0;
        int every = 0;
        if (e && sscanf(e, "%x:%d", &program, &every) != 2) every = 0;
        s_lose_program = program;
        s_lose_every = every > 0 ? every : 0;
    }
    if (s_lose_every && spurs_task_is_watched(job_ea) && vm_read32(job_ea + 4u) == s_lose_program &&
        (_InterlockedExchangeAdd(&s_lose_seen, 1) + 1) % s_lose_every == 0) {
        fprintf(stderr, "[lost task] job 0x%08X lost on purpose (SPURS_TASK_LOSE)\n", job_ea);
        return;
    }
    spurs_task_run* const run = spurs_task_begin(job_ea);
    jc_run_one_job(job_ea, idx, size_desc);
    spurs_task_ended(run);
}

/* The last run of a job with its description here, or NULL. */
static const spurs_task_run* spurs_task_last_run(u32 job_ea)
{
    const unsigned made = __atomic_load_n(&s_task_runs_made, __ATOMIC_ACQUIRE);
    for (unsigned back = 1; back <= SPURS_TASK_RECORDS && back <= made; back++) {
        const spurs_task_run* const run = &s_task_runs[(made - back) & (SPURS_TASK_RECORDS - 1)];
        if (__atomic_load_n(&run->job_ea, __ATOMIC_ACQUIRE) == job_ea) return run;
    }
    return NULL;
}

/* Follows a chain's commands from where it stands to its END, as jc_walk does: is the job among them? A chain on its
 * first walk has no place noted yet; then nobody can tell, and the answer is yes. */
static int spurs_task_is_queued(int slot, u32 job_ea)
{
    u32 pc = s_jobchains[slot].pc, ret_pc = s_jobchains[slot].ret_pc;
    if (!pc) return __atomic_load_n(&s_jobchains[slot].running, __ATOMIC_ACQUIRE) != 0;
    for (int i = 0; pc && i < 2048; i++) {
        const u64 cmd = vm_read64(pc);
        const u32 op = (u32)(cmd & 7);
        if (cmd != 0 && op == 0 && (u32)cmd == job_ea) return 1;
        if (op == 7 && ((u32)(cmd & 127) == (7 | (15 << 3)))) return 0;
        if (op == 7 && (u32)(cmd & 127) == (7 | (14 << 3))) {   /* RET */
            pc = ret_pc;
            ret_pc = 0;
            continue;
        }
        if (op == 4) ret_pc = pc + 8;   /* CALL */
        pc = op == 1 || op == 3 || op == 4 ? (u32)(cmd & ~7ull) : pc + 8;   /* RESET_PC, NEXT and CALL jump */
    }
    return 0;
}

/* Everything known about a job and the chains, for a person to read. */
static void spurs_task_tell(u32 job_ea, const spurs_task_run* last)
{
    const long long now_ns = jc_stats_now_ns();
    fprintf(stderr, "[lost task] job 0x%08X, description:", job_ea);
    for (u32 at = 0; at < 0x100u; at += 4) fprintf(stderr, "%s %08X", at % 32 ? "" : "\n[lost task]  ", vm_read32(job_ea + at));
    fprintf(stderr, "\n");
    if (last)
        fprintf(stderr, "[lost task] last run of that description: program 0x%08X thread %d began %lld us ago, %s, end word %s, stop 0x%X at 0x%05X\n",
                last->program, last->thread, (now_ns - last->start_ns) / 1000, last->end_ns ? "ended" : "not ended",
                last->no_end_word ? "missing" : "there", last->stop, last->pc);
    else
        fprintf(stderr, "[lost task] no run of that description is on record\n");
    for (int slot = 0; slot < MAX_JOBCHAINS; slot++) {
        if (!s_jobchains[slot].jc_ea) continue;
        const u32 pc = s_jobchains[slot].pc;
        fprintf(stderr, "[lost task] chain 0x%08X: running %ld kicked %ld halted %d pc 0x%08X, commands around it:", s_jobchains[slot].jc_ea,
                s_jobchains[slot].running, s_jobchains[slot].kicked, s_jobchains[slot].halted, pc);
        for (int i = -24; pc && i <= 2; i++) {
            const u32 word = (u32)vm_read64(pc + (u32)(i * 8));
            fprintf(stderr, "%s%s%08X", i ? " " : " >", word == job_ea ? "*" : "", word);
        }
        fprintf(stderr, "\n");
    }
    const unsigned made = __atomic_load_n(&s_task_runs_made, __ATOMIC_ACQUIRE);
    int told = 0;
    for (unsigned back = 1; told < 60 && back <= SPURS_TASK_RECORDS && back <= made; back++) {
        const spurs_task_run* const run = &s_task_runs[(made - back) & (SPURS_TASK_RECORDS - 1)];
        if (run->program != vm_read32(job_ea + 4u)) continue;   /* the same program's runs */
        fprintf(stderr, "[lost task]   run %u: job 0x%08X thread %d began %lld us ago, ran %lld us, end word %s, stop 0x%X at 0x%05X\n", made - back,
                run->job_ea, run->thread, (now_ns - run->start_ns) / 1000, run->end_ns ? (run->end_ns - run->start_ns) / 1000 : -1,
                run->no_end_word ? "missing" : "there", run->stop, run->pc);
        told++;
    }
    fflush(stderr);
}

/* A guest thread has waited for this job's end word for far too long and still does: it calls this again and again.
 * Returns 1 when the word is there now because of what was done here, else 0.
 * mnc: guess, running a job a second time does no harm: it did not get to its end the first time. */
int spurs_task_rescue(u32 job_ea)
{
    if (!spurs_task_is_watched(job_ea) || vm_read64(job_ea + s_task_end_word) != 0) return 0;
    const spurs_task_run* const last = spurs_task_last_run(job_ea);
    if (last && !last->end_ns) return 0;   /* at work */
    if (!last || !last->no_end_word) {
        /* Not begun, as far as the record goes: is it still in a list, or in the hands of a walk? */
        for (int slot = 0; slot < MAX_JOBCHAINS; slot++) {
            if (!s_jobchains[slot].jc_ea || !spurs_task_is_queued(slot, job_ea)) continue;
            /* A walk keeps its place to itself until it stops, so the job can be one it has read: ask again then. */
            if (__atomic_load_n(&s_jobchains[slot].running, __ATOMIC_ACQUIRE)) return 0;
            fprintf(stderr, "[lost task] job 0x%08X is in the list of chain 0x%08X, which does not walk: started\n", job_ea, s_jobchains[slot].jc_ea);
            jc_start(s_jobchains[slot].jc_ea, "LostTask");
            return 0;
        }
        const spurs_task_run* const again = spurs_task_last_run(job_ea);   /* begun and ended while we looked? */
        if (again != last || vm_read64(job_ea + s_task_end_word) != 0) return 0;
    }
    spurs_task_tell(job_ea, last);
    spurs_job_set_spu_num(0);
    spurs_task_run_job(job_ea, 0, 256u);
    const int ended = vm_read64(job_ea + s_task_end_word) != 0;
    fprintf(stderr, "[lost task] run again: end word %s\n", ended ? "there, the game goes on" : "still missing: set here");
    if (!ended) vm_write64(job_ea + s_task_end_word, 1);
    fflush(stderr);
    return 1;
}

#endif /* SPURS_TASK_RECORD_H */
