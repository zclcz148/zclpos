#include "boot_vm.h"

#include "memory.h"

#define BOOT_VM_COOKIE       UINT64_C(0x424f4f54564d5350)
#define BOOT_VM_KERNEL_FLAGS (SV39_FLAG_READ | SV39_FLAG_WRITE)
#define BOOT_VM_TEXT_FLAGS   (SV39_FLAG_READ | SV39_FLAG_EXEC)
#define BOOT_VM_RODATA_FLAGS SV39_FLAG_READ
#define BOOT_VM_DATA_FLAGS   BOOT_VM_KERNEL_FLAGS
#define BOOT_VM_MMIO_FLAGS   BOOT_VM_KERNEL_FLAGS

static bool add_u64(uint64_t left, uint64_t right, uint64_t* out)
{
        if (UINT64_MAX - left < right)
                return false;
        *out = left + right;
        return true;
}

static bool kernel_layout_is_valid(const BootVmKernelLayout* kernel)
{
        if (kernel == NULL || kernel->image_start >= kernel->image_end ||
            kernel->image_end - kernel->image_start >
                    VM_LAYOUT_KERNEL_WINDOW_SIZE)
                return false;

        const uintptr_t boundaries[] = {
                kernel->image_start,  kernel->text_start, kernel->text_end,
                kernel->rodata_start, kernel->rodata_end, kernel->data_start,
                kernel->data_end,     kernel->bss_start,  kernel->bss_end,
                kernel->image_end,
        };
        for (size_t i = 0; i < sizeof(boundaries) / sizeof(boundaries[0]);
             ++i) {
                if (!VM_LAYOUT_IS_PAGE_ALIGNED(boundaries[i]))
                        return false;
        }

        return kernel->image_start == kernel->text_start &&
               kernel->text_start <= kernel->text_end &&
               kernel->text_end == kernel->rodata_start &&
               kernel->rodata_start <= kernel->rodata_end &&
               kernel->rodata_end == kernel->data_start &&
               kernel->data_start <= kernel->data_end &&
               kernel->data_end == kernel->bss_start &&
               kernel->bss_start <= kernel->bss_end &&
               kernel->bss_end == kernel->image_end;
}

static uint64_t kernel_section_flags(const BootVmKernelLayout* kernel,
                                     uintptr_t physical_address)
{
        if (physical_address >= kernel->text_start &&
            physical_address < kernel->text_end)
                return BOOT_VM_TEXT_FLAGS;
        if (physical_address >= kernel->rodata_start &&
            physical_address < kernel->rodata_end)
                return BOOT_VM_RODATA_FLAGS;
        if ((physical_address >= kernel->data_start &&
             physical_address < kernel->data_end) ||
            (physical_address >= kernel->bss_start &&
             physical_address < kernel->bss_end))
                return BOOT_VM_DATA_FLAGS;
        return 0;
}

static uint64_t direct_map_flags(const BootVmKernelLayout* kernel,
                                 uintptr_t physical_address)
{
        if (physical_address >= kernel->image_start &&
            physical_address < kernel->image_end)
                return kernel_section_flags(kernel, physical_address);
        return BOOT_VM_KERNEL_FLAGS;
}

static bool map_kernel_page(Sv39AddressSpace* space,
                            const BootVmKernelLayout* kernel,
                            uintptr_t physical_address)
{
        const uint64_t flags = kernel_section_flags(kernel, physical_address);
        if (flags == 0)
                return false;

        const uint64_t offset =
                (uint64_t)(physical_address - kernel->image_start);
        uint64_t high_virtual_address;
        if (!add_u64(VM_LAYOUT_KERNEL_BASE, offset, &high_virtual_address))
                return false;

        return sv39_map(space, (uint64_t)physical_address, physical_address,
                        SV39_PAGE_4K, flags) &&
               sv39_map(space, high_virtual_address, physical_address,
                        SV39_PAGE_4K, flags);
}

static bool kernel_image_is_in_ram(const BootVmKernelLayout* kernel,
                                   const MemoryInfo* memory)
{
        uintptr_t covered = kernel->image_start;
        const size_t count = memory_get_ram_region_count();
        for (size_t i = 0; i < count && covered < kernel->image_end; ++i) {
                MemoryRange region;
                if (!memory_get_ram_region(i, &region))
                        return false;
                if (region.limit <= covered)
                        continue;
                if (region.base > covered)
                        return false;
                if (region.limit > covered)
                        covered = region.limit;
        }
        return covered >= kernel->image_end &&
               kernel->image_start >= memory->physical_base &&
               kernel->image_end <= memory->physical_limit;
}

static bool map_kernel_image(Sv39AddressSpace* space,
                             const BootVmKernelLayout* kernel)
{
        for (uintptr_t physical = kernel->image_start;
             physical < kernel->image_end;
             physical += (uintptr_t)SV39_PAGE_4K) {
                if (!map_kernel_page(space, kernel, physical))
                        return false;
        }
        return true;
}

static bool direct_map_address(const MemoryInfo* memory,
                               uintptr_t physical_address,
                               uint64_t* virtual_address_out)
{
        if (memory == NULL || virtual_address_out == NULL ||
            physical_address < memory->physical_base ||
            physical_address >= memory->physical_limit)
                return false;
        const uint64_t offset =
                (uint64_t)(physical_address - memory->physical_base);
        if (offset >= VM_LAYOUT_DIRECT_MAP_SIZE)
                return false;
        return add_u64(VM_LAYOUT_DIRECT_MAP_BASE, offset, virtual_address_out);
}

static bool map_direct_ram(Sv39AddressSpace* space,
                           const BootVmKernelLayout* kernel,
                           const MemoryInfo* memory, uint64_t* pages_out,
                           uint32_t* regions_out)
{
        const size_t region_count = memory_get_ram_region_count();
        if (region_count == 0 || region_count > UINT32_MAX ||
            memory->physical_limit <= memory->physical_base ||
            (uint64_t)(memory->physical_limit - memory->physical_base) >
                    VM_LAYOUT_DIRECT_MAP_SIZE)
                return false;

        uint64_t mapped_pages = 0;
        for (size_t region_index = 0; region_index < region_count;
             ++region_index) {
                MemoryRange region;
                if (!memory_get_ram_region(region_index, &region) ||
                    region.base >= region.limit ||
                    region.base < memory->physical_base ||
                    region.limit > memory->physical_limit)
                        return false;

                const uint64_t region_pages =
                        (uint64_t)(region.limit - region.base) / SV39_PAGE_4K;
                if (!add_u64(mapped_pages, region_pages, &mapped_pages))
                        return false;

                uintptr_t physical = region.base;
                while (physical < region.limit) {
                        uint64_t virtual_address;
                        if (!direct_map_address(memory, physical,
                                                &virtual_address))
                                return false;

                        const bool overlaps_kernel =
                                physical < kernel->image_end &&
                                (uint64_t)physical + SV39_PAGE_4K >
                                        kernel->image_start;
                        const uint64_t remaining =
                                (uint64_t)(region.limit - physical);
                        const bool can_map_superpage =
                                !overlaps_kernel && remaining >= SV39_PAGE_2M &&
                                (((uint64_t)physical & (SV39_PAGE_2M - 1U)) ==
                                 0) &&
                                ((virtual_address & (SV39_PAGE_2M - 1U)) ==
                                 0) &&
                                ((uint64_t)physical + SV39_PAGE_2M <=
                                         kernel->image_start ||
                                 (uint64_t)physical >= kernel->image_end);

                        if (can_map_superpage) {
                                if (!sv39_map(space, virtual_address, physical,
                                              SV39_PAGE_2M,
                                              BOOT_VM_KERNEL_FLAGS))
                                        return false;
                                physical += (uintptr_t)SV39_PAGE_2M;
                        } else {
                                uint64_t flags = BOOT_VM_KERNEL_FLAGS;
                                if (physical >= kernel->image_start &&
                                    physical < kernel->image_end) {
                                        flags = kernel_section_flags(kernel,
                                                                     physical);
                                        if (flags == 0)
                                                return false;
                                }
                                if (!sv39_map(space, virtual_address, physical,
                                              SV39_PAGE_4K, flags))
                                        return false;
                                physical += (uintptr_t)SV39_PAGE_4K;
                        }
                }
        }

        *pages_out = mapped_pages;
        *regions_out = (uint32_t)region_count;
        return true;
}

static bool map_mmio_range(Sv39AddressSpace* space, uintptr_t physical_base,
                           uint64_t virtual_base, uint64_t size,
                           uint64_t page_size, uint64_t* pages_out)
{
        if (size == 0 || (physical_base & (uintptr_t)(page_size - 1U)) != 0 ||
            (virtual_base & (page_size - 1U)) != 0 || (size % page_size) != 0)
                return false;

        const uint64_t page_count = size / SV39_PAGE_4K;
        if (*pages_out > UINT64_MAX - page_count)
                return false;

        uint64_t offset = 0;
        while (offset < size) {
                if (!sv39_map(space, virtual_base + offset,
                              physical_base + (uintptr_t)offset, page_size,
                              BOOT_VM_MMIO_FLAGS))
                        return false;
                offset += page_size;
        }
        *pages_out += page_count;
        return true;
}

static bool platform_mmio_is_valid(const BootVmPlatform* platform)
{
        if (platform == NULL || platform->mmio_region_count > 64U ||
            (platform->mmio_region_count != 0U &&
             platform->mmio_regions == NULL))
                return false;

        for (size_t i = 0; i < platform->mmio_region_count; ++i) {
                const BootVmMmioRegion* region = &platform->mmio_regions[i];
                if (region->size == 0U ||
                    (region->page_size != SV39_PAGE_4K &&
                     region->page_size != SV39_PAGE_2M &&
                     region->page_size != SV39_PAGE_1G) ||
                    (region->physical_base &
                     (uintptr_t)(region->page_size - 1U)) != 0U ||
                    (region->virtual_offset & (region->page_size - 1U)) != 0U ||
                    (region->size % region->page_size) != 0U ||
                    region->virtual_offset >= VM_LAYOUT_MMIO_WINDOW_SIZE ||
                    region->size > VM_LAYOUT_MMIO_WINDOW_SIZE -
                                           region->virtual_offset ||
                    region->size > UINTPTR_MAX - region->physical_base)
                        return false;

                const uint64_t end = region->virtual_offset + region->size;
                for (size_t j = 0; j < i; ++j) {
                        const BootVmMmioRegion* previous =
                                &platform->mmio_regions[j];
                        const uint64_t previous_end =
                                previous->virtual_offset + previous->size;
                        const uintptr_t previous_physical_end =
                                previous->physical_base +
                                (uintptr_t)previous->size;
                        const uintptr_t physical_end =
                                region->physical_base + (uintptr_t)region->size;
                        if ((region->virtual_offset < previous_end &&
                             previous->virtual_offset < end) ||
                            (region->physical_base < previous_physical_end &&
                             previous->physical_base < physical_end))
                                return false;
                }
        }
        return true;
}

static bool map_platform_mmio(Sv39AddressSpace* space,
                              const BootVmPlatform* platform,
                              uint64_t* pages_out)
{
        if (!platform_mmio_is_valid(platform))
                return false;
        *pages_out = 0;
        for (size_t i = 0; i < platform->mmio_region_count; ++i) {
                const BootVmMmioRegion* region = &platform->mmio_regions[i];
                uint64_t virtual_base;
                if (!add_u64(VM_LAYOUT_MMIO_BASE, region->virtual_offset,
                             &virtual_base) ||
                    !map_mmio_range(space, region->physical_base, virtual_base,
                                    region->size, region->page_size, pages_out))
                        return false;
        }
        return true;
}

static bool translation_matches(const Sv39AddressSpace* space,
                                uint64_t virtual_address,
                                uintptr_t expected_physical,
                                uint64_t expected_flags)
{
        Sv39Translation translation;
        return sv39_translate(space, virtual_address, &translation) &&
               translation.physical_address == expected_physical &&
               translation.flags == expected_flags;
}

static bool validate_kernel_aliases(const Sv39AddressSpace* space,
                                    const BootVmKernelLayout* kernel,
                                    const MemoryInfo* memory)
{
        for (uintptr_t physical = kernel->image_start;
             physical < kernel->image_end;
             physical += (uintptr_t)SV39_PAGE_4K) {
                const uint64_t flags = kernel_section_flags(kernel, physical);
                const uint64_t offset =
                        (uint64_t)(physical - kernel->image_start);
                uint64_t high_virtual;
                uint64_t direct_virtual;
                if (flags == 0 ||
                    !add_u64(VM_LAYOUT_KERNEL_BASE, offset, &high_virtual) ||
                    !direct_map_address(memory, physical, &direct_virtual) ||
                    !translation_matches(space, (uint64_t)physical, physical,
                                         flags) ||
                    !translation_matches(space, high_virtual, physical,
                                         flags) ||
                    !translation_matches(space, direct_virtual, physical,
                                         flags))
                        return false;
        }
        return true;
}

static bool validate_direct_ram(const Sv39AddressSpace* space,
                                const BootVmKernelLayout* kernel,
                                const MemoryInfo* memory)
{
        const size_t count = memory_get_ram_region_count();
        for (size_t i = 0; i < count; ++i) {
                MemoryRange region;
                uint64_t virtual_address;
                if (!memory_get_ram_region(i, &region))
                        return false;
                const uint64_t expected_flags =
                        direct_map_flags(kernel, region.base);
                if (!direct_map_address(memory, region.base,
                                        &virtual_address) ||
                    expected_flags == 0 ||
                    !translation_matches(space, virtual_address, region.base,
                                         expected_flags))
                        return false;

                const uintptr_t last = region.limit - (uintptr_t)SV39_PAGE_4K;
                const uint64_t last_flags = direct_map_flags(kernel, last);
                if (last_flags == 0 ||
                    !direct_map_address(memory, last, &virtual_address) ||
                    !translation_matches(space, virtual_address, last,
                                         last_flags)) {
                        return false;
                }

                if (i + 1U < count) {
                        MemoryRange next;
                        if (!memory_get_ram_region(i + 1U, &next))
                                return false;
                        if (region.limit < next.base) {
                                if (!direct_map_address(memory, region.limit,
                                                        &virtual_address))
                                        return false;
                                Sv39Translation missing;
                                if (sv39_translate(space, virtual_address,
                                                   &missing))
                                        return false;
                        }
                }
        }
        return true;
}

static bool validate_mmio(const Sv39AddressSpace* space,
                          const BootVmPlatform* platform)
{
        if (!platform_mmio_is_valid(platform))
                return false;
        for (size_t i = 0; i < platform->mmio_region_count; ++i) {
                const BootVmMmioRegion* region = &platform->mmio_regions[i];
                const uint64_t probes[] = { 0U, region->size - SV39_PAGE_4K };
                for (size_t probe = 0; probe < 2U; ++probe) {
                        const uint64_t offset = probes[probe];
                        const uint64_t virtual_address =
                                VM_LAYOUT_MMIO_BASE + region->virtual_offset +
                                offset;
                        const uintptr_t physical_address =
                                region->physical_base + (uintptr_t)offset;
                        Sv39Translation translation;
                        if (!sv39_translate(space, virtual_address,
                                            &translation) ||
                            translation.physical_address != physical_address ||
                            translation.flags != BOOT_VM_MMIO_FLAGS)
                                return false;
                }
        }
        return true;
}

bool boot_vm_validate(const BootVmSpace* space,
                      const BootVmKernelLayout* kernel,
                      const BootVmPlatform* platform)
{
        if (space == NULL || space->cookie != BOOT_VM_COOKIE ||
            !kernel_layout_is_valid(kernel) ||
            !sv39_validate(&space->address_space))
                return false;

        MemoryInfo memory;
        if (!memory_get_info(&memory) ||
            !kernel_image_is_in_ram(kernel, &memory) ||
            (uint64_t)(memory.physical_limit - memory.physical_base) >
                    VM_LAYOUT_DIRECT_MAP_SIZE ||
            !validate_kernel_aliases(&space->address_space, kernel, &memory) ||
            !validate_direct_ram(&space->address_space, kernel, &memory) ||
            !validate_mmio(&space->address_space, platform))
                return false;

        Sv39Translation null_translation;
        uint64_t high_image_end;
        if (!add_u64(VM_LAYOUT_KERNEL_BASE,
                     (uint64_t)(kernel->image_end - kernel->image_start),
                     &high_image_end))
                return false;
        return !sv39_translate(&space->address_space, 0, &null_translation) &&
               !sv39_translate(&space->address_space,
                               (uint64_t)kernel->image_end,
                               &null_translation) &&
               !sv39_translate(&space->address_space, high_image_end,
                               &null_translation);
}

bool boot_vm_retire_identity(BootVmSpace* space,
                             const BootVmKernelLayout* kernel)
{
        if (space == NULL || space->cookie != BOOT_VM_COOKIE ||
            !kernel_layout_is_valid(kernel) ||
            space->identity_pages !=
                    (uint64_t)(kernel->image_end - kernel->image_start) /
                            SV39_PAGE_4K ||
            space->kernel_pages !=
                    (uint64_t)(kernel->image_end - kernel->image_start) /
                            SV39_PAGE_4K)
                return false;

        /* Preflight the complete range before making the first destructive edit. */
        for (uintptr_t physical = kernel->image_start;
             physical < kernel->image_end;
             physical += (uintptr_t)SV39_PAGE_4K) {
                Sv39Translation translation;
                const uint64_t flags = kernel_section_flags(kernel, physical);
                if (flags == 0 ||
                    !sv39_translate(&space->address_space, (uint64_t)physical,
                                    &translation) ||
                    translation.physical_address != physical ||
                    translation.page_size != SV39_PAGE_4K ||
                    translation.flags != flags)
                        return false;
        }

        for (uintptr_t physical = kernel->image_start;
             physical < kernel->image_end;
             physical += (uintptr_t)SV39_PAGE_4K) {
                Sv39Translation removed;
                if (!sv39_unmap(&space->address_space, (uint64_t)physical,
                                &removed) ||
                    removed.physical_address != physical ||
                    removed.page_size != SV39_PAGE_4K ||
                    removed.flags != kernel_section_flags(kernel, physical))
                        return false;
        }
        space->identity_pages = 0;
        return true;
}

bool boot_vm_validate_retired(const BootVmSpace* space,
                              const BootVmKernelLayout* kernel,
                              const BootVmPlatform* platform)
{
        if (space == NULL || space->cookie != BOOT_VM_COOKIE ||
            space->identity_pages != 0 || !kernel_layout_is_valid(kernel) ||
            !sv39_validate(&space->address_space))
                return false;

        MemoryInfo memory;
        if (!memory_get_info(&memory) ||
            !kernel_image_is_in_ram(kernel, &memory) ||
            (uint64_t)(memory.physical_limit - memory.physical_base) >
                    VM_LAYOUT_DIRECT_MAP_SIZE ||
            !validate_direct_ram(&space->address_space, kernel, &memory) ||
            !validate_mmio(&space->address_space, platform))
                return false;

        for (uintptr_t physical = kernel->image_start;
             physical < kernel->image_end;
             physical += (uintptr_t)SV39_PAGE_4K) {
                const uint64_t flags = kernel_section_flags(kernel, physical);
                const uint64_t offset =
                        (uint64_t)(physical - kernel->image_start);
                uint64_t high_virtual;
                uint64_t direct_virtual;
                Sv39Translation missing;
                if (flags == 0 ||
                    !add_u64(VM_LAYOUT_KERNEL_BASE, offset, &high_virtual) ||
                    !direct_map_address(&memory, physical, &direct_virtual) ||
                    sv39_translate(&space->address_space, (uint64_t)physical,
                                   &missing) ||
                    !translation_matches(&space->address_space, high_virtual,
                                         physical, flags) ||
                    !translation_matches(&space->address_space, direct_virtual,
                                         physical, flags))
                        return false;
        }

        Sv39Translation missing;
        return !sv39_translate(&space->address_space, 0, &missing);
}

bool boot_vm_build(BootVmSpace* space, const BootVmKernelLayout* kernel,
                   const BootVmPlatform* platform)
{
        if (space == NULL || space->cookie != 0 ||
            !kernel_layout_is_valid(kernel) ||
            !platform_mmio_is_valid(platform) || !vm_layout_validate())
                return false;

        MemoryInfo memory;
        if (!memory_get_info(&memory) ||
            !kernel_image_is_in_ram(kernel, &memory) ||
            (uint64_t)(memory.physical_limit - memory.physical_base) >
                    VM_LAYOUT_DIRECT_MAP_SIZE)
                return false;

        *space = (BootVmSpace){ 0 };
        if (!sv39_address_space_init(&space->address_space))
                return false;
        space->cookie = BOOT_VM_COOKIE;

        bool success = map_kernel_image(&space->address_space, kernel);
        if (success) {
                space->identity_pages =
                        (uint64_t)(kernel->image_end - kernel->image_start) /
                        SV39_PAGE_4K;
                space->kernel_pages = space->identity_pages;
                success = map_direct_ram(&space->address_space, kernel, &memory,
                                         &space->direct_map_pages,
                                         &space->ram_regions);
        }
        if (success)
                success = map_platform_mmio(&space->address_space, platform,
                                            &space->mmio_pages);
        if (success)
                success = boot_vm_validate(space, kernel, platform);
        if (!success) {
                (void)sv39_address_space_destroy(&space->address_space);
                *space = (BootVmSpace){ 0 };
                return false;
        }
        return true;
}

bool boot_vm_destroy(BootVmSpace* space)
{
        if (space == NULL || space->cookie != BOOT_VM_COOKIE ||
            !sv39_address_space_destroy(&space->address_space))
                return false;
        *space = (BootVmSpace){ 0 };
        return true;
}

bool boot_vm_get_info(const BootVmSpace* space, BootVmInfo* out)
{
        if (space == NULL || out == NULL || space->cookie != BOOT_VM_COOKIE)
                return false;
        Sv39Info page_tables;
        if (!sv39_get_info(&space->address_space, &page_tables))
                return false;
        *out = (BootVmInfo){
                .identity_pages = space->identity_pages,
                .kernel_pages = space->kernel_pages,
                .direct_map_pages = space->direct_map_pages,
                .mmio_pages = space->mmio_pages,
                .ram_regions = space->ram_regions,
                .page_table_pages = page_tables.table_pages,
                .leaf_entries = page_tables.leaf_entries,
        };
        return true;
}
