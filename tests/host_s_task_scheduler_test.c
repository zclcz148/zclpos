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
static _Alignas(16) unsigned char stack_idle[1024];
static ArchSTask task_a;
static ArchSTask task_b;
static ArchSTask task_idle;
static uint64_t mock_timer_ticks;
static uint64_t mock_time;
static unsigned int mock_timer_stops;
static bool mock_timer_armed = true;

bool arch_s_timer_set_deadline(uint64_t deadline)
{
        return deadline != 0U;
}

bool arch_s_timer_is_armed(void)
{
        return mock_timer_armed;
}

bool arch_s_timer_handle_interrupt(void)
{
        ++mock_timer_ticks;
        mock_time += UINT64_C(100);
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
        ++mock_timer_stops;
        return true;
}

uint64_t arch_s_timer_ticks(void)
{
        return mock_timer_ticks;
}

static void task_entry_a(void* argument)
{
        (void)argument;
}

static void task_entry_b(void* argument)
{
        (void)argument;
}

static void task_entry_idle(void* argument)
{
        (void)argument;
}

static ArchSTrapFrame make_timer_interrupt(uint64_t sepc, uintptr_t sp)
{
        _Alignas(ARCH_S_TRAP_FRAME_ALIGNMENT) ArchSTrapFrame frame = { 0 };
        frame.scause = ARCH_S_TRAP_INTERRUPT_BIT | UINT64_C(5);
        frame.sepc = sepc;
        frame.sstatus = ARCH_S_STATUS_SPP | ARCH_S_STATUS_SPIE;
        frame.x[2] = (uint64_t)sp;
        return frame;
}

static ArchSTrapFrame make_breakpoint(uint64_t service, uint64_t sepc,
                                      uintptr_t sp)
{
        _Alignas(ARCH_S_TRAP_FRAME_ALIGNMENT) ArchSTrapFrame frame = { 0 };
        frame.scause = UINT64_C(3); /* delegated breakpoint */
        frame.sepc = sepc;
        frame.sstatus = ARCH_S_INITIAL_STATUS;
        frame.x[2] = (uint64_t)sp;
        frame.x[16] = service; /* a6 */
        frame.x[17] = ARCH_S_TASK_TRAP_MAGIC; /* a7 */
        return frame;
}

int main(void)
{
        if (!arch_s_scheduler_init())
                return 1;
        if (!arch_s_task_init(&task_a, stack_a, sizeof(stack_a), task_entry_a,
                              (void*)(uintptr_t)0xaU))
                return 2;
        if (!arch_s_task_init(&task_b, stack_b, sizeof(stack_b), task_entry_b,
                              (void*)(uintptr_t)0xbU))
                return 3;
        if (!arch_s_task_init(&task_idle, stack_idle, sizeof(stack_idle),
                              task_entry_idle, NULL))
                return 4;
        if (!arch_s_scheduler_add_task(&task_a) ||
            !arch_s_scheduler_add_task(&task_b) ||
            !arch_s_scheduler_set_idle_task(&task_idle) ||
            arch_s_scheduler_add_task(&task_a) ||
            arch_s_scheduler_set_idle_task(&task_a))
                return 5;

        mock_timer_armed = false;
        if (arch_s_scheduler_enable_timer_preemption())
                return 21;
        mock_timer_armed = true;
        if (!arch_s_scheduler_enable_timer_preemption() ||
            (task_a.context.frame.sstatus & ARCH_S_STATUS_SPIE) == 0U ||
            (task_b.context.frame.sstatus & ARCH_S_STATUS_SPIE) == 0U ||
            (task_idle.context.frame.sstatus & ARCH_S_STATUS_SPIE) == 0U)
                return 16;

        ArchSTrapFrame* first = arch_s_scheduler_first_frame();
        if (first != &task_a.context.frame ||
            task_a.state != ARCH_S_TASK_RUNNING ||
            task_b.state != ARCH_S_TASK_READY ||
            task_idle.state != ARCH_S_TASK_IDLE_READY)
                return 6;
        if (arch_s_scheduler_first_frame() != NULL)
                return 7;

        /* Unsupported delegated interrupt sources remain fail-stop. */
        _Alignas(16) ArchSTrapFrame trap =
                make_timer_interrupt(0x2f00U, (uintptr_t)(stack_a + 512U));
        trap.scause = ARCH_S_TRAP_INTERRUPT_BIT | UINT64_C(9);
        if (s_trap_handler(&trap) != NULL ||
            task_a.state != ARCH_S_TASK_RUNNING)
                return 20;

        /* Timer interrupts save the exact interrupted PC and preempt A/B. */
        trap = make_timer_interrupt(0x3000U, (uintptr_t)(stack_a + 512U));
        ArchSTrapFrame* selected = s_trap_handler(&trap);
        if (selected != &task_b.context.frame ||
            task_a.state != ARCH_S_TASK_READY ||
            task_b.state != ARCH_S_TASK_RUNNING ||
            task_a.context.frame.sepc != UINT64_C(0x3000) ||
            mock_timer_ticks != 1U || arch_s_scheduler_preemption_count() != 1U)
                return 17;

        trap = make_timer_interrupt(0x4000U, (uintptr_t)(stack_b + 512U));
        selected = s_trap_handler(&trap);
        if (selected != &task_a.context.frame ||
            task_a.state != ARCH_S_TASK_RUNNING ||
            task_b.state != ARCH_S_TASK_READY ||
            task_b.context.frame.sepc != UINT64_C(0x4000) ||
            mock_timer_ticks != 2U ||
            arch_s_scheduler_preemption_count() != 2U ||
            arch_s_scheduler_context_switch_count() != 2U ||
            task_a.dispatch_count < 2U || task_b.dispatch_count < 1U ||
            task_a.runtime_ticks == 0U || task_b.runtime_ticks == 0U)
                return 18;

        trap = make_breakpoint(UINT64_C(99), 0x1000U,
                               (uintptr_t)(stack_a + 512U));
        if (s_trap_handler(&trap) != NULL ||
            task_a.state != ARCH_S_TASK_RUNNING)
                return 8;

        /* S-mode ECALL remains reserved for the M-mode SBI implementation. */
        trap.scause = UINT64_C(9);
        trap.x[16] = ARCH_S_TASK_SYSCALL_YIELD;
        trap.x[17] = ARCH_S_TASK_TRAP_MAGIC;
        if (s_trap_handler(&trap) != NULL ||
            task_a.state != ARCH_S_TASK_RUNNING)
                return 15;

        trap = make_breakpoint(ARCH_S_TASK_SYSCALL_YIELD, 0x1000U,
                               (uintptr_t)(stack_a + 512U));
        selected = s_trap_handler(&trap);
        if (selected != &task_b.context.frame ||
            task_a.state != ARCH_S_TASK_READY ||
            task_b.state != ARCH_S_TASK_RUNNING ||
            task_a.context.frame.sepc != UINT64_C(0x1004))
                return 9;

        trap = make_breakpoint(ARCH_S_TASK_SYSCALL_YIELD, 0x2000U,
                               (uintptr_t)(stack_b + 512U));
        selected = s_trap_handler(&trap);
        if (selected != &task_a.context.frame ||
            task_a.state != ARCH_S_TASK_RUNNING ||
            task_b.state != ARCH_S_TASK_READY ||
            task_b.context.frame.sepc != UINT64_C(0x2004))
                return 10;

        /* A yields, B exits, then A exits: no runnable frame remains. */
        trap = make_breakpoint(ARCH_S_TASK_SYSCALL_YIELD, 0x1004U,
                               (uintptr_t)(stack_a + 512U));
        selected = s_trap_handler(&trap);
        if (selected != &task_b.context.frame)
                return 11;

        trap = make_breakpoint(ARCH_S_TASK_SYSCALL_EXIT, 0x2004U,
                               (uintptr_t)(stack_b + 512U));
        selected = s_trap_handler(&trap);
        if (selected != &task_a.context.frame ||
            task_b.state != ARCH_S_TASK_DEAD ||
            arch_s_trap_task_context_frame(&task_b.context) != NULL)
                return 12;

        trap = make_breakpoint(ARCH_S_TASK_SYSCALL_EXIT, 0x1008U,
                               (uintptr_t)(stack_a + 512U));
        selected = s_trap_handler(&trap);
        if (selected != &task_idle.context.frame ||
            task_a.state != ARCH_S_TASK_DEAD ||
            task_idle.state != ARCH_S_TASK_IDLE_RUNNING ||
            arch_s_trap_task_context_frame(&task_a.context) != NULL)
                return 13;

        trap = make_breakpoint(ARCH_S_TASK_SYSCALL_YIELD, 0x3000U,
                               (uintptr_t)(stack_idle + 512U));
        selected = s_trap_handler(&trap);
        if (selected != &task_idle.context.frame ||
            task_idle.state != ARCH_S_TASK_IDLE_RUNNING ||
            task_idle.context.frame.sepc != UINT64_C(0x3004))
                return 14;

        trap = make_timer_interrupt(0x5000U, (uintptr_t)(stack_idle + 512U));
        if (s_trap_handler(&trap) != &trap || mock_timer_stops != 1U)
                return 19;

        if (arch_s_scheduler_context_switch_count() < 6U ||
            arch_s_scheduler_max_decision_ticks() == 0U ||
            arch_s_scheduler_total_decision_ticks() == 0U ||
            arch_s_scheduler_decision_count() == 0U)
                return 22;

        puts("HOST S-TASK SCHEDULER TEST: PASS init=PASS timer-preemption=PASS runtime-accounting=PASS dispatch-counts=PASS context-switch-counts=PASS cooperative-yield=PASS exit=PASS idle-fallback=PASS");
        return 0;
}
