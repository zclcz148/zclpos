    .section .text.entry, "ax"
    .align  4
    .globl  _s_mode_start
    .type   _s_mode_start, @function
_s_mode_start:
    /* OpenSBI payload ABI: a0=hartid, a1=DTB physical address. */
    mv      s0, a0
    mv      s1, a1

    /* This first runtime is deliberately single-hart (QEMU hart 0 only). */
    bnez    s0, .Lpark_hart
    csrci   sstatus, 2           /* keep S-mode interrupts disabled */

    /* OpenSBI must hand off with address translation in Bare mode. */
    csrr    t0, satp
    srli    t0, t0, 60           /* RV64 satp.MODE */
    bnez    t0, .Lpark_hart

    /* Establish a private boot stack before touching memory from C. */
    la      sp, __s_mode_boot_stack_top

    /* Clear the complete BSS, including task stacks and the S trap stack. */
    la      t0, __s_mode_bss_start
    la      t1, __s_mode_bss_end
.Lclear_bss:
    bgeu    t0, t1, .Lbss_done
    sd      zero, 0(t0)
    addi    t0, t0, 8
    j       .Lclear_bss

.Lbss_done:
    mv      a0, s0
    mv      a1, s1
    call    s_mode_main

.Lpark_hart:
    csrci   sstatus, 2
    wfi
    j       .Lpark_hart
    .size   _s_mode_start, .-_s_mode_start

    .section .bss.stack, "aw", @nobits
    .align  12
    .globl  __s_mode_boot_stack_bottom
__s_mode_boot_stack_bottom:
    .space  16384
    .globl  __s_mode_boot_stack_top
__s_mode_boot_stack_top:
