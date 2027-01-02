#ifndef ZCLPOS_ARCH_TRAP_H
#define ZCLPOS_ARCH_TRAP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * S-mode trap frame. x[n] stores architectural integer register xN; x[0]
 * is always zero. The layout is an assembly/C ABI and must remain 16-byte
 * aligned in size.
 */
typedef struct {
        uint64_t x[32];
        uint64_t sepc;
        uint64_t sstatus;
        uint64_t scause;
        uint64_t stval;
} ArchSTrapFrame;

#define ARCH_S_TRAP_FRAME_SIZE      288U
#define ARCH_S_TRAP_FRAME_ALIGNMENT 16U
#define ARCH_S_TRAP_INTERRUPT_BIT   (UINT64_C(1) << 63)
#define ARCH_S_STATUS_SPIE          (UINT64_C(1) << 5)
#define ARCH_S_STATUS_SPP           (UINT64_C(1) << 8)
#define ARCH_S_INITIAL_STATUS       ARCH_S_STATUS_SPP

_Static_assert(sizeof(ArchSTrapFrame) == ARCH_S_TRAP_FRAME_SIZE,
               "S-mode trap frame size mismatch");
_Static_assert(offsetof(ArchSTrapFrame, x[1]) == 8U,
               "S-mode trap frame ra offset mismatch");
_Static_assert(offsetof(ArchSTrapFrame, x[2]) == 16U,
               "S-mode trap frame sp offset mismatch");
_Static_assert(offsetof(ArchSTrapFrame, x[31]) == 248U,
               "S-mode trap frame t6 offset mismatch");
_Static_assert(offsetof(ArchSTrapFrame, sepc) == 256U,
               "S-mode trap frame sepc offset mismatch");
_Static_assert(offsetof(ArchSTrapFrame, sstatus) == 264U,
               "S-mode trap frame sstatus offset mismatch");
_Static_assert(offsetof(ArchSTrapFrame, scause) == 272U,
               "S-mode trap frame scause offset mismatch");
_Static_assert(offsetof(ArchSTrapFrame, stval) == 280U,
               "S-mode trap frame stval offset mismatch");

/*
 * Persistent task-owned storage for one resumable S-mode execution context.
 * An S-mode TCB embeds exactly one instance by value. It must not be allocated
 * on the per-hart trap stack, shared by two tasks, or moved while runnable.
 * The live frame passed to s_trap_handler() is temporary trap-stack storage;
 * save it here before a scheduler retains it beyond the current trap.
 */
typedef struct {
        _Alignas(ARCH_S_TRAP_FRAME_ALIGNMENT) ArchSTrapFrame frame;
        bool valid;
} ArchSTrapTaskContext;

_Static_assert(offsetof(ArchSTrapTaskContext, frame) == 0U,
               "task-owned S-mode frame must be first");
_Static_assert(_Alignof(ArchSTrapTaskContext) >= 16U,
               "task-owned S-mode frame must be 16-byte aligned");

/* Install the direct-mode S trap vector and its per-hart trap-stack top. */
/*
 * Preconditions: S-mode, nonzero 16-byte-aligned stack top with enough mapped
 * writable space for the frame and maximum handler call depth. This function
 * disables SIE before installing stvec/sscratch and leaves it disabled.
 */
void arch_s_trap_init(uintptr_t trap_stack_top);

/* Start the first S-mode task from its task-owned frame; never returns. */
_Noreturn void arch_s_trap_start_first_task(ArchSTrapFrame* frame);

/*
 * Called by strap.S. Return the frame to restore, or NULL to fail-stop.
 * The returned frame must remain valid and writable until sret completes.
 */
ArchSTrapFrame* s_trap_handler(ArchSTrapFrame* frame);

/*
 * Weak default dispatch hooks fail-stop by returning NULL. A scheduling hook
 * must first save the live frame into the current TCB's task context, then
 * return the selected task's persistent frame. Returning the live frame is
 * valid only for immediate resume. Returned frames must be 16-byte aligned
 * and remain valid through sret. Hooks must keep SIE disabled.
 */
ArchSTrapFrame* arch_s_trap_handle_interrupt(ArchSTrapFrame* frame);
ArchSTrapFrame* arch_s_trap_handle_exception(ArchSTrapFrame* frame);

/*
 * These storage helpers are non-atomic. The S-mode scheduler must serialize
 * initialization, save, invalidation, and frame selection with SIE disabled;
 * the current implementation is single-hart and is not an SMP protocol.
 */
void arch_s_trap_task_context_init(ArchSTrapTaskContext* context);
void arch_s_trap_task_context_invalidate(ArchSTrapTaskContext* context);

/*
 * Construct a first-run S-mode context. stack_top must be 16-byte aligned;
 * entry_pc and return_trampoline must be nonzero and 2-byte aligned. On sret,
 * execution starts in S-mode with SIE disabled, sp=stack_top, a0=argument,
 * and ra=return_trampoline. Interrupts remain disabled until S-mode interrupt
 * delivery and acknowledgement are implemented.
 */
bool arch_s_trap_task_context_init_entry(ArchSTrapTaskContext* context,
                                         uintptr_t entry_pc,
                                         uintptr_t stack_top,
                                         uintptr_t argument,
                                         uintptr_t return_trampoline);

/* Copy a live 16-byte-aligned per-hart trap frame into task-owned storage. */
bool arch_s_trap_task_context_save(ArchSTrapTaskContext* context,
                                   const ArchSTrapFrame* frame);
ArchSTrapFrame* arch_s_trap_task_context_frame(ArchSTrapTaskContext* context);

#endif
