OUTPUT_ARCH(riscv)
ENTRY(_s_mode_start)
SECTIONS
{
    /* QEMU virt + OpenSBI fw_dynamic convention; keep separate from M-mode. */
    . = 0x80200000;
    __s_mode_image_start = .;

    .text : {
        . = ALIGN(16);
        __s_mode_text_start = .;
        KEEP(*(.text.entry))
        *(.text .text.*)
        . = ALIGN(4096);
        __s_mode_text_end = .;
    }

    .rodata : {
        . = ALIGN(4096);
        __s_mode_rodata_start = .;
        *(.rodata .rodata.*)
        . = ALIGN(4096);
        __s_mode_rodata_end = .;
    }

    .data : {
        . = ALIGN(4096);
        __s_mode_data_start = .;
        *(.data .data.*) *(.sdata .sdata.*)
        . = ALIGN(4096);
        __s_mode_data_end = .;
    }

    .bss (NOLOAD) : {
        . = ALIGN(4096);
        __s_mode_bss_start = .;
        *(.bss.stack) *(.bss .bss.*) *(.sbss .sbss.*) *(COMMON)
        . = ALIGN(4096);
        __s_mode_bss_end = .;
    }

    . = ALIGN(4096);
    __s_mode_image_end = .;

    /DISCARD/ : { *(.comment) *(.eh_frame .eh_frame.*) }

    ASSERT((__s_mode_bss_start & 7) == 0, "BSS start must be 8-byte aligned")
    ASSERT((__s_mode_bss_end & 7) == 0, "BSS end must be 8-byte aligned")
    ASSERT((__s_mode_image_end - __s_mode_image_start) < 0x01000000,
           "S-mode QEMU image exceeds 16 MiB bring-up window")
}
