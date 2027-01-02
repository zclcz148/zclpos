#include "arch/s_task.h"
#include "arch/s_timer.h"

#include <stdio.h>
#include <stdlib.h>

#define STRESS_TASK_COUNT       3U
#define STRESS_TIMER_INTERRUPTS 1000U
#define MOCK_QUANTUM_TICKS      UINT64_C(100)

_Noreturn void arch_s_trap_start_first_task(ArchSTrapFrame* frame)
{
        (void)frame;
        abort();
}

static _Alignas(16) unsigned char task_stacks[STRESS_TASK_COUNT][1024];
static _Alignas(16) unsigned char idle_stack[1024];
static ArchSTask tasks[STRESS_TASK_COUNT];
static ArchSTask idle_task;
static uint64_t mock_time;
static uint64_t mock_ticks;
static bool timer_armed = true;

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
        ++mock_ticks;
        mock_time += MOCK_QUANTUM_TICKS;
        return true;
}

bool arch_s_timer_stop(void)
{
        timer_armed = false;
        return true;
}

uint64_t arch_s_timer_ticks(void)
{
        return mock_ticks;
}

bool arch_s_timer_read_time(uint64_t* value)
{
        if (value == NULL)
                return false;
        *value = mock_time;
        ++mock_time;
        return true;
}

static void task_entry(void* argument)
{
        (void)argument;
}

static ArchSTrapFrame make_timer_frame(uint64_t pc, uintptr_t sp)
{
        _Alignas(ARCH_S_TRAP_FRAME_ALIGNMENT) ArchSTrapFrame frame = { 0 };
        frame.scause = ARCH_S_TRAP_INTERRUPT_BIT | UINT64_C(5);
        frame.sepc = pc;
        frame.sstatus = ARCH_S_STATUS_SPP | ARCH_S_STATUS_SPIE;
        frame.x[2] = (uint64_t)sp;
        return frame;
}

int main(void)
{
        if (!arch_s_scheduler_init())
                return 1;
        for (size_t i = 0U; i < STRESS_TASK_COUNT; ++i) {
                if (!arch_s_task_init(&tasks[i], task_stacks[i],
                                      sizeof(task_stacks[i]), task_entry,
                                      (void*)(uintptr_t)i) ||
                    !arch_s_scheduler_add_task(&tasks[i]))
                        return 2;
        }
        if (!arch_s_task_init(&idle_task, idle_stack, sizeof(idle_stack),
                              task_entry, NULL) ||
            !arch_s_scheduler_set_idle_task(&idle_task) ||
            !arch_s_scheduler_enable_timer_preemption())
                return 3;

        if (arch_s_scheduler_first_frame() != &tasks[0].context.frame)
                return 4;

        size_t current = 0U;
        for (uint64_t tick = 0U; tick < STRESS_TIMER_INTERRUPTS; ++tick) {
                _Alignas(ARCH_S_TRAP_FRAME_ALIGNMENT)
                        ArchSTrapFrame frame = make_timer_frame(
                                UINT64_C(0x1000) + tick * UINT64_C(4),
                                (uintptr_t)(task_stacks[current] + 512U));
                const size_t next = (current + 1U) % STRESS_TASK_COUNT;
                ArchSTrapFrame* selected = s_trap_handler(&frame);
                if (selected != &tasks[next].context.frame)
                        return 5;
                current = next;
        }

        uint64_t min_dispatches = UINT64_MAX;
        uint64_t max_dispatches = 0U;
        uint64_t min_runtime = UINT64_MAX;
        uint64_t max_runtime = 0U;
        for (size_t i = 0U; i < STRESS_TASK_COUNT; ++i) {
                if (tasks[i].dispatch_count < min_dispatches)
                        min_dispatches = tasks[i].dispatch_count;
                if (tasks[i].dispatch_count > max_dispatches)
                        max_dispatches = tasks[i].dispatch_count;
                if (tasks[i].runtime_ticks < min_runtime)
                        min_runtime = tasks[i].runtime_ticks;
                if (tasks[i].runtime_ticks > max_runtime)
                        max_runtime = tasks[i].runtime_ticks;
                if (tasks[i].runtime_ticks == 0U ||
                    tasks[i].max_run_ticks == 0U)
                        return 6;
        }

        if (mock_ticks != STRESS_TIMER_INTERRUPTS ||
            arch_s_scheduler_preemption_count() != STRESS_TIMER_INTERRUPTS ||
            arch_s_scheduler_context_switch_count() !=
                    STRESS_TIMER_INTERRUPTS ||
            max_dispatches - min_dispatches > 1U ||
            max_runtime - min_runtime > MOCK_QUANTUM_TICKS * UINT64_C(2) ||
            arch_s_scheduler_decision_count() != STRESS_TIMER_INTERRUPTS ||
            arch_s_scheduler_total_decision_ticks() == 0U ||
            arch_s_scheduler_max_decision_ticks() == 0U)
                return 7;

        puts("HOST S-SCHEDULER STRESS TEST: PASS timer-interrupts=1000 fairness=PASS runtime-accounting=PASS dispatch-accounting=PASS switch-accounting=PASS decision-latency=PASS");
        return 0;
}
