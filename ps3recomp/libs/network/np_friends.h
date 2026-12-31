/*
 * ps3recomp - friends of an account at a server of the port's own
 *
 * mnc: new. The part of np_account.h for sceNpBasic: a port whose server knows who is whose friend tells the title about
 * them here, and gets what the title wants to do with them. The title sees what PSN would have told it: friends who come
 * and go, their presence data, messages and invitations. Without a call to np_friends_set_requests nothing changes.
 *
 * Implemented in sceNpBasic.c. Both functions can be called from any thread.
 */
#ifndef PS3RECOMP_NP_FRIENDS_H
#define PS3RECOMP_NP_FRIENDS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* What can happen, with PSN's own numbers. The title learns of it in the order of the posts. */
typedef enum NpFriendsEvent {
    NP_FRIENDS_OFFLINE = 0,         /* a friend is not online */
    NP_FRIENDS_PRESENCE = 1,        /* a friend plays this title; the data is their presence */
    NP_FRIENDS_MESSAGE = 2,         /* the data is what the sender's title gave to sceNpBasicSendMessage */
    NP_FRIENDS_ADD_RESULT = 3,      /* the end of sceNpBasicAddFriend; result 0 = asked */
    NP_FRIENDS_OUT_OF_CONTEXT = 9,  /* a friend is online with another title */
    NP_FRIENDS_REMOVED = 10
} NpFriendsEvent;

/* The most data of a presence and of a message. */
#define NP_FRIENDS_PRESENCE_MAX 128
#define NP_FRIENDS_MESSAGE_MAX 512

/* online_id: 1 to 16 characters. Nothing happens before the title listens, or when far too much waits for it already;
 * the result is then 0. */
int np_friends_post(NpFriendsEvent event, int32_t result, const char* online_id, const void* data, uint32_t size);

/* What the title asks for. Called on its threads, and has to return at once; 1 = it goes on its way, 0 = it does not. */
typedef struct NpFriendsRequests {
    /* The title listens from now on and knows nobody yet: post every friend. */
    void (*start)(void);
    /* The own presence, for friends who play this title. size 0 = none. */
    void (*set_presence)(const uint8_t* data, uint32_t size);
    int (*send_message)(const char* online_id, const uint8_t* data, uint32_t size);
    /* The end is NP_FRIENDS_ADD_RESULT. */
    int (*add_friend)(const char* online_id);
} NpFriendsRequests;

/* requests has to stay where it is. NULL = nobody answers any more. */
void np_friends_set_requests(const NpFriendsRequests* requests);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_NP_FRIENDS_H */
