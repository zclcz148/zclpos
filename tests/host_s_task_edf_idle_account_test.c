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
static _Alignas(16) unsigned char stack_idle[1024];
static ArchSTask task_a;
static ArchSTask idle_task;
static uint64_t mock_time = UINT64_C(1000);
static uint64_t mock_deadline;
static bool timer_armed;

bool arch_s_timer_is_armed(void)
{
        return timer_armed;
}

bool arch_s_timer_set_deadline(uint64_t deadline)
{
        if (!timer_armed || deadline <= mock_time)
                return false;
        mock_deadline = deadline;
        return true;
}

bool arch_s_timer_handle_interrupt(void)
{
        if (!timer_armed || mock_deadline <= mock_time)
                return false;
        mock_time = mock_deadline;
        return true;
}

bool arch_s_timer_read_time(uint64_t* value)
{
        if (value == NULL)
                return false;
        *value = mock_time;
        return true;
}

bool arch_s_timer_stop(void)
{
        timer_armed = false;
        return true;
}

uint64_t arch_s_timer_ticks(void)
{
        return 0U;
}

static void task_entry(void* argument)
{
        (void)argument;
}

static ArchSTrapFrame complete_frame(uintptr_t sp)
{
        _Alignas(ARCH_S_TRAP_FRAME_ALIGNMENT) ArchSTrapFrame frame = { 0 };
        frame.scause = UINT64_C(3);
        frame.sepc = UINT64_C(0x3000);
        frame.sstatus = ARCH_S_STATUS_SPP | ARCH_S_STATUS_SPIE;
        frame.x[2] = (uint64_t)sp;
        frame.x[16] = ARCH_S_TASK_SYSCALL_JOB_COMPLETE;
        frame.x[17] = ARCH_S_TASK_TRAP_MAGIC;
        return frame;
}

static ArchSTrapFrame timer_frame(uintptr_t sp)
{
        _Alignas(ARCH_S_TRAP_FRAME_ALIGNMENT) ArchSTrapFrame frame = { 0 };
        frame.scause = ARCH_S_TRAP_INTERRUPT_BIT | UINT64_C(5);
        frame.sepc = UINT64_C(0x2000);
        frame.sstatus = ARCH_S_STATUS_SPP | ARCH_S_STATUS_SPIE;
        frame.x[2] = (uint64_t)sp;
        return frame;
}

int main(void)
{
        if (!arch_s_scheduler_init() ||
            !arch_s_task_init(&task_a, stack_a, sizeof(stack_a), task_entry,
                              NULL) ||
            !arch_s_task_init(&idle_task, stack_idle, sizeof(stack_idle),
                              task_entry, NULL) ||
            !arch_s_scheduler_add_task(&task_a) ||
            !arch_s_scheduler_set_idle_task(&idle_task) ||
            !arch_s_scheduler_enable_edf(UINT64_C(800), UINT64_C(2000)) ||
            !arch_s_task_set_reservation(&task_a, UINT64_C(1000),
                                         UINT64_C(200)))
                return 1;

        timer_armed = true;
        if (!arch_s_scheduler_enable_timer_preemption() ||
            arch_s_scheduler_first_frame() != &task_a.context.frame)
                return 2;

        /* Complete the initial job immediately, then spend most of the period idle. */
        _Alignas(ARCH_S_TRAP_FRAME_ALIGNMENT) ArchSTrapFrame frame =
                complete_frame((uintptr_t)(stack_a + 512U));
        if (s_trap_handler(&frame) != &idle_task.context.frame ||
            mock_deadline != UINT64_C(2000))
                return 3;

        /* The release interrupt must move last_account forward without task charge. */
        frame = timer_frame((uintptr_t)(stack_idle + 512U));
        if (s_trap_handler(&frame) != &task_a.context.frame ||
            mock_time != 2000U)
                return 4;

        /* Only these 50 active ticks may be charged to the second job. */
        mock_time += UINT64_C(50);
        frame = complete_frame((uintptr_t)(stack_a + 512U));
        if (s_trap_handler(&frame) != &idle_task.context.frame)
                return 5;

        RtReservation reservation = { 0 };
        if (!arch_s_scheduler_get_reservation(&task_a, &reservation) ||
            reservation.completed_jobs != UINT64_C(2) ||
            reservation.remaining_budget != UINT64_C(150) ||
            reservation.budget_exhaustions != 0U ||
            reservation.deadline_misses != 0U)
                return 6;

        puts("HOST S-TASK EDF IDLE ACCOUNT TEST: PASS idle-baseline=PASS idle-not-charged=PASS active-runtime-only=PASS");
        return 0;
}
