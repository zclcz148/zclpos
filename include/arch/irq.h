#ifndef ZCLPOS_ARCH_IRQ_H
#define ZCLPOS_ARCH_IRQ_H

#include <stdint.h>

/* Saved global-interrupt-enable state; valid only on the current hart. */
typedef uintptr_t ArchIrqState;

ArchIrqState arch_irq_save(void);
void arch_irq_restore(ArchIrqState state);

#endif
