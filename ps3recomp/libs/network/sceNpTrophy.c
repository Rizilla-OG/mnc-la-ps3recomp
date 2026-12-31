/*
 * ps3recomp - sceNpTrophy HLE implementation
 *
 * Trophy management with persistent storage.  Unlocked trophies are saved
 * to a JSON file at gamedata/trophies/{commId}.json.
 *
 * JSON format (hand-written, no external dependency):
 * { "trophies": [ { "id": N, "timestamp": T }, ... ] }
 */

#include "sceNpTrophy.h"
#include "trophy_pack.h"                /* mnc */
#include "../filesystem/cellFs.h"       /* mnc: cellfs_translate_path */
#include "../system/cellSysutil.h"
#include "ps3emu/guest_call.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdint.h>
#include "../../runtime/ppu/ppu_memory.h"   /* vm_base (guest mem) */
#include "ps3emu/endian.h"                   /* ps3_bswap64 -- guest is big-endian */
#include "../guest_struct.h"   /* GUEST_EA, guest_struct_load/store */
/* HLE args arrive as guest effective addresses; translate before deref. */
#define GUEST_PTR(p, T) ((T)((p) ? (void*)(vm_base + (uint32_t)(uintptr_t)(p)) : (void*)0))

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#define mkdir_p(path) _mkdir(path)
#define PATH_SEP '\\'
#else
#include <sys/stat.h>
#include <unistd.h>
#define mkdir_p(path) mkdir(path, 0755)
#define PATH_SEP '/'
#endif

/* ---------------------------------------------------------------------------
 * Internal state
 * -----------------------------------------------------------------------*/

static int s_trophy_initialized = 0;

/* Disk space a trophy set needs before it is installed (typical pack size). */
#define TROPHY_PACK_SIZE ((u64)(1024 * 1024))
static char s_storage_path[512] = "gamedata/trophies";
static int  s_storage_path_set = 0;

/* $PS3_GAMEDATA_ROOT (see cellSaveData.c) moves the default next to the saves;
 * an explicit sceNpTrophySetStoragePath still wins. */
static void trophy_adopt_gamedata_root(void)
{
    static int s_done = 0;
    if (s_done || s_storage_path_set) return;
    s_done = 1;
    const char* env = getenv("PS3_GAMEDATA_ROOT");
    if (env && *env)
        snprintf(s_storage_path, sizeof(s_storage_path), "%s/trophies", env);
}

/* Per-context data */
typedef struct {
    int                      in_use;
    int                      registered;
    SceNpCommunicationId     commId;
    u8                       unlocked[SCE_NP_TROPHY_MAX_NUM_TROPHIES];
    u64                      unlock_time[SCE_NP_TROPHY_MAX_NUM_TROPHIES];
    u32                      total_trophies;
    char                     pack_path[1024];   /* mnc: host path of the set on the disc, "" = none found */
    trophy_pack              pack;              /* mnc: what it says; count 0 = nothing */
} TrophyContext;

typedef struct {
    int in_use;
} TrophyHandle;

/* ID zero is the firmware invalid sentinel; retain all four usable slots. */
static TrophyContext s_contexts[SCE_NP_TROPHY_MAX_CONTEXTS + 1];
static TrophyHandle  s_handles[SCE_NP_TROPHY_MAX_HANDLES + 1];

/* ---------------------------------------------------------------------------
 * Persistent storage helpers
 * -----------------------------------------------------------------------*/

static void trophy_ensure_dir(void)
{
    char tmp[512];
    char* p;

    trophy_adopt_gamedata_root();
    strncpy(tmp, s_storage_path, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = '\0';

    /* Create directories recursively */
    for (p = tmp + 1; *p; p++) {
        if (*p == '/' || *p == '\\') {
            *p = '\0';
            mkdir_p(tmp);
            *p = PATH_SEP;
        }
    }
    mkdir_p(tmp);
}

static void trophy_get_filepath(const SceNpCommunicationId* commId,
                                 char* buf, size_t bufsize)
{
    trophy_adopt_gamedata_root();
    snprintf(buf, bufsize, "%s/%s.json", s_storage_path, commId->data);
}

static void trophy_save(TrophyContext* ctx)
{
    char filepath[1024];
    FILE* fp;
    int first = 1;

    trophy_ensure_dir();
    trophy_get_filepath(&ctx->commId, filepath, sizeof(filepath));

    fp = fopen(filepath, "w");
    if (!fp) {
        printf("[sceNpTrophy] WARNING: Could not save trophies to %s\n",
               filepath);
        return;
    }

    fprintf(fp, "{\n  \"trophies\": [");
    for (u32 i = 0; i < ctx->total_trophies; i++) {
        if (ctx->unlocked[i]) {
            if (!first) fprintf(fp, ",");
            fprintf(fp, "\n    { \"id\": %u, \"timestamp\": %llu }",
                    i, (unsigned long long)ctx->unlock_time[i]);
            first = 0;
        }
    }
    fprintf(fp, "\n  ]\n}\n");
    fclose(fp);
}

static void trophy_load(TrophyContext* ctx)
{
    char filepath[1024];
    FILE* fp;
    char line[256];

    trophy_get_filepath(&ctx->commId, filepath, sizeof(filepath));

    fp = fopen(filepath, "r");
    if (!fp)
        return; /* no saved data, all locked */

    /*
     * Simple JSON parser -- look for "id": N and "timestamp": T patterns.
     * This avoids any external JSON library dependency.
     */
    while (fgets(line, sizeof(line), fp)) {
        const char* id_pos = strstr(line, "\"id\":");
        if (id_pos) {
            u32 tid = 0;
            u64 ts = 0;
            const char* ts_pos;

            if (sscanf(id_pos, "\"id\": %u", &tid) == 1 &&
                tid < SCE_NP_TROPHY_MAX_NUM_TROPHIES) {
                ts_pos = strstr(line, "\"timestamp\":");
                if (ts_pos)
                    sscanf(ts_pos, "\"timestamp\": %llu",
                           (unsigned long long*)&ts);
                ctx->unlocked[tid] = 1;
                ctx->unlock_time[tid] = ts;
            }
        }
    }
    fclose(fp);

    printf("[sceNpTrophy] Loaded trophy data from %s\n", filepath);
}

/* The saved file doubles as the installed trophy set: firmware installs the
 * set on the first sceNpTrophyRegisterContext and it stays installed. */
static int trophy_installed(const TrophyContext* ctx)
{
    char filepath[1024];
    FILE* fp;

    trophy_get_filepath(&ctx->commId, filepath, sizeof(filepath));
    fp = fopen(filepath, "r");
    if (!fp) return 0;
    fclose(fp);
    return 1;
}

static u32 trophy_count_unlocked(TrophyContext* ctx)
{
    u32 count = 0;
    for (u32 i = 0; i < ctx->total_trophies; i++)
        if (ctx->unlocked[i]) count++;
    return count;
}

void (*g_trophy_unlocked_hook)(const SceNpTrophyNotice* notice);   /* mnc */

/* mnc: finds the set on the disc and reads it. The number of trophies is then the set's own. */
static void trophy_find_pack(TrophyContext* ctx)
{
    char guest[96];
    snprintf(guest, sizeof guest, "/dev_bdvd/PS3_GAME/TROPDIR/%.*s_%02u/TROPHY.TRP",
             (int)sizeof ctx->commId.data, ctx->commId.data, ctx->commId.num);
    if (cellfs_translate_path(guest, ctx->pack_path, sizeof ctx->pack_path) != 0 ||
        trophy_pack_load(ctx->pack_path, &ctx->pack) != 0) {
        ctx->pack_path[0] = '\0';
        ctx->pack.count = 0;
        printf("[sceNpTrophy] no trophy set at %s: names and grades are not known\n", guest);
        return;
    }
    ctx->total_trophies = ctx->pack.count;
    printf("[sceNpTrophy] \"%s\": %u trophies\n", ctx->pack.title, ctx->pack.count);
}

/* mnc: how many trophies of a grade the set has, or how many of those are unlocked */
static u32 trophy_count_grade(const TrophyContext* ctx, u8 grade, int unlocked_only)
{
    u32 count = 0;
    for (u32 i = 0; i < ctx->pack.count; i++)
        if (ctx->pack.trophy[i].known && ctx->pack.trophy[i].grade == grade && (!unlocked_only || ctx->unlocked[i])) count++;
    return count;
}

/* mnc: the title's set: that of the first context which has one */
static const TrophyContext* trophy_host_set(void)
{
    for (u32 i = 1; i <= SCE_NP_TROPHY_MAX_CONTEXTS; i++)
        if (s_contexts[i].in_use && s_contexts[i].pack.count) return &s_contexts[i];
    return NULL;
}

u32 sceNpTrophyHostCount(void)
{
    const TrophyContext* const ctx = trophy_host_set();
    return ctx ? ctx->pack.count : 0;
}

int sceNpTrophyHostGet(u32 id, SceNpTrophyNotice* out)
{
    const TrophyContext* const ctx = trophy_host_set();
    if (!ctx || id >= ctx->pack.count || !ctx->pack.trophy[id].known) return -1;
    const trophy_pack_entry* const trophy = &ctx->pack.trophy[id];
    const int unlocked = ctx->unlocked[id] != 0, secret = trophy->hidden && !unlocked;
    *out = (SceNpTrophyNotice){ ctx->pack_path, (s32)id, trophy->grade, secret ? "Hidden trophy" : trophy->name,
                                secret ? "" : trophy->detail };
    return unlocked;
}

/* mnc: tells the port of a trophy */
static void trophy_tell(const TrophyContext* ctx, u32 id)
{
    char number[32];
    const trophy_pack_entry* const known = id < ctx->pack.count && ctx->pack.trophy[id].known ? &ctx->pack.trophy[id] : NULL;
    snprintf(number, sizeof number, "Trophy %u", id);
    const SceNpTrophyNotice notice = { ctx->pack_path, (s32)id, known ? known->grade : SCE_NP_TROPHY_GRADE_UNKNOWN,
                                       known && known->name[0] ? known->name : number, known ? known->detail : "" };
    printf("[sceNpTrophy] trophy %u: %s\n", id, notice.name);
    if (g_trophy_unlocked_hook) g_trophy_unlocked_hook(&notice);
}

/* mnc: marks a trophy as unlocked, saves that and tells the port */
static void trophy_award(TrophyContext* ctx, u32 id)
{
    ctx->unlocked[id] = 1;
    ctx->unlock_time[id] = (u64)time(NULL);
    trophy_save(ctx);
    trophy_tell(ctx, id);
}

/* mnc: PS3RECOMP_TROPHY_TEST=<number> tells the port of that trophy when the title starts, without unlocking it: for
 * looking at a port's notice. */
static void trophy_test(const TrophyContext* ctx)
{
    const char* const number = getenv("PS3RECOMP_TROPHY_TEST");
    if (number && *number) trophy_tell(ctx, (u32)strtoul(number, NULL, 10));
}

/* mnc: the platinum trophy that is due now that `id` is unlocked, -1 = none */
static s32 trophy_platinum_due(const TrophyContext* ctx, u32 id)
{
    if (id >= ctx->pack.count) return -1;
    const s32 platinum = ctx->pack.trophy[id].platinum;
    if (platinum < 0 || (u32)platinum >= ctx->pack.count || ctx->unlocked[platinum]) return -1;
    for (u32 i = 0; i < ctx->pack.count; i++)
        if (ctx->pack.trophy[i].known && ctx->pack.trophy[i].platinum == platinum && !ctx->unlocked[i]) return -1;
    return platinum;
}

/* ---------------------------------------------------------------------------
 * API implementations
 * -----------------------------------------------------------------------*/

void sceNpTrophySetStoragePath(const char* path)
{
    path = GUEST_PTR(path, const char*);
    if (path) {
        strncpy(s_storage_path, path, sizeof(s_storage_path) - 1);
        s_storage_path[sizeof(s_storage_path) - 1] = '\0';
        s_storage_path_set = 1;
    }
}

s32 sceNpTrophyInit(void* poolPtr, u32 poolSize, u32 containerId, u64 options)
{
    (void)poolPtr; (void)poolSize; (void)containerId; (void)options;

    printf("[sceNpTrophy] Init()\n");

    if (s_trophy_initialized)
        return SCE_NP_TROPHY_ERROR_ALREADY_INITIALIZED;

    memset(s_contexts, 0, sizeof(s_contexts));
    memset(s_handles, 0, sizeof(s_handles));
    s_trophy_initialized = 1;
    return CELL_OK;
}

s32 sceNpTrophyTerm(void)
{
    printf("[sceNpTrophy] Term()\n");

    if (!s_trophy_initialized)
        return SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;

    /* Save all registered contexts */
    for (int i = 1; i <= SCE_NP_TROPHY_MAX_CONTEXTS; i++) {
        if (s_contexts[i].in_use && s_contexts[i].registered)
            trophy_save(&s_contexts[i]);
    }

    memset(s_contexts, 0, sizeof(s_contexts));
    memset(s_handles, 0, sizeof(s_handles));
    s_trophy_initialized = 0;
    return CELL_OK;
}

s32 sceNpTrophyCreateContext(SceNpTrophyContext* context,
                             const SceNpCommunicationId* commId,
                             const SceNpCommunicationSignature* commSign,
                             u64 options)
{
    (void)commSign; (void)options;

    if (!s_trophy_initialized)
        return SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;

    if (!context || !commId)
        return SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    const SceNpCommunicationId* commId_h = GUEST_PTR(commId, const SceNpCommunicationId*);

    for (s32 i = 1; i <= SCE_NP_TROPHY_MAX_CONTEXTS; i++) {
        if (!s_contexts[i].in_use) {
            memset(&s_contexts[i], 0, sizeof(TrophyContext));
            s_contexts[i].in_use = 1;
            s_contexts[i].commId = *commId_h;
            s_contexts[i].total_trophies = SCE_NP_TROPHY_MAX_NUM_TROPHIES;
            trophy_find_pack(&s_contexts[i]);   /* mnc */
            trophy_test(&s_contexts[i]);        /* mnc */
            vm_write32(GUEST_EA(context), (u32)i);
            printf("[sceNpTrophy] CreateContext(commId=\"%s\") -> ctx=%d\n",
                   commId_h->data, i);
            return CELL_OK;
        }
    }

    return SCE_NP_TROPHY_ERROR_OUT_OF_MEMORY;
}

s32 sceNpTrophyDestroyContext(SceNpTrophyContext context)
{
    if (!s_trophy_initialized)
        return SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;

    if (context <= 0 || context > SCE_NP_TROPHY_MAX_CONTEXTS ||
        !s_contexts[context].in_use)
        return SCE_NP_TROPHY_ERROR_INVALID_CONTEXT;

    if (s_contexts[context].registered)
        trophy_save(&s_contexts[context]);

    s_contexts[context].in_use = 0;
    printf("[sceNpTrophy] DestroyContext(ctx=%d)\n", context);
    return CELL_OK;
}

s32 sceNpTrophyCreateHandle(SceNpTrophyHandle* handle)
{
    if (!s_trophy_initialized)
        return SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;

    if (!handle)
        return SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;

    for (s32 i = 1; i <= SCE_NP_TROPHY_MAX_HANDLES; i++) {
        if (!s_handles[i].in_use) {
            s_handles[i].in_use = 1;
            vm_write32(GUEST_EA(handle), (u32)i);
            printf("[sceNpTrophy] CreateHandle() -> handle=%d\n", i);
            return CELL_OK;
        }
    }

    return SCE_NP_TROPHY_ERROR_OUT_OF_MEMORY;
}

s32 sceNpTrophyDestroyHandle(SceNpTrophyHandle handle)
{
    if (!s_trophy_initialized)
        return SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;

    if (handle <= 0 || handle > SCE_NP_TROPHY_MAX_HANDLES ||
        !s_handles[handle].in_use)
        return SCE_NP_TROPHY_ERROR_INVALID_HANDLE;

    s_handles[handle].in_use = 0;
    printf("[sceNpTrophy] DestroyHandle(handle=%d)\n", handle);
    return CELL_OK;
}

s32 sceNpTrophyRegisterContext(SceNpTrophyContext context,
                               SceNpTrophyHandle handle,
                               u32 statusCb,
                               u32 arg,
                               u64 options)
{
    (void)options;

    if (!s_trophy_initialized)
        return SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;

    if (context <= 0 || context > SCE_NP_TROPHY_MAX_CONTEXTS ||
        !s_contexts[context].in_use)
        return SCE_NP_TROPHY_ERROR_INVALID_CONTEXT;

    if (handle <= 0 || handle > SCE_NP_TROPHY_MAX_HANDLES ||
        !s_handles[handle].in_use)
        return SCE_NP_TROPHY_ERROR_INVALID_HANDLE;

    if (s_contexts[context].registered)
        return SCE_NP_TROPHY_ERROR_CONTEXT_ALREADY_REG;

    if (!statusCb) return SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    if (!g_ps3_guest_caller) return SCE_NP_TROPHY_ERROR_UNKNOWN;

    /* Load any previously saved trophy data */
    trophy_load(&s_contexts[context]);
    s_contexts[context].registered = 1;
    /* Registration installs the set; record it so the next boot's
     * sceNpTrophyGetRequiredDiskSpace reports nothing left to install. */
    if (!trophy_installed(&s_contexts[context]))
        trophy_save(&s_contexts[context]);

    printf("[sceNpTrophy] RegisterContext(ctx=%d, handle=%d, statusCb=0x%08X, "
           "arg=0x%08X) -> loaded saved data\n", context, handle, statusCb, arg);

    /* Use the runner's OPD bridge, not the optional code/TOC scaffold entry
     * point. Registration status is synchronous; its terminal notification is
     * delivered through sysutil polling, after the HLE storage load completes.
     * Intermediate firmware installation progress is not simulated here. */
    g_ps3_guest_caller(statusCb, (u32)context, SCE_NP_TROPHY_STATUS_INSTALLED,
                       0, 0, arg, 0, 0, 0);
    if (!s_trophy_initialized) return SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;
    if (!s_contexts[context].in_use) return SCE_NP_TROPHY_ERROR_INVALID_CONTEXT;
    if (!s_handles[handle].in_use) return SCE_NP_TROPHY_ERROR_INVALID_HANDLE;
    const u64 completion[8] = {(u32)context, SCE_NP_TROPHY_STATUS_PROCESSING_COMPLETE,
                               0, 0, arg, 0, 0, 0};
    if (cellSysutilQueueGuestCallbackArgs(statusCb, completion) != CELL_OK) {
        s_contexts[context].registered = 0;
        return SCE_NP_TROPHY_ERROR_OUT_OF_MEMORY;
    }

    return CELL_OK;
}

s32 sceNpTrophyGetRequiredDiskSpace(SceNpTrophyContext context,
                                    SceNpTrophyHandle handle,
                                    u64* reqSpace, u64 options)
{
    (void)handle; (void)options;

    if (!s_trophy_initialized)
        return SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;

    if (context <= 0 || context > SCE_NP_TROPHY_MAX_CONTEXTS ||
        !s_contexts[context].in_use)
        return SCE_NP_TROPHY_ERROR_INVALID_CONTEXT;

    if (!reqSpace)
        return SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    reqSpace = GUEST_PTR(reqSpace, u64*);

    /* The guest is big-endian and reads this u64
     * back in BE order, so the value MUST be byte-swapped on write -- otherwise
     * a host-LE 0x100000 is read as 0x0010000000000000 (2^44). LBP feeds this
     * "required disk space" straight into its save-data free-space accounting
     * (sub_379EC0: errB = budget - usedKB - reqSpaceKB); a garbage 2^44 makes
     * errB underflow negative -> cellGame GameData check returns ERROR-B ->
     * boot bails. (Same LE-write class as the cellUserInfo fix.) */
    /* Once the set is installed nothing more is required. Resistance 3 reads
     * a non-zero answer as "trophies not installed" and puts up its install
     * prompt and install pass on every boot. */
    u64 required = trophy_installed(&s_contexts[context]) ? 0 : TROPHY_PACK_SIZE;
    *reqSpace = ps3_bswap64(required); /* big-endian */
    printf("[sceNpTrophy] GetRequiredDiskSpace(ctx=%d) -> %llu bytes\n",
           context, (unsigned long long)required);
    return CELL_OK;
}

s32 sceNpTrophyGetGameInfo(SceNpTrophyContext context,
                           SceNpTrophyHandle handle,
                           SceNpTrophyGameDetails* details,
                           SceNpTrophyGameData* data)
{
    (void)handle;

    if (!s_trophy_initialized)
        return SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;

    if (context <= 0 || context > SCE_NP_TROPHY_MAX_CONTEXTS ||
        !s_contexts[context].in_use)
        return SCE_NP_TROPHY_ERROR_INVALID_CONTEXT;

    if (!s_contexts[context].registered)
        return SCE_NP_TROPHY_ERROR_CONTEXT_NOT_REGISTERED;
    details = GUEST_PTR(details, SceNpTrophyGameDetails*);
    data = GUEST_PTR(data, SceNpTrophyGameData*);

    if (details) {
        memset(details, 0, sizeof(SceNpTrophyGameDetails));
        /* mnc: what the disc says, in the title's byte order. Without a set the number is the 128 that fit
         * into a context, as before, and the grades are 0. */
        const TrophyContext* const ctx = &s_contexts[context];
        details->numTrophies = ps3_bswap32(ctx->total_trophies);
        details->numPlatinum = ps3_bswap32(trophy_count_grade(ctx, SCE_NP_TROPHY_GRADE_PLATINUM, 0));
        details->numGold     = ps3_bswap32(trophy_count_grade(ctx, SCE_NP_TROPHY_GRADE_GOLD, 0));
        details->numSilver   = ps3_bswap32(trophy_count_grade(ctx, SCE_NP_TROPHY_GRADE_SILVER, 0));
        details->numBronze   = ps3_bswap32(trophy_count_grade(ctx, SCE_NP_TROPHY_GRADE_BRONZE, 0));
        snprintf(details->title, sizeof details->title, "%s", ctx->pack.title);
        snprintf(details->description, sizeof details->description, "%s", ctx->pack.detail);
    }

    if (data) {
        memset(data, 0, sizeof(SceNpTrophyGameData));
        const TrophyContext* const ctx = &s_contexts[context];   /* mnc: as above */
        data->unlockedTrophies = ps3_bswap32(trophy_count_unlocked(&s_contexts[context]));
        data->unlockedPlatinum = ps3_bswap32(trophy_count_grade(ctx, SCE_NP_TROPHY_GRADE_PLATINUM, 1));
        data->unlockedGold     = ps3_bswap32(trophy_count_grade(ctx, SCE_NP_TROPHY_GRADE_GOLD, 1));
        data->unlockedSilver   = ps3_bswap32(trophy_count_grade(ctx, SCE_NP_TROPHY_GRADE_SILVER, 1));
        data->unlockedBronze   = ps3_bswap32(trophy_count_grade(ctx, SCE_NP_TROPHY_GRADE_BRONZE, 1));
    }

    printf("[sceNpTrophy] GetGameInfo(ctx=%d)\n", context);
    return CELL_OK;
}

s32 sceNpTrophyGetTrophyInfo(SceNpTrophyContext context,
                             SceNpTrophyHandle handle,
                             SceNpTrophyId trophyId,
                             SceNpTrophyDetails* details,
                             SceNpTrophyData* data)
{
    (void)handle;

    if (!s_trophy_initialized)
        return SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;

    if (context <= 0 || context > SCE_NP_TROPHY_MAX_CONTEXTS ||
        !s_contexts[context].in_use)
        return SCE_NP_TROPHY_ERROR_INVALID_CONTEXT;

    if (!s_contexts[context].registered)
        return SCE_NP_TROPHY_ERROR_CONTEXT_NOT_REGISTERED;

    if (trophyId < 0 || (u32)trophyId >= s_contexts[context].total_trophies)
        return SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    details = GUEST_PTR(details, SceNpTrophyDetails*);
    data = GUEST_PTR(data, SceNpTrophyData*);

    if (details) {
        memset(details, 0, sizeof(SceNpTrophyDetails));
        /* mnc: what the disc says, in the title's byte order */
        const trophy_pack_entry* const known = &s_contexts[context].pack.trophy[trophyId];
        details->trophyId = ps3_bswap32((u32)trophyId);
        details->trophyGrade = ps3_bswap32(known->known ? known->grade : SCE_NP_TROPHY_GRADE_UNKNOWN);
        if (known->name[0]) snprintf(details->name, sizeof details->name, "%s", known->name);
        else snprintf(details->name, sizeof details->name, "Trophy %d", trophyId);
        snprintf(details->description, sizeof details->description, "%s", known->detail);
        details->hidden = known->hidden;
    }

    if (data) {
        memset(data, 0, sizeof(SceNpTrophyData));
        data->trophyId = ps3_bswap32((u32)trophyId);
        data->unlocked = s_contexts[context].unlocked[trophyId];
        data->timestamp = ps3_bswap64(s_contexts[context].unlock_time[trophyId]);
    }

    return CELL_OK;
}

s32 sceNpTrophyUnlockTrophy(SceNpTrophyContext context,
                            SceNpTrophyHandle handle,
                            SceNpTrophyId trophyId,
                            SceNpTrophyId* platinumId)
{
    (void)handle;

    if (!s_trophy_initialized)
        return SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;

    if (context <= 0 || context > SCE_NP_TROPHY_MAX_CONTEXTS ||
        !s_contexts[context].in_use)
        return SCE_NP_TROPHY_ERROR_INVALID_CONTEXT;

    if (!s_contexts[context].registered)
        return SCE_NP_TROPHY_ERROR_CONTEXT_NOT_REGISTERED;

    if (trophyId < 0 || (u32)trophyId >= s_contexts[context].total_trophies)
        return SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;

    if (s_contexts[context].unlocked[trophyId])
        return SCE_NP_TROPHY_ERROR_ALREADY_UNLOCKED;

    trophy_award(&s_contexts[context], (u32)trophyId);   /* mnc */

    /* mnc: the last one that a platinum trophy needs unlocks that too */
    const s32 platinum = trophy_platinum_due(&s_contexts[context], (u32)trophyId);
    if (platinum >= 0) trophy_award(&s_contexts[context], (u32)platinum);
    if (platinumId)
        vm_write32((u32)(uintptr_t)platinumId, (u32)(platinum >= 0 ? platinum : SCE_NP_TROPHY_INVALID_TROPHY_ID));

    return CELL_OK;
}

s32 sceNpTrophyGetTrophyUnlockState(SceNpTrophyContext context,
                                    SceNpTrophyHandle handle,
                                    SceNpTrophyFlagArray* flags,
                                    u32* count)
{
    (void)handle;

    if (!s_trophy_initialized)
        return SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;

    if (context <= 0 || context > SCE_NP_TROPHY_MAX_CONTEXTS ||
        !s_contexts[context].in_use)
        return SCE_NP_TROPHY_ERROR_INVALID_CONTEXT;

    if (!s_contexts[context].registered)
        return SCE_NP_TROPHY_ERROR_CONTEXT_NOT_REGISTERED;

    if (!flags || !count)
        return SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;

    u32 flags_ea = (u32)(uintptr_t)flags;
    for (u32 o = 0; o < sizeof(SceNpTrophyFlagArray); o += 4)
        vm_write32(flags_ea + o, 0);

    for (u32 i = 0; i < s_contexts[context].total_trophies; i++) {
        if (s_contexts[context].unlocked[i])
            {
            u32 word_ea = flags_ea + (i / 32) * 4;
            vm_write32(word_ea, vm_read32(word_ea) | (1u << (i % 32)));
        }
    }

    vm_write32((u32)(uintptr_t)count, (u32)s_contexts[context].total_trophies);
    return CELL_OK;
}

s32 sceNpTrophyGetGameProgress(SceNpTrophyContext context,
                               SceNpTrophyHandle handle,
                               s32* percentage)
{
    (void)handle;

    if (!s_trophy_initialized)
        return SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;

    if (context <= 0 || context > SCE_NP_TROPHY_MAX_CONTEXTS ||
        !s_contexts[context].in_use)
        return SCE_NP_TROPHY_ERROR_INVALID_CONTEXT;

    if (!s_contexts[context].registered)
        return SCE_NP_TROPHY_ERROR_CONTEXT_NOT_REGISTERED;

    if (!percentage)
        return SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;

    u32 total = s_contexts[context].total_trophies;
    u32 unlocked = trophy_count_unlocked(&s_contexts[context]);

    s32 pct = total > 0 ? (s32)((unlocked * 100) / total) : 0;
    vm_write32(GUEST_EA(percentage), (u32)pct);

    printf("[sceNpTrophy] GetGameProgress(ctx=%d) -> %d%%\n",
           context, pct);
    return CELL_OK;
}
