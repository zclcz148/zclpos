#include "arch/irq.h"

/*
 * Select the privilege-level interrupt-enable bit at build time.  The current
 * QEMU target remains M-mode; an S-mode image must explicitly select S-mode.
 */
#if defined(ZCLPOS_PRIVILEGE_M) && defined(ZCLPOS_PRIVILEGE_S)
#error "Select exactly one RISC-V privilege level"
#endif

#if defined(ZCLPOS_PRIVILEGE_S)
#define ARCH_STATUS_CSR "sstatus"
#define ARCH_GLOBAL_IE  ((uintptr_t)2U)
#else
/* Default to M-mode for compatibility with existing out-of-tree builds. */
#define ARCH_STATUS_CSR "mstatus"
#define ARCH_GLOBAL_IE  ((uintptr_t)8U)
#endif

ArchIrqState arch_irq_save(void)
{
#if defined(__riscv)
        uintptr_t previous;
        const uintptr_t mask = ARCH_GLOBAL_IE;
        __asm__ volatile("csrrc %0, " ARCH_STATUS_CSR ", %1"
                         : "=r"(previous)
                         : "r"(mask)
                         : "memory");
        return previous & mask;
#else
        return 0;
#endif
}

void arch_irq_restore(ArchIrqState state)
{
#if defined(__riscv)
        if ((state & ARCH_GLOBAL_IE) != 0U) {
                const uintptr_t mask = ARCH_GLOBAL_IE;
                __asm__ volatile("csrs " ARCH_STATUS_CSR ", %0" ::"r"(mask)
                                 : "memory");
        }
#else
        (void)state;
#endif
}
