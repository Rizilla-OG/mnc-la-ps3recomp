/*
 * ps3recomp - sceNpBasic HLE implementation
 *
 * Offline stub: reports empty friends/block lists, accepts presence
 * updates silently, returns NOT_CONNECTED for messaging. Sufficient
 * for games that check NP Basic but don't require live PSN.
 *
 * mnc: with a port that has friends (np_friends.h) the event handler, the
 * events, presence, messages and sceNpBasicAddFriend are real.
 */

#include "sceNpBasic.h"
#include "np_friends.h"
#include <stdio.h>
#include <string.h>
#include "../../runtime/ppu/ppu_memory.h"   /* vm_write*: guest EA -> host, byte-swapped */

/* ---------------------------------------------------------------------------
 * Internal state
 * -----------------------------------------------------------------------*/

static int s_initialized = 0;
static u8 s_own_presence[SCE_NP_BASIC_PRESENCE_MAX_SIZE];   /* mnc: as the title sent it */

/* sceNpBasic is usable once sceNpInit has run: in the SDK a title calls
 * sceNpInit and then sceNpBasic*, and many never call sceNpBasicInit. Checking
 * only Basic's own flag answered NOT_INITIALIZED to every presence, message
 * and handler call of such a title. sceNpBasicInit still works for callers
 * that use it. sceNp.h and this file's header cannot share a translation
 * unit, so the accessor is declared here (defined in sceNp.c; the name
 * stays outside the cell/sys/sce prefixes gen_hle_nids.py exports). */
int np_is_initialized(void);
static int basic_ready(void) { return s_initialized || np_is_initialized(); }

/* ---------------------------------------------------------------------------
 * mnc: the events of a port with friends
 *
 * The title's handler is told that there is an event, from cellSysutilCheckCallback as on the console, and fetches it with
 * sceNpBasicGetEvent. Midnight Club: Los Angeles takes the number from the first and the rest from the second, so there
 * has to be exactly one call for each event and the order has to be the same. It also keeps only 64 calls until it gets
 * to fetching. So no more than ANNOUNCED_MAX are announced at a time, and the next one when one was fetched.
 * -----------------------------------------------------------------------*/
#define EVENTS_MAX 512
#define ANNOUNCED_MAX 32

s32 cellSysutilQueueGuestCallbackArgs(u32 opd, const u64 args[8]); /* cellSysutil.c */

typedef struct NpEvent {
    s32  number;
    s32  result;
    char online_id[SCE_NP_ONLINEID_MAX_LENGTH + 1];
    u32  size;
    u8   data[NP_FRIENDS_MESSAGE_MAX];
} NpEvent;

static struct {
    char    lock;
    u32     handler;     /* guest address of the function descriptor, 0 = the title does not listen */
    u32     handler_arg;
    NpEvent events[EVENTS_MAX];
    u32     first;       /* the oldest event ... */
    u32     count;       /* ... how many there are ... */
    u32     announced;   /* ... and how many of these the title has been told of */
} s_events;

static const NpFriendsRequests* s_requests;

static void events_lock(void)   { while (__atomic_test_and_set(&s_events.lock, __ATOMIC_ACQUIRE)) { } }
static void events_unlock(void) { __atomic_clear(&s_events.lock, __ATOMIC_RELEASE); }

static const NpFriendsRequests* friend_requests(void) { return __atomic_load_n(&s_requests, __ATOMIC_ACQUIRE); }

/* Call with the lock held. */
static void events_announce(void)
{
    while (s_events.handler && s_events.announced < s_events.count && s_events.announced < ANNOUNCED_MAX) {
        const NpEvent* event = &s_events.events[(s_events.first + s_events.announced) % EVENTS_MAX];
        const u64 args[8] = { (u32)event->number, (u32)event->result, 0, s_events.handler_arg, 0, 0, 0, 0 };
        if (cellSysutilQueueGuestCallbackArgs(s_events.handler, args) != CELL_OK)
            return; /* no memory. The next event tries again */
        s_events.announced++;
    }
}

/* A new handler knows nobody. What was not announced yet goes; the rest stays, because the title has its number. */
static void events_listen(u32 handler, u32 arg)
{
    events_lock();
    s_events.handler = handler;
    s_events.handler_arg = arg;
    s_events.count = s_events.announced;
    events_unlock();
    const NpFriendsRequests* requests = friend_requests();
    if (handler && requests && requests->start)
        requests->start();
}

int np_friends_post(NpFriendsEvent number, int32_t result, const char* online_id, const void* data, uint32_t size)
{
    if (!online_id || !*online_id || strlen(online_id) > SCE_NP_ONLINEID_MAX_LENGTH || size > NP_FRIENDS_MESSAGE_MAX || (size && !data))
        return 0;
    int posted = 0;
    events_lock();
    if (s_events.handler && s_events.count < EVENTS_MAX) {
        NpEvent* event = &s_events.events[(s_events.first + s_events.count) % EVENTS_MAX];
        memset(event, 0, sizeof(*event));
        event->number = number;
        event->result = result;
        strcpy(event->online_id, online_id);
        event->size = size;
        if (size) memcpy(event->data, data, size);
        s_events.count++;
        events_announce();
        posted = 1;
    }
    events_unlock();
    return posted;
}

void np_friends_set_requests(const NpFriendsRequests* requests)
{
    __atomic_store_n(&s_requests, requests, __ATOMIC_RELEASE);
}

/* The online ID in a SceNpId of the title, which starts with it. 0 = there is none. */
static int read_online_id(const void* np_id, char online_id[SCE_NP_ONLINEID_MAX_LENGTH + 1])
{
    const char* sent = GUEST_PTR(np_id, const char*);
    if (!sent) return 0;
    memcpy(online_id, sent, SCE_NP_ONLINEID_MAX_LENGTH);
    online_id[SCE_NP_ONLINEID_MAX_LENGTH] = 0;
    return online_id[0] != 0;
}

/* ---------------------------------------------------------------------------
 * API implementations
 * -----------------------------------------------------------------------*/

s32 sceNpBasicInit(void* poolMem, u32 poolSize)
{
    (void)poolMem;
    (void)poolSize;
    printf("[sceNpBasic] Init(poolSize=%u)\n", poolSize);

    if (s_initialized)
        return (s32)SCE_NP_BASIC_ERROR_ALREADY_INITIALIZED;

    memset(s_own_presence, 0, sizeof(s_own_presence));
    s_initialized = 1;
    return CELL_OK;
}

s32 sceNpBasicTerm(void)
{
    printf("[sceNpBasic] Term()\n");

    if (!s_initialized)
        return (s32)SCE_NP_BASIC_ERROR_NOT_INITIALIZED;

    s_initialized = 0;
    events_listen(0, 0);
    return CELL_OK;
}

/* The title's main loop drains PSN events with a loop that exits ONLY when
 * sceNpBasicGetEvent returns the specific code 0x8002A66A (SCE_NP_BASIC_ERROR_NO_EVENT)
 * -- verified in the recompiled drain loop func_00063E34 (cmpwi r3, 0x8002A66A ->
 * exit). Returning any OTHER error (e.g. 0x8002AA09) is NOT recognized: the game
 * then reads a STALE/garbage event out-param and loops forever, hanging the boot
 * before NP-init/trophy/GThread. So the exact value matters. Without an event we
 * don't touch the out-params. */
#ifndef SCE_NP_BASIC_ERROR_NO_EVENT
#define SCE_NP_BASIC_ERROR_NO_EVENT 0x8002A66A
#endif
s32 sceNpBasicGetEvent(u32* event, void* from, void* data, u32* size)
{
    /* out-params are GUEST EAs; the game checks the return (0x8002A66A) and
     * exits the drain BEFORE reading them, so we leave them untouched. */
    events_lock();
    if (!s_events.announced) {
        events_unlock();
        return (s32)SCE_NP_BASIC_ERROR_NO_EVENT;
    }
    const NpEvent* next = &s_events.events[s_events.first];
    if (event) vm_write32((u32)(uintptr_t)event, (u32)next->number);
    if (from) {
        /* SceNpUserInfo: the SceNpId (the online ID, 20 bytes, and 16 that sceNp.c leaves 0 as well), the name to show
         * (52 bytes) and the address of a picture (128). */
        u8 user[216] = {0};
        memcpy(user, next->online_id, sizeof(next->online_id));
        memcpy(user + 36, next->online_id, sizeof(next->online_id));
        memcpy(vm_translate((u32)(uintptr_t)from), user, sizeof(user));
    }
    if (size) {
        const u32 room = data ? vm_read32((u32)(uintptr_t)size) : 0;
        const u32 given = next->size < room ? next->size : room;
        if (given) memcpy(vm_translate((u32)(uintptr_t)data), next->data, given);
        vm_write32((u32)(uintptr_t)size, given);
    }
    s_events.first = (s_events.first + 1) % EVENTS_MAX;
    s_events.count--;
    s_events.announced--;
    events_announce();
    events_unlock();
    return CELL_OK;
}

/* mnc: the first parameter is the title's communication ID, not a handler. There is one handler, for everything. */
s32 sceNpBasicRegisterHandler(const void* context, SceNpBasicEventHandler handler, void* arg)
{
    (void)context;
    printf("[sceNpBasic] RegisterHandler()\n");

    if (!basic_ready())
        return (s32)SCE_NP_BASIC_ERROR_NOT_INITIALIZED;

    events_listen((u32)(uintptr_t)handler, (u32)(uintptr_t)arg);
    return CELL_OK;
}

s32 sceNpBasicUnregisterHandler(void)
{
    printf("[sceNpBasic] UnregisterHandler()\n");

    if (!basic_ready())
        return (s32)SCE_NP_BASIC_ERROR_NOT_INITIALIZED;

    events_listen(0, 0);
    return CELL_OK;
}

/* The list counts answer without sceNpBasicInit: titles built on libsceNp2
 * never call it (NP init brings Basic up), and Simpsons Arcade asks whether a
 * joining player is on its block list -- an error there reads as "unknown". */
s32 sceNpBasicGetFriendListEntryCount(u32* count)
{
    if (!count)
        return (s32)SCE_NP_BASIC_ERROR_INVALID_ARGUMENT;

    vm_write32((u32)(uintptr_t)count, (u32)0); /* offline -- no friends */
    return CELL_OK;
}

s32 sceNpBasicGetFriendListEntry(u32 index, SceNpBasicFriendListEntry* entry)
{
    (void)index;
    (void)entry;

    if (!basic_ready())
        return (s32)SCE_NP_BASIC_ERROR_NOT_INITIALIZED;

    return (s32)SCE_NP_BASIC_ERROR_DATA_NOT_FOUND;
}

s32 sceNpBasicGetFriendPresence(const SceNpOnlineId* onlineId,
                                 SceNpBasicPresence* presence)
{
    (void)onlineId;
    (void)presence;

    if (!basic_ready())
        return (s32)SCE_NP_BASIC_ERROR_NOT_INITIALIZED;

    return (s32)SCE_NP_BASIC_ERROR_DATA_NOT_FOUND;
}

/* mnc: the call takes a block of up to 128 bytes and its size. No data with size 0 clears the presence, and that
 * succeeds. Midnight Club: Los Angeles clears it during sign-in and repeats the call until it does, so the old
 * "invalid argument" for a null pointer kept it from ever getting online. */
s32 sceNpBasicSetPresence(const void* data, u32 size)
{
    static int logged = 0;
    if (!logged) { logged = 1; printf("[sceNpBasic] SetPresence(size=%u): kept here%s\n", size, friend_requests() ? "" : ", not published"); }

    if (!basic_ready())
        return (s32)SCE_NP_BASIC_ERROR_NOT_INITIALIZED;

    const void* sent = GUEST_PTR(data, const void*);
    if (size > sizeof(s_own_presence) || (!sent && size))
        return (s32)SCE_NP_BASIC_ERROR_INVALID_ARGUMENT;

    memset(s_own_presence, 0, sizeof(s_own_presence));
    if (sent)
        memcpy(s_own_presence, sent, size);
    const NpFriendsRequests* requests = friend_requests();
    if (requests && requests->set_presence)
        requests->set_presence(s_own_presence, size);
    return CELL_OK;
}

s32 sceNpBasicSetPresenceDetails(const void* presence, u32 options)
{
    /* Retail imports this independently of the older local presence cache.
     * The exact Basic errors differ from this header's legacy placeholders.
     * Do not fabricate a successful publication or dereference unused payloads. */
    if (!presence || options < 1 || options > 3)
        return (s32)0x8002a665u; /* SCE_NP_BASIC_ERROR_INVALID_ARGUMENT */
    printf("[sceNpBasic] SetPresenceDetails: publishing unavailable (options=%u)\n", options);
    return (s32)0x8002a663u; /* SCE_NP_BASIC_ERROR_NOT_SUPPORTED */
}

s32 sceNpBasicSendMessage(const SceNpOnlineId* to,
                           const void* body, u32 bodySize)
{
    char online_id[SCE_NP_ONLINEID_MAX_LENGTH + 1] = "";
    const int known = read_online_id(to, online_id);
    printf("[sceNpBasic] SendMessage(size=%u)\n", bodySize);

    if (!basic_ready())
        return (s32)SCE_NP_BASIC_ERROR_NOT_INITIALIZED;

    const NpFriendsRequests* requests = friend_requests();
    const u8* data = GUEST_PTR(body, const u8*);
    if (requests && requests->send_message) {
        if (!known || !data || bodySize > NP_FRIENDS_MESSAGE_MAX)
            return (s32)SCE_NP_BASIC_ERROR_INVALID_ARGUMENT;
        if (requests->send_message(online_id, data, bodySize))
            return CELL_OK;
    }
    return (s32)SCE_NP_BASIC_ERROR_NOT_CONNECTED;
}

/* mnc: new. text goes along with the question on the console, where the other player reads it in the XMB. The end is an
 * event. */
s32 sceNpBasicAddFriend(const void* contact, const char* text, u32 container)
{
    (void)text; (void)container;
    char online_id[SCE_NP_ONLINEID_MAX_LENGTH + 1] = "";
    const int known = read_online_id(contact, online_id);
    printf("[sceNpBasic] AddFriend()\n");

    if (!basic_ready())
        return (s32)SCE_NP_BASIC_ERROR_NOT_INITIALIZED;
    if (!known)
        return (s32)SCE_NP_BASIC_ERROR_INVALID_ARGUMENT;

    const NpFriendsRequests* requests = friend_requests();
    if (requests && requests->add_friend && requests->add_friend(online_id))
        return CELL_OK;
    return (s32)SCE_NP_BASIC_ERROR_NOT_CONNECTED;
}

s32 sceNpBasicSendMessageAttachment(const SceNpOnlineId* to,
                                      const char* subject,
                                      const void* data, u32 dataSize)
{
    to = GUEST_PTR(to, const SceNpOnlineId*);
    (void)data;
    (void)dataSize;

    printf("[sceNpBasic] SendMessageAttachment(to=%.16s, subj=%s)\n",
           to ? to->data : "(null)",
           subject ? subject : "(null)");

    if (!basic_ready())
        return (s32)SCE_NP_BASIC_ERROR_NOT_INITIALIZED;

    return (s32)SCE_NP_BASIC_ERROR_NOT_CONNECTED;
}

s32 sceNpBasicSendInGameInvitation(const SceNpOnlineId* to,
                                     const void* data, u32 dataSize)
{
    to = GUEST_PTR(to, const SceNpOnlineId*);
    (void)data;
    (void)dataSize;

    printf("[sceNpBasic] SendInGameInvitation(to=%.16s)\n",
           to ? to->data : "(null)");

    if (!basic_ready())
        return (s32)SCE_NP_BASIC_ERROR_NOT_INITIALIZED;

    return (s32)SCE_NP_BASIC_ERROR_NOT_CONNECTED;
}

s32 sceNpBasicRecvInGameInvitation(void* data, u32 dataMaxSize,
                                     u32* dataSize)
{
    (void)data;
    (void)dataMaxSize;

    if (!basic_ready())
        return (s32)SCE_NP_BASIC_ERROR_NOT_INITIALIZED;

    if (dataSize)
        vm_write32((u32)(uintptr_t)dataSize, (u32)0);

    return (s32)SCE_NP_BASIC_ERROR_DATA_NOT_FOUND;
}

s32 sceNpBasicGetBlockListEntryCount(u32* count)
{
    if (!count)
        return (s32)SCE_NP_BASIC_ERROR_INVALID_ARGUMENT;

    vm_write32((u32)(uintptr_t)count, (u32)0);
    return CELL_OK;
}

s32 sceNpBasicAddBlockListEntry(const SceNpOnlineId* onlineId)
{
    onlineId = GUEST_PTR(onlineId, const SceNpOnlineId*);
    printf("[sceNpBasic] AddBlockListEntry(%.16s)\n",
           onlineId ? onlineId->data : "(null)");

    if (!basic_ready())
        return (s32)SCE_NP_BASIC_ERROR_NOT_INITIALIZED;

    /* No-op in offline mode */
    return CELL_OK;
}

/* Players met online: nothing is recorded, the history is empty. */
s32 sceNpBasicGetPlayersHistoryEntryCount(u32 options, u32* count)
{
    (void)options;
    if (!count) return (s32)SCE_NP_BASIC_ERROR_INVALID_ARGUMENT;
    vm_write32((u32)(uintptr_t)count, 0);
    return CELL_OK;
}

s32 sceNpBasicAddPlayersHistoryAsync(const void* npids, u32 count, const void* description, u32* reqId)
{
    (void)npids; (void)count; (void)description;
    if (reqId) vm_write32((u32)(uintptr_t)reqId, 1);
    return CELL_OK;
}

/* mnc: the handler that also tells apart who plays this title and who another one. Its events come from the port's
 * friends (np_friends.h); without one it is accepted and never called. */
s32 sceNpBasicRegisterContextSensitiveHandler(const void* context, void* handler, void* arg)
{
    (void)context;
    events_listen((u32)(uintptr_t)handler, (u32)(uintptr_t)arg);
    return CELL_OK;
}
