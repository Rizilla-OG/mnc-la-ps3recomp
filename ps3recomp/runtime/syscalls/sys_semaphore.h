/*
 * ps3recomp - Semaphore syscalls
 */

#ifndef SYS_SEMAPHORE_H
#define SYS_SEMAPHORE_H

#include "lv2_syscall_table.h"
#include "../ppu/ppu_context.h"
#include "../../include/ps3emu/ps3types.h"
#include "../../include/ps3emu/error_codes.h"

#include <stdint.h>

#ifdef _WIN32
  #define WIN32_LEAN_AND_MEAN
  #include <windows.h>
#else
  #include <pthread.h>
  #include <time.h>
  #include <errno.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* mnc: was 256. Midnight Club LA keeps more than 256 semaphores alive by ~50 s
 * into boot (RAGE's semaphore pool, EBOOT 0x004C4FC8, is sized for 1024, and
 * most of them belong to long-lived objects). Once the table filled, create
 * returned EAGAIN, the pool handed out NULL, pgStreamer's completion wait on a
 * NULL semaphore returned at once, and main closed a file handle whose read was
 * still queued: it spins on the handle's refcount holding the streamer lock the
 * worker needs to finish that read (boot deadlock on the trademarks screen).
 * lv2 itself allows thousands of semaphores. */
#define SYS_SEMAPHORE_MAX  8192

typedef struct sys_semaphore_info {
    int      active;
    char     name[8];
    uint32_t protocol;
    int32_t  value;      /* current count; the single source of truth */
    int32_t  max_value;
    int32_t  waiters;    /* threads currently parked in wait() */

#ifdef _WIN32
    HANDLE   sem_handle;
    CRITICAL_SECTION value_lock;  /* protects value for get_value/post */
#else
    pthread_mutex_t mtx;
    pthread_cond_t  cv;
#endif

} sys_semaphore_info;

extern sys_semaphore_info g_sys_semaphores[SYS_SEMAPHORE_MAX];

/* Syscall handlers */
int64_t sys_semaphore_create(ppu_context* ctx);
int64_t sys_semaphore_destroy(ppu_context* ctx);
int64_t sys_semaphore_wait(ppu_context* ctx);
int64_t sys_semaphore_trywait(ppu_context* ctx);
int64_t sys_semaphore_post(ppu_context* ctx);
int64_t sys_semaphore_get_value(ppu_context* ctx);

/* Registration */
void sys_semaphore_init(lv2_syscall_table* tbl);

#ifdef __cplusplus
}
#endif

#endif /* SYS_SEMAPHORE_H */
