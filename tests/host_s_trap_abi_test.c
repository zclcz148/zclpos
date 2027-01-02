#include "arch/trap.h"

#include <stdio.h>

int main(void)
{
    const uintptr_t entry = (uintptr_t)UINT64_C(0x80200000);
    const uintptr_t stack_top = (uintptr_t)UINT64_C(0x80400000);
    const uintptr_t argument = (uintptr_t)UINT64_C(0x1234);
    const uintptr_t return_trampoline = (uintptr_t)UINT64_C(0x80201000);
    _Alignas(ARCH_S_TRAP_FRAME_ALIGNMENT) ArchSTrapFrame live = { 0 };
    ArchSTrapTaskContext task_context = { 0 };

    if (live.x[0] != 0U || sizeof(live) != ARCH_S_TRAP_FRAME_SIZE)
        return 1;
    arch_s_trap_task_context_init(&task_context);
    if (arch_s_trap_task_context_frame(&task_context) != NULL)
        return 2;

    if (!arch_s_trap_task_context_init_entry(&task_context,
                                             entry,
                                             stack_top,
                                             argument,
                                             return_trampoline))
        return 3;
    ArchSTrapFrame* first_run = arch_s_trap_task_context_frame(&task_context);
    if (first_run == NULL || first_run->sepc != (uint64_t)entry ||
        first_run->x[1] != (uint64_t)return_trampoline ||
        first_run->x[2] != (uint64_t)stack_top ||
        first_run->x[10] != (uint64_t)argument ||
        first_run->sstatus != ARCH_S_INITIAL_STATUS ||
        first_run->scause != 0U || first_run->stval != 0U)
        return 4;
    for (size_t i = 0; i < 32U; ++i) {
        if (i != 1U && i != 2U && i != 10U && first_run->x[i] != 0U)
            return 5;
    }

    if (arch_s_trap_task_context_init_entry(&task_context,
                                            0U,
                                            stack_top,
                                            argument,
                                            return_trampoline) ||
        arch_s_trap_task_context_frame(&task_context) != NULL)
        return 6;
    if (arch_s_trap_task_context_init_entry(&task_context,
                                            entry,
                                            stack_top + 8U,
                                            argument,
                                            return_trampoline) ||
        arch_s_trap_task_context_init_entry(&task_context,
                                            entry,
                                            stack_top,
                                            argument,
                                            return_trampoline + 1U))
        return 7;
    if (!arch_s_trap_task_context_init_entry(&task_context,
                                             entry,
                                             stack_top,
                                             argument,
                                             return_trampoline))
        return 8;

    live.x[0] = UINT64_C(0xffffffffffffffff); /* x0 is normalized on save. */
    live.x[1] = UINT64_C(0x1122334455667788);
    live.x[2] = UINT64_C(0x80001000);
    live.sepc = UINT64_C(0x80200000);
    live.sstatus = UINT64_C(0x20);
    live.scause = 5;
    live.stval = UINT64_C(0xdeadbeef);

    if (!arch_s_trap_task_context_save(&task_context, &live))
        return 9;
    ArchSTrapFrame* saved = arch_s_trap_task_context_frame(&task_context);
    if (saved == NULL || saved == &live ||
        ((uintptr_t)saved & (uintptr_t)15U) != 0U)
        return 10;
    if (saved->x[0] != 0U || saved->x[1] != live.x[1] ||
        saved->x[2] != live.x[2] || saved->sepc != live.sepc ||
        saved->sstatus != live.sstatus || saved->scause != live.scause ||
        saved->stval != live.stval)
        return 11;

    /* Mutating the trap-stack frame must not mutate task-owned state. */
    live.x[1] = 0;
    if (saved->x[1] != UINT64_C(0x1122334455667788))
        return 12;

    arch_s_trap_task_context_invalidate(&task_context);
    if (arch_s_trap_task_context_frame(&task_context) != NULL)
        return 13;
    if (arch_s_trap_task_context_save(NULL, &live) ||
        arch_s_trap_task_context_save(&task_context, NULL) ||
        arch_s_trap_task_context_frame(NULL) != NULL)
        return 14;

    /* Unhandled traps are fail-stop; they must not silently sret. */
    if (s_trap_handler(NULL) != NULL)
        return 15;
    live.scause = 5;
    if (s_trap_handler(&live) != NULL)
        return 16;
    live.scause = ARCH_S_TRAP_INTERRUPT_BIT | UINT64_C(5);
    if (s_trap_handler(&live) != NULL)
        return 17;

    puts(
        "HOST S-TRAP ABI TEST: PASS first-run-frame=PASS task-owned-copy=PASS lifecycle=PASS dispatch-fail-stop=PASS");
    return 0;
}
