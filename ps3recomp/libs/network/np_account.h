/*
 * ps3recomp - an account at a server of the port's own
 *
 * mnc: new. PSN is not there for a recompiled title, and psnr (np_psnr.h) knows players by name only. A port that has
 * accounts of its own signs the player in itself and tells the runtime here. The title then sees a console that is
 * signed in to PSN under that name: sceNpManagerGetStatus and the manager's callback say so, and its requests for a
 * ticket get the one that the port fetches from its server. Without a call to np_account_sign_in nothing changes.
 *
 * Implemented in sceNp.c. All functions can be called from any thread, before sceNpInit too.
 */
#ifndef PS3RECOMP_NP_ACCOUNT_H
#define PS3RECOMP_NP_ACCOUNT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The largest ticket. PSN's have a few hundred bytes. */
#define NP_ACCOUNT_TICKET_MAX 1024

/* The player is signed in from now on, under an online ID of 1 to 16 characters. account_id is the number in tickets. */
void np_account_sign_in(const char* online_id, uint64_t account_id);
void np_account_sign_out(void);

/* The function that fetches a ticket when the title asks for one. It is called on the title's thread and has to return
 * at once; the ticket, or that there is none, follows with np_account_give_ticket. */
void np_account_set_ticket_source(void (*request)(void));

/* The answer: the ticket and how long it is good for. size 0 = there is none, the title gets an error. */
void np_account_give_ticket(const uint8_t* ticket, uint32_t size, uint32_t seconds);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_NP_ACCOUNT_H */
