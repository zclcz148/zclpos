#include "arch/trap.h"

#include <stdio.h>

static unsigned int interrupt_calls;
static unsigned int exception_calls;
static _Alignas(ARCH_S_TRAP_FRAME_ALIGNMENT) ArchSTrapFrame selected_frame;

ArchSTrapFrame* arch_s_trap_handle_interrupt(ArchSTrapFrame* frame)
{
        ++interrupt_calls;
        if (frame->scause == (ARCH_S_TRAP_INTERRUPT_BIT | UINT64_C(5)))
                return &selected_frame; /* Simulate scheduler selecting another task. */
        if (frame->scause == (ARCH_S_TRAP_INTERRUPT_BIT | UINT64_C(7)))
                return (ArchSTrapFrame*)((uintptr_t)frame + sizeof(uint64_t));
        return frame;
}

ArchSTrapFrame* arch_s_trap_handle_exception(ArchSTrapFrame* frame)
{
        ++exception_calls;
        return frame;
}

int main(void)
{
        _Alignas(ARCH_S_TRAP_FRAME_ALIGNMENT) ArchSTrapFrame frame = { 0 };

        frame.scause = ARCH_S_TRAP_INTERRUPT_BIT | UINT64_C(5);
        if (s_trap_handler(&frame) != &selected_frame ||
            interrupt_calls != 1U || exception_calls != 0U)
                return 1;

        frame.scause = UINT64_C(8);
        if (s_trap_handler(&frame) != &frame || interrupt_calls != 1U ||
            exception_calls != 1U)
                return 2;

        /* An unaligned selected frame must never reach the assembly epilogue. */
        frame.scause = ARCH_S_TRAP_INTERRUPT_BIT | UINT64_C(7);
        if (s_trap_handler(&frame) != NULL)
                return 3;
        puts("HOST S-TRAP DISPATCH TEST: PASS interrupt=PASS exception=PASS alternate-frame-selection=PASS");
        return 0;
}
