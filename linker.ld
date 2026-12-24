OUTPUT_ARCH(riscv)
ENTRY(_start)
SECTIONS
{
    . = 0x80000000;
    __kernel_start = .;
    __kernel_image_start = .;

    .text : {
        . = ALIGN(4096);
        __text_start = .;
        *(.text.entry) *(.text .text.*)
        . = ALIGN(4096);
        __text_end = .;
    }

    .rodata : {
        . = ALIGN(4096);
        __rodata_start = .;
        *(.rodata .rodata.*)
        . = ALIGN(4096);
        __rodata_end = .;
    }

    .data : {
        . = ALIGN(4096);
        __data_start = .;
        *(.data .data.*) *(.sdata .sdata.*)
        . = ALIGN(4096);
        __data_end = .;
    }

    .bss : {
        . = ALIGN(4096);
        __bss_start = .;
        *(.bss.stack) *(.bss .bss.*) *(.sbss .sbss.*) *(COMMON)
        . = ALIGN(4096);
        __bss_end = .;
    }

    . = ALIGN(4096);
    __kernel_end = .;
    __kernel_image_end = .;

    ASSERT((__text_start & 0xfff) == 0, "text start is not page aligned")
    ASSERT((__text_end & 0xfff) == 0, "text end is not page aligned")
    ASSERT((__rodata_start & 0xfff) == 0, "rodata start is not page aligned")
    ASSERT((__rodata_end & 0xfff) == 0, "rodata end is not page aligned")
    ASSERT((__data_start & 0xfff) == 0, "data start is not page aligned")
    ASSERT((__data_end & 0xfff) == 0, "data end is not page aligned")
    ASSERT((__bss_start & 0xfff) == 0, "bss start is not page aligned")
    ASSERT((__bss_end & 0xfff) == 0, "bss end is not page aligned")
    ASSERT((__kernel_end & 0xfff) == 0, "kernel end is not page aligned")
}
