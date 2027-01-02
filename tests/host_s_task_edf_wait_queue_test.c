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
static u64            mock_time = u64_c(1000);
static u64            mock_deadline;
static bool           timer_armed;
static u64            mock_ticks;

bool
arch_s_timer_is_armed(void)
{
    return timer_armed;
}

bool
arch_s_timer_set_deadline(u64 deadline)
{
    if (!timer_armed || deadline <= mock_time)
        return false;
    mock_deadline = deadline;
    return true;
}

bool
arch_s_timer_handle_interrupt(void)
{
    if (!timer_armed || mock_deadline == 0U || mock_time < mock_deadline)
        return false;
    ++mock_ticks;
    return true;
}

bool
arch_s_timer_read_time(u64* value)
{
    if (value == NULL)
        return false;
    *value = mock_time;
    return true;
}

bool
arch_s_timer_stop(void)
{
    timer_armed = false;
    return true;
}

u64
arch_s_timer_ticks(void)
{
    return mock_ticks;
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
    frame.sstatus = ARCH_S_STATUS_SPP | ARCH_S_STATUS_SPIE;
    frame.x[2]    = (u64)sp;
    frame.x[16]   = service;
    frame.x[17]   = ARCH_S_TASK_TRAP_MAGIC;
    return frame;
}

static ArchSTrapFrame
make_timer_frame(usize sp)
{
    _Alignas(ARCH_S_TRAP_FRAME_ALIGNMENT) ArchSTrapFrame frame = { 0 };
    frame.scause  = ARCH_S_TRAP_INTERRUPT_BIT | u64_c(5);
    frame.sepc    = u64_c(0x4000);
    frame.sstatus = ARCH_S_STATUS_SPP | ARCH_S_STATUS_SPIE;
    frame.x[2]    = (u64)sp;
    return frame;
}

static bool
block_task_a(void)
{
    _Alignas(ARCH_S_TRAP_FRAME_ALIGNMENT)
        ArchSTrapFrame frame = make_service_frame(ARCH_S_TASK_SYSCALL_BLOCK,
                                                  u64_c(0x1000),
                                                  (usize)(stack_a + 512U));
    frame.x[10]              = (u64)(usize)&wait_queue;
    return s_trap_handler(&frame) == &task_b.context.frame;
}

int
main(void)
{
    if (!arch_s_wait_queue_init(&wait_queue) || !arch_s_scheduler_init() ||
        !arch_s_task_init(&task_a, stack_a, sizeof(stack_a), task_entry, NULL) ||
        !arch_s_task_init(&task_b, stack_b, sizeof(stack_b), task_entry, NULL) ||
        !arch_s_task_init(&task_idle,
                          stack_idle,
                          sizeof(stack_idle),
                          task_entry,
                          NULL) ||
        !arch_s_scheduler_add_task(&task_a) ||
        !arch_s_scheduler_add_task(&task_b) ||
        !arch_s_scheduler_set_idle_task(&task_idle) ||
        !arch_s_scheduler_enable_edf(u64_c(800), u64_c(3000)) ||
        !arch_s_task_set_reservation(&task_a, u64_c(1000), u64_c(200)) ||
        !arch_s_task_set_reservation(&task_b, u64_c(2000), u64_c(400)))
        return 1;

    timer_armed = true;
    if (!arch_s_scheduler_enable_timer_preemption() ||
        arch_s_scheduler_first_frame() != &task_a.context.frame ||
        mock_deadline != u64_c(1200))
        return 2;

    if (!block_task_a() || task_a.state != ARCH_S_TASK_BLOCKED ||
        task_b.state != ARCH_S_TASK_RUNNING ||
        arch_s_wait_queue_waiter_count(&wait_queue) != 1U)
        return 3;

    RtReservation reservation = { 0 };
    if (!arch_s_scheduler_get_reservation(&task_a, &reservation) ||
        !reservation.used || !reservation.job_active || reservation.runnable ||
        reservation.remaining_budget != u64_c(200))
        return 4;

    /* Waking restores EDF eligibility without discarding the saved budget. */
    if (arch_s_wait_queue_wake_one(&wait_queue) != 1U ||
        task_a.state != ARCH_S_TASK_READY ||
        arch_s_wait_queue_waiter_count(&wait_queue) != 0U ||
        !arch_s_scheduler_get_reservation(&task_a, &reservation) ||
        !reservation.runnable || reservation.remaining_budget != u64_c(200))
        return 5;

    _Alignas(ARCH_S_TRAP_FRAME_ALIGNMENT)
        ArchSTrapFrame frame = make_service_frame(ARCH_S_TASK_SYSCALL_YIELD,
                                                  u64_c(0x2000),
                                                  (usize)(stack_b + 512U));
    if (s_trap_handler(&frame) != &task_a.context.frame ||
        task_a.state != ARCH_S_TASK_RUNNING ||
        task_a.context.frame.sepc != u64_c(0x1004))
        return 6;

    /* A second block remains linked until its absolute deadline is missed. */
    _Alignas(ARCH_S_TRAP_FRAME_ALIGNMENT) ArchSTrapFrame second_block_frame = {
        .x       = { [2]  = (u64)(usize)(stack_a + 512U),
                     [10] = (u64)(usize)&wait_queue,
                     [16] = ARCH_S_TASK_SYSCALL_BLOCK,
                     [17] = ARCH_S_TASK_TRAP_MAGIC },
        .sepc    = u64_c(0x1004),
        .sstatus = ARCH_S_STATUS_SPP | ARCH_S_STATUS_SPIE,
        .scause  = u64_c(3)
    };
    if (s_trap_handler(&second_block_frame) != &task_b.context.frame ||
        task_a.state != ARCH_S_TASK_BLOCKED ||
        arch_s_wait_queue_waiter_count(&wait_queue) != 1U)
        return 7;

    /* Blocking the last runnable job must select idle, never the blocked task. */
    _Alignas(ARCH_S_TRAP_FRAME_ALIGNMENT) ArchSTrapFrame block_b_frame =
        make_service_frame(ARCH_S_TASK_SYSCALL_BLOCK,
                           u64_c(0x2004),
                           (usize)(stack_b + 512U));
    block_b_frame.x[10] = (u64)(usize)&wait_queue;
    if (s_trap_handler(&block_b_frame) != &task_idle.context.frame ||
        task_b.state != ARCH_S_TASK_BLOCKED ||
        arch_s_wait_queue_waiter_count(&wait_queue) != 2U ||
        !arch_s_scheduler_get_reservation(&task_b, &reservation) ||
        reservation.runnable)
        return 8;

    /* A's D=P deadline is the next release at 2000; missing it retires A. */
    mock_time = u64_c(2000);
    frame     = make_timer_frame((usize)(stack_idle + 512U));
    if (s_trap_handler(&frame) != &task_idle.context.frame ||
        task_a.state != ARCH_S_TASK_DEAD || task_a.context.valid ||
        arch_s_wait_queue_waiter_count(&wait_queue) != 1U ||
        !arch_s_scheduler_get_reservation(&task_a, &reservation) ||
        reservation.used || reservation.deadline_misses != 1U)
        return 9;

    if (arch_s_wait_queue_wake_all(&wait_queue) != 1U ||
        task_b.state != ARCH_S_TASK_READY ||
        arch_s_wait_queue_waiter_count(&wait_queue) != 0U ||
        !arch_s_scheduler_get_reservation(&task_b, &reservation) ||
        !reservation.used || !reservation.runnable ||
        reservation.remaining_budget != u64_c(400))
        return 10;

    puts(
        "HOST S-TASK EDF WAIT QUEUE TEST: PASS blocked-not-dispatched=PASS all-blocked-idle=PASS budget-paused=PASS wake-restores-eligibility=PASS deadline-miss-detach=PASS");
    return 0;
}
