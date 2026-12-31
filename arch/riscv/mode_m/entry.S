    .section .text.entry
    .globl _start
_start:
    mv   s0, a1                 /* QEMU RISC-V boot ABI: a1 = FDT pointer */
    la   t0, __bss_start        /* 一、把 .bss 区间逐 8 字节写零 */
    la   t1, __bss_end
1:  bgeu t0, t1, 2f
    sd   zero, 0(t0)
    addi t0, t0, 8
    j    1b
2:
    la   sp, stack_top          /* 二、设置栈指针 */
    mv   a0, s0                 /* kernel_main(fdt_blob) */
    call kernel_main            /* 三、进入 C 世界 */
3:  j    3b

    .section .bss.stack
    .align 12
stack_bottom:
    .space 16384
stack_top: