#ifndef ZCLPOS_ARCH_S_SYNC_H
#define ZCLPOS_ARCH_S_SYNC_H

#include "arch/s_task.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Caller-owned, single-hart synchronization objects. Do not move after init. */
typedef struct {
    ArchSWaitQueue waiters;
    size_t count;
    uint64_t magic;
} ArchSSemaphore;

typedef struct {
    ArchSWaitQueue waiters;
    ArchSTask* owner;
    uint64_t magic;
} ArchSMutex;

/* Counting semaphore. wait() is task-context only; post() may wake one waiter. */
bool arch_s_semaphore_init(ArchSSemaphore* semaphore, size_t initial_count);
bool arch_s_semaphore_try_wait(ArchSSemaphore* semaphore);
bool arch_s_semaphore_wait(ArchSSemaphore* semaphore);
bool arch_s_semaphore_post(ArchSSemaphore* semaphore);
size_t arch_s_semaphore_waiter_count(const ArchSSemaphore* semaphore);

/* Non-recursive mutex. The owner must unlock before its task exits. */
bool arch_s_mutex_init(ArchSMutex* mutex);
bool arch_s_mutex_try_lock(ArchSMutex* mutex);
bool arch_s_mutex_lock(ArchSMutex* mutex);
bool arch_s_mutex_unlock(ArchSMutex* mutex);
ArchSTask* arch_s_mutex_owner(const ArchSMutex* mutex);
size_t arch_s_mutex_waiter_count(const ArchSMutex* mutex);

#endif
