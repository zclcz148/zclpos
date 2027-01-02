#include "arch/trap.h"

/*
 * No S-mode device or scheduler policy is installed yet. Weak defaults make
 * every unhandled trap fail-stop instead of returning to a faulting context.
 * A later S-mode runtime may provide strong, policy-specific implementations.
 */
__attribute__((weak)) ArchSTrapFrame*
arch_s_trap_handle_interrupt(ArchSTrapFrame* frame)
{
        (void)frame;
        return NULL;
}

__attribute__((weak)) ArchSTrapFrame*
arch_s_trap_handle_exception(ArchSTrapFrame* frame)
{
        (void)frame;
        return NULL;
}

static bool is_frame_aligned(const void* pointer)
{
        return pointer != NULL && (((uintptr_t)pointer &
                                    (ARCH_S_TRAP_FRAME_ALIGNMENT - 1U)) == 0U);
}

static bool is_context_aligned(const ArchSTrapTaskContext* context)
{
        return context != NULL &&
               (((uintptr_t)context & (_Alignof(ArchSTrapTaskContext) - 1U)) ==
                0U);
}

ArchSTrapFrame* s_trap_handler(ArchSTrapFrame* frame)
{
        if (!is_frame_aligned(frame))
                return NULL;

        ArchSTrapFrame* next;
        if ((frame->scause & ARCH_S_TRAP_INTERRUPT_BIT) != 0U)
                next = arch_s_trap_handle_interrupt(frame);
        else
                next = arch_s_trap_handle_exception(frame);

        /* strap.S will restore this pointer directly before executing sret. */
        if (!is_frame_aligned(next))
                return NULL;
        return next;
}

void arch_s_trap_task_context_init(ArchSTrapTaskContext* context)
{
        if (!is_context_aligned(context))
                return;
        context->valid = false;
}

void arch_s_trap_task_context_invalidate(ArchSTrapTaskContext* context)
{
        if (!is_context_aligned(context))
                return;
        context->valid = false;
}

bool arch_s_trap_task_context_init_entry(ArchSTrapTaskContext* context,
                                         uintptr_t entry_pc,
                                         uintptr_t stack_top,
                                         uintptr_t argument,
                                         uintptr_t return_trampoline)
{
        if (!is_context_aligned(context))
                return false;

        context->valid = false;
        if (entry_pc == 0U || (entry_pc & 1U) != 0U || stack_top == 0U ||
            (stack_top & (ARCH_S_TRAP_FRAME_ALIGNMENT - 1U)) != 0U ||
            return_trampoline == 0U || (return_trampoline & 1U) != 0U)
                return false;

        for (size_t i = 0; i < 32U; ++i)
                context->frame.x[i] = 0U;
        context->frame.x[1] = (uint64_t)return_trampoline;
        context->frame.x[2] = (uint64_t)stack_top;
        context->frame.x[10] = (uint64_t)argument;
        context->frame.sepc = (uint64_t)entry_pc;
        context->frame.sstatus = ARCH_S_INITIAL_STATUS;
        context->frame.scause = 0U;
        context->frame.stval = 0U;
        context->valid = true;
        return true;
}

bool arch_s_trap_task_context_save(ArchSTrapTaskContext* context,
                                   const ArchSTrapFrame* frame)
{
        if (!is_context_aligned(context) || !is_frame_aligned(frame))
                return false;

        context->valid = false;
        context->frame.x[0] = 0U;
        for (size_t i = 1; i < 32U; ++i)
                context->frame.x[i] = frame->x[i];
        context->frame.sepc = frame->sepc;
        context->frame.sstatus = frame->sstatus;
        context->frame.scause = frame->scause;
        context->frame.stval = frame->stval;
        context->valid = true;
        return true;
}

ArchSTrapFrame* arch_s_trap_task_context_frame(ArchSTrapTaskContext* context)
{
        if (!is_context_aligned(context) || !context->valid)
                return NULL;
        return &context->frame;
}
