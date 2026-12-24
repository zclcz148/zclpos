    .section .text.vm_transition, "ax"
    .align 4

    .globl s_mode_sv39_activate
    .type s_mode_sv39_activate, @function
/*
 * a0 = prepared SATP value
 * a1 = high-half address of s_mode_sv39_high_entry
 * a2 = high-half boot-stack top
 * a3 = high-half s_trap_entry
 * a4 = high-half trap-stack top
 *
 * The caller has preflighted every mapping and kept SIE clear. The identity
 * mapping remains installed so this routine can execute through the SATP
 * write and local translation fence before jumping to the high alias.
 */
s_mode_sv39_activate:
    csrci   sstatus, 2
    sfence.vma zero, zero
    csrw    satp, a0
    sfence.vma zero, zero
    csrw    stvec, a3
    csrw    sscratch, a4
    mv      sp, a2
    jr      a1
    .size s_mode_sv39_activate, .-s_mode_sv39_activate
