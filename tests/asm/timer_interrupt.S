    .section .text
    .align 4
    .globl test_interrupt_saved
    .type test_interrupt_saved, @function

/*
 * Test caller-saved GPR preservation across real machine-timer preemption.
 * a0 = task id (0 or 1), a1 = required preemptions for this task
 * Returns a0=1 on success, 0 on timeout, 2..17 for a GPR mismatch.
 *
 * All caller-saved registers (ra, t0-t6, a0-a7) hold distinct sentinels
 * while this routine waits for the requested timer interrupts attributed to this
 * task. s0-s4 are scratch registers and are saved/restored per the ABI.
 * Timeout uses QEMU virt MTIME (10 MHz): 120 seconds maximum.
 */
test_interrupt_saved:
    addi sp, sp, -48
    sd   ra,  0(sp)
    sd   s0,  8(sp)
    sd   s1, 16(sp)
    sd   s2, 24(sp)
    sd   s3, 32(sp)
    sd   s4, 40(sp)

    /* Keep requested count in a callee-saved scratch register. */
    mv   s4, a1

    /* Locate timer_preemptions[task_id] before loading the sentinels. */
    la   s0, timer_preemptions
    slli t0, a0, 3
    add  s0, s0, t0

    li   ra,  0x600
    li   t0,  0x601
    li   t1,  0x602
    li   t2,  0x603
    li   a0,  0x604
    li   a1,  0x605
    li   a2,  0x606
    li   a3,  0x607
    li   a4,  0x608
    li   a5,  0x609
    li   a6,  0x60a
    li   a7,  0x60b
    li   t3,  0x60c
    li   t4,  0x60d
    li   t5,  0x60e
    li   t6,  0x60f

    /* Snapshot after all sentinels are live: earlier ticks do not count. */
    ld   s1, 0(s0)
    mv   s3, s4

    /* Absolute MTIME deadline: 120 seconds at QEMU virt's 10 MHz clock. */
    li   s2, 0x0200bff8
    ld   s2, 0(s2)
    li   s4, 1200000000
    add  s4, s4, s2

.Lwait_for_required_ticks:
    ld   s2, 0(s0)
    sub  s2, s2, s1
    bgeu s2, s3, .Lcheck_registers

    /* Do not touch any caller-saved sentinel while waiting. */
    li   s2, 0x0200bff8
    ld   s2, 0(s2)
    bltu s2, s4, .Lwait_for_required_ticks
    j    .Lfail_timeout

.Lcheck_registers:
    li   s2, 0x600
    bne  ra, s2, .Lfail_ra
    li   s2, 0x601
    bne  t0, s2, .Lfail_t0
    li   s2, 0x602
    bne  t1, s2, .Lfail_t1
    li   s2, 0x603
    bne  t2, s2, .Lfail_t2
    li   s2, 0x604
    bne  a0, s2, .Lfail_a0
    li   s2, 0x605
    bne  a1, s2, .Lfail_a1
    li   s2, 0x606
    bne  a2, s2, .Lfail_a2
    li   s2, 0x607
    bne  a3, s2, .Lfail_a3
    li   s2, 0x608
    bne  a4, s2, .Lfail_a4
    li   s2, 0x609
    bne  a5, s2, .Lfail_a5
    li   s2, 0x60a
    bne  a6, s2, .Lfail_a6
    li   s2, 0x60b
    bne  a7, s2, .Lfail_a7
    li   s2, 0x60c
    bne  t3, s2, .Lfail_t3
    li   s2, 0x60d
    bne  t4, s2, .Lfail_t4
    li   s2, 0x60e
    bne  t5, s2, .Lfail_t5
    li   s2, 0x60f
    bne  t6, s2, .Lfail_t6
    li   a0, 1
    j    .Lrestore

.Lfail_timeout:
    li   a0, 0
    j    .Lrestore
.Lfail_ra:
    li   a0, 2
    j    .Lrestore
.Lfail_t0:
    li   a0, 3
    j    .Lrestore
.Lfail_t1:
    li   a0, 4
    j    .Lrestore
.Lfail_t2:
    li   a0, 5
    j    .Lrestore
.Lfail_a0:
    li   a0, 6
    j    .Lrestore
.Lfail_a1:
    li   a0, 7
    j    .Lrestore
.Lfail_a2:
    li   a0, 8
    j    .Lrestore
.Lfail_a3:
    li   a0, 9
    j    .Lrestore
.Lfail_a4:
    li   a0, 10
    j    .Lrestore
.Lfail_a5:
    li   a0, 11
    j    .Lrestore
.Lfail_a6:
    li   a0, 12
    j    .Lrestore
.Lfail_a7:
    li   a0, 13
    j    .Lrestore
.Lfail_t3:
    li   a0, 14
    j    .Lrestore
.Lfail_t4:
    li   a0, 15
    j    .Lrestore
.Lfail_t5:
    li   a0, 16
    j    .Lrestore
.Lfail_t6:
    li   a0, 17
    j    .Lrestore
.Lrestore:
    ld   ra,  0(sp)
    ld   s0,  8(sp)
    ld   s1, 16(sp)
    ld   s2, 24(sp)
    ld   s3, 32(sp)
    ld   s4, 40(sp)
    addi sp, sp, 48
    ret
    .size test_interrupt_saved, .-test_interrupt_saved
