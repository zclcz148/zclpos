    .section .text.trap.s,"ax"
    .align 4

    .equ S_TRAP_FRAME_SIZE, 288

    .globl s_trap_entry
    .type s_trap_entry, @function
s_trap_entry:
    /* sscratch holds this hart's S-mode trap-stack top. */
    csrrw sp, sscratch, sp
    beqz  sp, .Ls_trap_fatal    /* zero sscratch means nested/uninitialized */
    addi  sp, sp, -S_TRAP_FRAME_SIZE

    /* Save the complete integer register file. x[0] is a fixed zero slot. */
    sd zero,   0(sp)
    sd ra,     8(sp)
    sd t0,    40(sp)
    csrr t0, sscratch
    sd t0,    16(sp)             /* interrupted sp */
    csrw sscratch, zero          /* nested synchronous traps fail-stop */
    sd gp,    24(sp)
    sd tp,    32(sp)
    sd t1,    48(sp)
    sd t2,    56(sp)
    sd s0,    64(sp)
    sd s1,    72(sp)
    sd a0,    80(sp)
    sd a1,    88(sp)
    sd a2,    96(sp)
    sd a3,   104(sp)
    sd a4,   112(sp)
    sd a5,   120(sp)
    sd a6,   128(sp)
    sd a7,   136(sp)
    sd s2,   144(sp)
    sd s3,   152(sp)
    sd s4,   160(sp)
    sd s5,   168(sp)
    sd s6,   176(sp)
    sd s7,   184(sp)
    sd s8,   192(sp)
    sd s9,   200(sp)
    sd s10,  208(sp)
    sd s11,  216(sp)
    sd t3,   224(sp)
    sd t4,   232(sp)
    sd t5,   240(sp)
    sd t6,   248(sp)

    csrr t0, sepc
    sd t0,   256(sp)
    csrr t0, sstatus
    sd t0,   264(sp)
    csrr t0, scause
    sd t0,   272(sp)
    csrr t0, stval
    sd t0,   280(sp)

    /*
     * Keep the trap-stack top in s0 across the C call (callee-saved by the
     * RISC-V psABI). The handler may return a different, valid frame.
     */
    mv   s0, sp
    addi s0, s0, S_TRAP_FRAME_SIZE
    mv   a0, sp
    call s_trap_handler
    beqz a0, .Ls_trap_fatal
    mv   sp, a0

.Ls_trap_restore:
    /* Restore supervisor return state before restoring the GPRs. */
    ld t0, 256(sp)
    csrw sepc, t0
    ld t0, 264(sp)
    csrw sstatus, t0

    ld ra,    8(sp)
    ld gp,   24(sp)
    ld tp,   32(sp)
    ld t1,   48(sp)
    ld t2,   56(sp)
    ld s1,   72(sp)
    ld a0,   80(sp)
    ld a1,   88(sp)
    ld a2,   96(sp)
    ld a3,  104(sp)
    ld a4,  112(sp)
    ld a5,  120(sp)
    ld a6,  128(sp)
    ld a7,  136(sp)
    ld s2,  144(sp)
    ld s3,  152(sp)
    ld s4,  160(sp)
    ld s5,  168(sp)
    ld s6,  176(sp)
    ld s7,  184(sp)
    ld s8,  192(sp)
    ld s9,  200(sp)
    ld s10, 208(sp)
    ld s11, 216(sp)
    ld t3,  224(sp)
    ld t4,  232(sp)
    ld t5,  240(sp)
    ld t6,  248(sp)

    /* Re-arm sscratch only after the handler and frame restore are complete. */
    mv t0, s0                    /* preserve trap-stack top temporarily */
    ld s0,  64(sp)
    csrw sscratch, t0
    ld t0,  40(sp)
    ld sp,   16(sp)              /* interrupted/selected context sp */
    sret

.Ls_trap_fatal:
    /* A null frame is an internal ABI violation; remain with SIE disabled. */
    wfi
    j .Ls_trap_fatal
    .size s_trap_entry, .-s_trap_entry

    .globl arch_s_trap_init
    .type arch_s_trap_init, @function
arch_s_trap_init:
    csrci sstatus, 2             /* close the interrupt window first */
    la   t0, s_trap_entry
    csrw stvec, t0               /* direct mode; entry is 16-byte aligned */
    csrw sscratch, a0            /* per-hart trap-stack top */
    ret
    .size arch_s_trap_init, .-arch_s_trap_init

    .globl arch_s_trap_start_first_task
    .type arch_s_trap_start_first_task, @function
arch_s_trap_start_first_task:
    /* Called from S-mode after arch_s_trap_init(), with a task-owned frame. */
    csrci sstatus, 2             /* keep interrupts disabled until sret */
    beqz a0, .Ls_trap_fatal
    andi t0, a0, 15
    bnez t0, .Ls_trap_fatal     /* selected frame must be 16-byte aligned */
    csrr s0, sscratch            /* recover this hart's trap-stack top */
    beqz s0, .Ls_trap_fatal
    andi t0, s0, 15
    bnez t0, .Ls_trap_fatal
    mv   sp, a0
    j    .Ls_trap_restore       /* common GPR/CSR restore and sret path */
    .size arch_s_trap_start_first_task, .-arch_s_trap_start_first_task
