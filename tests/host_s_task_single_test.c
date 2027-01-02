#include "arch/s_task.h"
#include "arch/s_timer.h"

#include <stdio.h>
#include <stdlib.h>

_Noreturn void arch_s_trap_start_first_task(ArchSTrapFrame* frame)
{
        (void)frame;
        abort();
}

static _Alignas(16) unsigned char stack_task[1024];
static _Alignas(16) unsigned char stack_idle[1024];
static ArchSTask task;
static ArchSTask idle;
static bool timer_armed = true;
static uint64_t mock_time;

bool arch_s_timer_set_deadline(uint64_t deadline)
{
        return deadline != 0U;
}

bool arch_s_timer_is_armed(void)
{
        return timer_armed;
}

bool arch_s_timer_handle_interrupt(void)
{
        mock_time += 50U;
        return true;
}

bool arch_s_timer_read_time(uint64_t* value)
{
        if (value == NULL)
                return false;
        *value = mock_time;
        ++mock_time;
        return true;
}

bool arch_s_timer_stop(void)
{
        timer_armed = false;
        return true;
}

uint64_t arch_s_timer_ticks(void)
{
        return 1U;
}

static void task_entry(void* argument)
{
        (void)argument;
}

static void idle_entry(void* argument)
{
        (void)argument;
}

static ArchSTrapFrame make_frame(uint64_t cause, uint64_t pc,
                                 uintptr_t stack_pointer)
{
        _Alignas(ARCH_S_TRAP_FRAME_ALIGNMENT) ArchSTrapFrame frame = { 0 };
        frame.scause = cause;
        frame.sepc = pc;
        frame.sstatus = ARCH_S_STATUS_SPP | ARCH_S_STATUS_SPIE;
        frame.x[2] = (uint64_t)stack_pointer;
        frame.x[17] = ARCH_S_TASK_TRAP_MAGIC;
        return frame;
}

int main(void)
{
        if (!arch_s_scheduler_init() ||
            !arch_s_task_init(&task, stack_task, sizeof(stack_task), task_entry,
                              NULL) ||
            !arch_s_task_init(&idle, stack_idle, sizeof(stack_idle), idle_entry,
                              NULL) ||
            !arch_s_scheduler_add_task(&task) ||
            !arch_s_scheduler_set_idle_task(&idle) ||
            !arch_s_scheduler_enable_timer_preemption())
                return 1;

        if (arch_s_scheduler_first_frame() != &task.context.frame)
                return 2;

        /* A corrupted/out-of-range SP is rejected before the task frame is saved. */
        _Alignas(ARCH_S_TRAP_FRAME_ALIGNMENT) ArchSTrapFrame frame =
                make_frame(ARCH_S_TRAP_INTERRUPT_BIT | UINT64_C(5), 0x0f00U,
                           (uintptr_t)stack_task + sizeof(stack_task) + 16U);
        if (s_trap_handler(&frame) != NULL ||
            task.state != ARCH_S_TASK_RUNNING || !task.context.valid)
                return 3;

        /* A timer tick must preserve the sole READY task, not select idle. */
        frame = make_frame(ARCH_S_TRAP_INTERRUPT_BIT | UINT64_C(5), 0x1000U,
                           (uintptr_t)(stack_task + 512U));
        if (s_trap_handler(&frame) != &task.context.frame ||
            task.state != ARCH_S_TASK_RUNNING ||
            idle.state != ARCH_S_TASK_IDLE_READY)
                return 4;

        /* A voluntary yield with no peer also resumes the same task. */
        frame = make_frame(UINT64_C(3), 0x2000U,
                           (uintptr_t)(stack_task + 512U));
        frame.x[16] = ARCH_S_TASK_SYSCALL_YIELD;
        if (s_trap_handler(&frame) != &task.context.frame ||
            task.state != ARCH_S_TASK_RUNNING ||
            task.context.frame.sepc != UINT64_C(0x2004) ||
            idle.state != ARCH_S_TASK_IDLE_READY)
                return 5;

        if (task.dispatch_count < 3U || task.runtime_ticks == 0U ||
            arch_s_scheduler_context_switch_count() != 0U)
                return 6;

        puts("HOST S-TASK SINGLE-READY TEST: PASS timer-retains-task=PASS yield-retains-task=PASS runtime-accounting=PASS stack-bounds=PASS idle-only-when-no-ready=PASS");
        return 0;
}
