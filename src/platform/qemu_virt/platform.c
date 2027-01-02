#include "platform.h"

#include "types.h"

#include "boot_vm.h"

/* QEMU virt / -bios none M-mode backend. Keep all device addresses here. */
#if defined(ZCLPOS_PRIVILEGE_S)
#error "QEMU virt S-mode clock/console backend is not implemented yet"
#endif
#define QEMU_VIRT_UART0_PHYS    ((usize)u64_c(0x10000000))
#define QEMU_VIRT_MTIMECMP_PHYS ((usize)u64_c(0x02004000))
#define QEMU_VIRT_MTIME_PHYS    ((usize)u64_c(0x0200bff8))
#define QEMU_VIRT_TIMEBASE_HZ   u64_c(10000000)

static const BootVmMmioRegion qemu_virt_mmio_regions[] = {
    {
        .physical_base  = (usize)u64_c(0x02000000),
        .virtual_offset = u64_c(0x00000000),
        .size           = u64_c(0x00010000),
        .page_size      = SV39_PAGE_4K,
    },
    {
        .physical_base  = (usize)u64_c(0x0c000000),
        .virtual_offset = u64_c(0x01000000),
        .size           = u64_c(0x00600000),
        .page_size      = SV39_PAGE_2M,
    },
    {
        .physical_base  = (usize)u64_c(0x10000000),
        .virtual_offset = u64_c(0x02000000),
        .size           = u64_c(0x00001000),
        .page_size      = SV39_PAGE_4K,
    },
    {
        .physical_base  = (usize)u64_c(0x10001000),
        .virtual_offset = u64_c(0x03000000),
        .size           = u64_c(0x00008000),
        .page_size      = SV39_PAGE_4K,
    },
};

static const BootVmPlatform qemu_virt_boot_vm = {
    .mmio_regions = qemu_virt_mmio_regions,
    .mmio_region_count =
        sizeof(qemu_virt_mmio_regions) / sizeof(qemu_virt_mmio_regions[0]),
};

void
platform_console_putc(u8 character)
{
    volatile u8* const uart = (volatile u8*)QEMU_VIRT_UART0_PHYS;
    *uart                   = character;
}

u64
platform_clocksource_read(void)
{
    volatile const u64* const mtime = (volatile const u64*)QEMU_VIRT_MTIME_PHYS;
    return *mtime;
}

int
platform_clockevent_set_deadline(u64 absolute_ticks)
{
    volatile u64* const mtimecmp = (volatile u64*)QEMU_VIRT_MTIMECMP_PHYS;
    *mtimecmp                    = absolute_ticks;
    return 0;
}

u64
platform_timebase_frequency(void)
{
    return QEMU_VIRT_TIMEBASE_HZ;
}

const BootVmPlatform*
platform_boot_vm_descriptor(void)
{
    return &qemu_virt_boot_vm;
}
