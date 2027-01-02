#include "types.h"
#include "arch/s_task.h"
#include "arch/s_timer.h"

#include <stdio.h>
#include <stdlib.h>

_Noreturn void
arch_s_trap_start_first_task(ArchSTrapFrame* frame)
{
    (void)frame;
    abort();
}

static _Alignas(16) unsigned char stack_a[1024];
static _Alignas(16) unsigned char stack_b[1024];
static _Alignas(16) unsigned char stack_idle[1024];
static ArchSTask      task_a;
static ArchSTask      task_b;
static ArchSTask      task_idle;
static ArchSWaitQueue wait_queue;

bool
arch_s_timer_set_deadline(u64 deadline)
{
    return deadline != 0U;
}

bool
arch_s_timer_is_armed(void)
{
    return false;
}

bool
arch_s_timer_handle_interrupt(void)
{
    return false;
}

bool
arch_s_timer_stop(void)
{
    return false;
}

bool
arch_s_timer_read_time(u64* value)
{
    (void)value;
    return false;
}

u64
arch_s_timer_ticks(void)
{
    return 0U;
}

static void
task_entry(void* argument)
{
    (void)argument;
}

static ArchSTrapFrame
make_service_frame(u64 service, u64 pc, usize sp)
{
    _Alignas(ARCH_S_TRAP_FRAME_ALIGNMENT) ArchSTrapFrame frame = { 0 };
    frame.scause                                               = u64_c(3);
    frame.sepc                                                 = pc;
    frame.sstatus = ARCH_S_INITIAL_STATUS;
    frame.x[2]    = (u64)sp;
    frame.x[16]   = service;
    frame.x[17]   = ARCH_S_TASK_TRAP_MAGIC;
    return frame;
}

int
main(void)
{
    if (!arch_s_wait_queue_init(&wait_queue) ||
        arch_s_wait_queue_waiter_count(&wait_queue) != 0U ||
        arch_s_wait_queue_wake_one(&wait_queue) != 0U ||
        arch_s_wait_queue_wake_all(&wait_queue) != 0U)
        return 1;

    if (!arch_s_scheduler_init() ||
        !arch_s_task_init(&task_a, stack_a, sizeof(stack_a), task_entry, NULL) ||
        !arch_s_task_init(&task_b, stack_b, sizeof(stack_b), task_entry, NULL) ||
        !arch_s_task_init(&task_idle,
                          stack_idle,
                          sizeof(stack_idle),
                          task_entry,
                          NULL) ||
        !arch_s_scheduler_add_task(&task_a) ||
        !arch_s_scheduler_add_task(&task_b) ||
        !arch_s_scheduler_set_idle_task(&task_idle))
        return 2;

    if (arch_s_scheduler_first_frame() != &task_a.context.frame ||
        task_a.state != ARCH_S_TASK_RUNNING)
        return 3;

    _Alignas(ARCH_S_TRAP_FRAME_ALIGNMENT)
        ArchSTrapFrame frame = make_service_frame(ARCH_S_TASK_SYSCALL_BLOCK,
                                                  u64_c(0x1000),
                                                  (usize)(stack_a + 512U));
    frame.x[10]              = (u64)(usize)&wait_queue;
    if (s_trap_handler(&frame) != &task_b.context.frame ||
        task_a.state != ARCH_S_TASK_BLOCKED ||
        arch_s_wait_queue_waiter_count(&wait_queue) != 1U ||
        task_a.context.frame.sepc != u64_c(0x1004))
        return 4;

    frame       = make_service_frame(ARCH_S_TASK_SYSCALL_BLOCK,
                               u64_c(0x2000),
                               (usize)(stack_b + 512U));
    frame.x[10] = (u64)(usize)&wait_queue;
    if (s_trap_handler(&frame) != &task_idle.context.frame ||
        task_b.state != ARCH_S_TASK_BLOCKED ||
        task_idle.state != ARCH_S_TASK_IDLE_RUNNING ||
        arch_s_wait_queue_waiter_count(&wait_queue) != 2U ||
        arch_s_wait_queue_init(&wait_queue) ||
        arch_s_wait_queue_waiter_count(&wait_queue) != 2U ||
        task_a.state != ARCH_S_TASK_BLOCKED ||
        task_b.state != ARCH_S_TASK_BLOCKED)
        return 5;

    /* Wake-one preserves FIFO order; wake-all drains the remaining waiters. */
    if (arch_s_wait_queue_wake_one(&wait_queue) != 1U ||
        task_a.state != ARCH_S_TASK_READY ||
        task_b.state != ARCH_S_TASK_BLOCKED ||
        arch_s_wait_queue_waiter_count(&wait_queue) != 1U)
        return 6;
    if (arch_s_wait_queue_wake_all(&wait_queue) != 1U ||
        task_b.state != ARCH_S_TASK_READY ||
        arch_s_wait_queue_waiter_count(&wait_queue) != 0U ||
        arch_s_wait_queue_wake_one(&wait_queue) != 0U ||
        arch_s_wait_queue_init(&wait_queue))
        return 7;

    /* Idle yields to the first woken task; both blocked frames resume after EBREAK. */
    frame = make_service_frame(ARCH_S_TASK_SYSCALL_YIELD,
                               u64_c(0x3000),
                               (usize)(stack_idle + 512U));
    if (s_trap_handler(&frame) != &task_a.context.frame ||
        task_a.state != ARCH_S_TASK_RUNNING ||
        task_a.context.frame.sepc != u64_c(0x1004))
        return 8;

    frame = make_service_frame(ARCH_S_TASK_SYSCALL_YIELD,
                               u64_c(0x1004),
                               (usize)(stack_a + 512U));
    if (s_trap_handler(&frame) != &task_b.context.frame ||
        task_b.state != ARCH_S_TASK_RUNNING ||
        task_b.context.frame.sepc != u64_c(0x2004))
        return 9;

    puts(
        "HOST S-TASK WAIT QUEUE TEST: PASS block=PASS fifo=PASS wake-one=PASS wake-all=PASS idle-fallback=PASS resume=PASS reinit-rejected=PASS");
    return 0;
}
