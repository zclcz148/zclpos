    .section .text
    .align 1
    .globl test_illegal_instruction16
    .globl exception_probe_fault_pc16
    .globl exception_probe_resume_pc16
    .type test_illegal_instruction16, @function

/* The C extension defines a 16-bit all-zero instruction as illegal. */
test_illegal_instruction16:
exception_probe_fault_pc16:
    .2byte 0x0000
exception_probe_resume_pc16:
    ret
    .size test_illegal_instruction16, .-test_illegal_instruction16

    .align 2
    .globl test_load_access_fault
    .globl exception_probe_load_fault_pc
    .globl exception_probe_load_resume_pc
    .type test_load_access_fault, @function
/* Deliberately access an unmapped high physical address in QEMU virt. */
test_load_access_fault:
    li t0, -4096
exception_probe_load_fault_pc:
    ld t1, 0(t0)
exception_probe_load_resume_pc:
    ret
    .size test_load_access_fault, .-test_load_access_fault

    .align 2
    .globl test_store_access_fault
    .globl exception_probe_store_fault_pc
    .globl exception_probe_store_resume_pc
    .type test_store_access_fault, @function
/* Deliberately store to the same unmapped address; expect store access fault. */
test_store_access_fault:
    li t0, -4096
exception_probe_store_fault_pc:
    sd zero, 0(t0)
exception_probe_store_resume_pc:
    ret
    .size test_store_access_fault, .-test_store_access_fault
