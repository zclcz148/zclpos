#include "arch/s_task.h"
#include "arch/s_timer.h"

#include <stdio.h>
#include <stdlib.h>

_Noreturn void arch_s_trap_start_first_task(ArchSTrapFrame* frame)
{
        (void)frame;
        abort();
}

static _Alignas(16) unsigned char stack_a[1024];
static _Alignas(16) unsigned char stack_b[1024];
static ArchSTask task_a;
static ArchSTask task_b;
static unsigned int time_read_attempts;

bool arch_s_timer_set_deadline(uint64_t deadline)
{
        return deadline != 0U;
}

bool arch_s_timer_is_armed(void)
{
        return false;
}

bool arch_s_timer_handle_interrupt(void)
{
        return false;
}

bool arch_s_timer_stop(void)
{
        return false;
}

uint64_t arch_s_timer_ticks(void)
{
        return 0U;
}

bool arch_s_timer_read_time(uint64_t* value)
{
        (void)value;
        ++time_read_attempts;
        return false;
}

static void task_entry(void* argument)
{
        (void)argument;
}

static ArchSTrapFrame make_yield_frame(uint64_t pc, uintptr_t sp)
{
        _Alignas(ARCH_S_TRAP_FRAME_ALIGNMENT) ArchSTrapFrame frame = { 0 };
        frame.scause = UINT64_C(3);
        frame.sepc = pc;
        frame.sstatus = ARCH_S_INITIAL_STATUS;
        frame.x[2] = (uint64_t)sp;
        frame.x[16] = ARCH_S_TASK_SYSCALL_YIELD;
        frame.x[17] = ARCH_S_TASK_TRAP_MAGIC;
        return frame;
}

int main(void)
{
        if (!arch_s_scheduler_init() ||
            !arch_s_task_init(&task_a, stack_a, sizeof(stack_a), task_entry,
                              NULL) ||
            !arch_s_task_init(&task_b, stack_b, sizeof(stack_b), task_entry,
                              NULL) ||
            !arch_s_scheduler_add_task(&task_a) ||
            !arch_s_scheduler_add_task(&task_b))
                return 1;

        if (arch_s_scheduler_enable_timer_preemption())
                return 2;
        if (arch_s_scheduler_first_frame() != &task_a.context.frame ||
            time_read_attempts != 0U)
                return 3;

        _Alignas(ARCH_S_TRAP_FRAME_ALIGNMENT) ArchSTrapFrame frame =
                make_yield_frame(0x1000U, (uintptr_t)(stack_a + 512U));
        if (s_trap_handler(&frame) != &task_b.context.frame ||
            time_read_attempts != 0U)
                return 4;

        frame = make_yield_frame(0x2000U, (uintptr_t)(stack_b + 512U));
        if (s_trap_handler(&frame) != &task_a.context.frame ||
            time_read_attempts != 0U ||
            arch_s_scheduler_context_switch_count() != 2U)
                return 5;

        puts("HOST S-TASK COOPERATIVE-ONLY TEST: PASS no-timer-start=PASS yield=PASS no-time-csr-access=PASS");
        return 0;
}
