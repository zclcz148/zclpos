#include "arch/s_sync.h"

#include "arch/irq.h"

#define ARCH_S_SEMAPHORE_MAGIC UINT64_C(0x5a434c5053454d41) /* ZCLPSEMA */
#define ARCH_S_MUTEX_MAGIC     UINT64_C(0x5a434c504d555458) /* ZCLPMUTX */

static bool semaphore_pointer_valid(const ArchSSemaphore* semaphore)
{
        return semaphore != NULL &&
               (((uintptr_t)semaphore & (_Alignof(ArchSSemaphore) - 1U)) == 0U);
}

static bool semaphore_valid(const ArchSSemaphore* semaphore)
{
        return semaphore_pointer_valid(semaphore) &&
               semaphore->magic == ARCH_S_SEMAPHORE_MAGIC;
}

static bool mutex_pointer_valid(const ArchSMutex* mutex)
{
        return mutex != NULL &&
               (((uintptr_t)mutex & (_Alignof(ArchSMutex) - 1U)) == 0U);
}

static bool mutex_valid(const ArchSMutex* mutex)
{
        return mutex_pointer_valid(mutex) && mutex->magic == ARCH_S_MUTEX_MAGIC;
}

bool arch_s_semaphore_init(ArchSSemaphore* semaphore, size_t initial_count)
{
        if (!semaphore_pointer_valid(semaphore))
                return false;
        const ArchIrqState irq_state = arch_irq_save();
        const bool queue_ready = arch_s_wait_queue_init(&semaphore->waiters);
        if (queue_ready) {
                semaphore->count = initial_count;
                semaphore->magic = ARCH_S_SEMAPHORE_MAGIC;
        }
        arch_irq_restore(irq_state);
        return queue_ready;
}

bool arch_s_semaphore_try_wait(ArchSSemaphore* semaphore)
{
        if (!semaphore_pointer_valid(semaphore))
                return false;
        const ArchIrqState irq_state = arch_irq_save();
        const bool acquired = semaphore_valid(semaphore) &&
                              semaphore->count != 0U;
        if (acquired)
                --semaphore->count;
        arch_irq_restore(irq_state);
        return acquired;
}

bool arch_s_semaphore_wait(ArchSSemaphore* semaphore)
{
        if (!semaphore_pointer_valid(semaphore))
                return false;
        for (;;) {
                const ArchIrqState irq_state = arch_irq_save();
                if (!semaphore_valid(semaphore) ||
                    arch_s_scheduler_current_task() == NULL) {
                        arch_irq_restore(irq_state);
                        return false;
                }
                if (semaphore->count != 0U) {
                        --semaphore->count;
                        arch_irq_restore(irq_state);
                        return true;
                }
                /* Condition check and block are atomic with respect to timer wakeups.
     */
                arch_s_task_block(&semaphore->waiters);
                arch_irq_restore(irq_state);
        }
}

bool arch_s_semaphore_post(ArchSSemaphore* semaphore)
{
        if (!semaphore_pointer_valid(semaphore))
                return false;
        const ArchIrqState irq_state = arch_irq_save();
        if (!semaphore_valid(semaphore) || semaphore->count == SIZE_MAX) {
                arch_irq_restore(irq_state);
                return false;
        }
        ++semaphore->count;
        (void)arch_s_wait_queue_wake_one(&semaphore->waiters);
        arch_irq_restore(irq_state);
        return true;
}

size_t arch_s_semaphore_waiter_count(const ArchSSemaphore* semaphore)
{
        if (!semaphore_pointer_valid(semaphore))
                return 0U;
        const ArchIrqState irq_state = arch_irq_save();
        const size_t count =
                semaphore_valid(semaphore) ?
                        arch_s_wait_queue_waiter_count(&semaphore->waiters) :
                        0U;
        arch_irq_restore(irq_state);
        return count;
}

bool arch_s_mutex_init(ArchSMutex* mutex)
{
        if (!mutex_pointer_valid(mutex))
                return false;
        const ArchIrqState irq_state = arch_irq_save();
        const bool queue_ready = arch_s_wait_queue_init(&mutex->waiters);
        if (queue_ready) {
                mutex->owner = NULL;
                mutex->magic = ARCH_S_MUTEX_MAGIC;
        }
        arch_irq_restore(irq_state);
        return queue_ready;
}

bool arch_s_mutex_try_lock(ArchSMutex* mutex)
{
        if (!mutex_pointer_valid(mutex))
                return false;
        const ArchIrqState irq_state = arch_irq_save();
        ArchSTask* const current = arch_s_scheduler_current_task();
        const bool acquired = mutex_valid(mutex) && current != NULL &&
                              mutex->owner == NULL &&
                              current->mutexes_held != SIZE_MAX;
        if (acquired) {
                mutex->owner = current;
                ++current->mutexes_held;
        }
        arch_irq_restore(irq_state);
        return acquired;
}

bool arch_s_mutex_lock(ArchSMutex* mutex)
{
        if (!mutex_pointer_valid(mutex))
                return false;
        for (;;) {
                const ArchIrqState irq_state = arch_irq_save();
                ArchSTask* const current = arch_s_scheduler_current_task();
                if (!mutex_valid(mutex) || current == NULL ||
                    mutex->owner == current) {
                        arch_irq_restore(irq_state);
                        return false;
                }
                if (mutex->owner == NULL) {
                        if (current->mutexes_held == SIZE_MAX) {
                                arch_irq_restore(irq_state);
                                return false;
                        }
                        mutex->owner = current;
                        ++current->mutexes_held;
                        arch_irq_restore(irq_state);
                        return true;
                }
                /* Unlock clears owner before waking; recheck after every wake. */
                arch_s_task_block(&mutex->waiters);
                arch_irq_restore(irq_state);
        }
}

bool arch_s_mutex_unlock(ArchSMutex* mutex)
{
        if (!mutex_pointer_valid(mutex))
                return false;
        const ArchIrqState irq_state = arch_irq_save();
        ArchSTask* const current = arch_s_scheduler_current_task();
        if (!mutex_valid(mutex) || current == NULL || mutex->owner != current ||
            current->mutexes_held == 0U) {
                arch_irq_restore(irq_state);
                return false;
        }
        --current->mutexes_held;
        mutex->owner = NULL;
        (void)arch_s_wait_queue_wake_one(&mutex->waiters);
        arch_irq_restore(irq_state);
        return true;
}

ArchSTask* arch_s_mutex_owner(const ArchSMutex* mutex)
{
        if (!mutex_pointer_valid(mutex))
                return NULL;
        const ArchIrqState irq_state = arch_irq_save();
        ArchSTask* const owner = mutex_valid(mutex) ? mutex->owner : NULL;
        arch_irq_restore(irq_state);
        return owner;
}

size_t arch_s_mutex_waiter_count(const ArchSMutex* mutex)
{
        if (!mutex_pointer_valid(mutex))
                return 0U;
        const ArchIrqState irq_state = arch_irq_save();
        const size_t count =
                mutex_valid(mutex) ?
                        arch_s_wait_queue_waiter_count(&mutex->waiters) :
                        0U;
        arch_irq_restore(irq_state);
        return count;
}
