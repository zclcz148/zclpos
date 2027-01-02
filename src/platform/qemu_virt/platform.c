#include "platform.h"

#include <stdint.h>

#include "boot_vm.h"

/* QEMU virt / -bios none M-mode backend. Keep all device addresses here. */
#if defined(ZCLPOS_PRIVILEGE_S)
#error "QEMU virt S-mode clock/console backend is not implemented yet"
#endif
#define QEMU_VIRT_UART0_PHYS    ((uintptr_t)UINT64_C(0x10000000))
#define QEMU_VIRT_MTIMECMP_PHYS ((uintptr_t)UINT64_C(0x02004000))
#define QEMU_VIRT_MTIME_PHYS    ((uintptr_t)UINT64_C(0x0200bff8))
#define QEMU_VIRT_TIMEBASE_HZ   UINT64_C(10000000)

static const BootVmMmioRegion qemu_virt_mmio_regions[] = {
        {
                .physical_base = (uintptr_t)UINT64_C(0x02000000),
                .virtual_offset = UINT64_C(0x00000000),
                .size = UINT64_C(0x00010000),
                .page_size = SV39_PAGE_4K,
        },
        {
                .physical_base = (uintptr_t)UINT64_C(0x0c000000),
                .virtual_offset = UINT64_C(0x01000000),
                .size = UINT64_C(0x00600000),
                .page_size = SV39_PAGE_2M,
        },
        {
                .physical_base = (uintptr_t)UINT64_C(0x10000000),
                .virtual_offset = UINT64_C(0x02000000),
                .size = UINT64_C(0x00001000),
                .page_size = SV39_PAGE_4K,
        },
        {
                .physical_base = (uintptr_t)UINT64_C(0x10001000),
                .virtual_offset = UINT64_C(0x03000000),
                .size = UINT64_C(0x00008000),
                .page_size = SV39_PAGE_4K,
        },
};

static const BootVmPlatform qemu_virt_boot_vm = {
        .mmio_regions = qemu_virt_mmio_regions,
        .mmio_region_count = sizeof(qemu_virt_mmio_regions) /
                             sizeof(qemu_virt_mmio_regions[0]),
};

void platform_console_putc(uint8_t character)
{
        volatile uint8_t* const uart = (volatile uint8_t*)QEMU_VIRT_UART0_PHYS;
        *uart = character;
}

uint64_t platform_clocksource_read(void)
{
        volatile const uint64_t* const mtime =
                (volatile const uint64_t*)QEMU_VIRT_MTIME_PHYS;
        return *mtime;
}

int platform_clockevent_set_deadline(uint64_t absolute_ticks)
{
        volatile uint64_t* const mtimecmp =
                (volatile uint64_t*)QEMU_VIRT_MTIMECMP_PHYS;
        *mtimecmp = absolute_ticks;
        return 0;
}

uint64_t platform_timebase_frequency(void)
{
        return QEMU_VIRT_TIMEBASE_HZ;
}

const BootVmPlatform* platform_boot_vm_descriptor(void)
{
        return &qemu_virt_boot_vm;
}
