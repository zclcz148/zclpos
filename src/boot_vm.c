#include "types.h"
#include "boot_vm.h"

#include "memory.h"

#define BOOT_VM_COOKIE       u64_c(0x424f4f54564d5350)
#define BOOT_VM_KERNEL_FLAGS (SV39_FLAG_READ | SV39_FLAG_WRITE)
#define BOOT_VM_TEXT_FLAGS   (SV39_FLAG_READ | SV39_FLAG_EXEC)
#define BOOT_VM_RODATA_FLAGS SV39_FLAG_READ
#define BOOT_VM_DATA_FLAGS   BOOT_VM_KERNEL_FLAGS
#define BOOT_VM_MMIO_FLAGS   BOOT_VM_KERNEL_FLAGS

static bool
add_u64(u64 left, u64 right, u64* out)
{
    if (UINT64_MAX - left < right)
        return false;
    *out = left + right;
    return true;
}

static bool
kernel_layout_is_valid(const BootVmKernelLayout* kernel)
{
    if (kernel == NULL || kernel->image_start >= kernel->image_end ||
        kernel->image_end - kernel->image_start > VM_LAYOUT_KERNEL_WINDOW_SIZE)
        return false;

    const usize boundaries[] = {
        kernel->image_start,  kernel->text_start, kernel->text_end,
        kernel->rodata_start, kernel->rodata_end, kernel->data_start,
        kernel->data_end,     kernel->bss_start,  kernel->bss_end,
        kernel->image_end,
    };
    for (size_t i = 0; i < sizeof(boundaries) / sizeof(boundaries[0]); ++i) {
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

static u64
kernel_section_flags(const BootVmKernelLayout* kernel, usize physical_address)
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

static u64
direct_map_flags(const BootVmKernelLayout* kernel, usize physical_address)
{
    if (physical_address >= kernel->image_start &&
        physical_address < kernel->image_end)
        return kernel_section_flags(kernel, physical_address);
    return BOOT_VM_KERNEL_FLAGS;
}

static bool
map_kernel_page(Sv39AddressSpace*         space,
                const BootVmKernelLayout* kernel,
                usize                     physical_address)
{
    const u64 flags = kernel_section_flags(kernel, physical_address);
    if (flags == 0)
        return false;

    const u64 offset = (u64)(physical_address - kernel->image_start);
    u64       high_virtual_address;
    if (!add_u64(VM_LAYOUT_KERNEL_BASE, offset, &high_virtual_address))
        return false;

    return sv39_map(space,
                    (u64)physical_address,
                    physical_address,
                    SV39_PAGE_4K,
                    flags) &&
           sv39_map(space,
                    high_virtual_address,
                    physical_address,
                    SV39_PAGE_4K,
                    flags);
}

static bool
kernel_image_is_in_ram(const BootVmKernelLayout* kernel,
                       const MemoryInfo*         memory)
{
    usize        covered = kernel->image_start;
    const size_t count   = memory_get_ram_region_count();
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

static bool
map_kernel_image(Sv39AddressSpace* space, const BootVmKernelLayout* kernel)
{
    for (usize physical  = kernel->image_start; physical < kernel->image_end;
         physical       += (usize)SV39_PAGE_4K) {
        if (!map_kernel_page(space, kernel, physical))
            return false;
    }
    return true;
}

static bool
direct_map_address(const MemoryInfo* memory,
                   usize             physical_address,
                   u64*              virtual_address_out)
{
    if (memory == NULL || virtual_address_out == NULL ||
        physical_address < memory->physical_base ||
        physical_address >= memory->physical_limit)
        return false;
    const u64 offset = (u64)(physical_address - memory->physical_base);
    if (offset >= VM_LAYOUT_DIRECT_MAP_SIZE)
        return false;
    return add_u64(VM_LAYOUT_DIRECT_MAP_BASE, offset, virtual_address_out);
}

static bool
map_direct_ram(Sv39AddressSpace*         space,
               const BootVmKernelLayout* kernel,
               const MemoryInfo*         memory,
               u64*                      pages_out,
               u32*                      regions_out)
{
    const size_t region_count = memory_get_ram_region_count();
    if (region_count == 0 || region_count > UINT32_MAX ||
        memory->physical_limit <= memory->physical_base ||
        (u64)(memory->physical_limit - memory->physical_base) >
            VM_LAYOUT_DIRECT_MAP_SIZE)
        return false;

    u64 mapped_pages = 0;
    for (size_t region_index = 0; region_index < region_count; ++region_index) {
        MemoryRange region;
        if (!memory_get_ram_region(region_index, &region) ||
            region.base >= region.limit ||
            region.base < memory->physical_base ||
            region.limit > memory->physical_limit)
            return false;

        const u64 region_pages =
            (u64)(region.limit - region.base) / SV39_PAGE_4K;
        if (!add_u64(mapped_pages, region_pages, &mapped_pages))
            return false;

        usize physical = region.base;
        while (physical < region.limit) {
            u64 virtual_address;
            if (!direct_map_address(memory, physical, &virtual_address))
                return false;

            const bool overlaps_kernel = physical < kernel->image_end &&
                                         (u64)physical + SV39_PAGE_4K >
                                             kernel->image_start;
            const u64  remaining = (u64)(region.limit - physical);
            const bool can_map_superpage =
                !overlaps_kernel && remaining >= SV39_PAGE_2M &&
                (((u64)physical & (SV39_PAGE_2M - 1U)) == 0) &&
                ((virtual_address & (SV39_PAGE_2M - 1U)) == 0) &&
                ((u64)physical + SV39_PAGE_2M <= kernel->image_start ||
                 (u64)physical >= kernel->image_end);

            if (can_map_superpage) {
                if (!sv39_map(space,
                              virtual_address,
                              physical,
                              SV39_PAGE_2M,
                              BOOT_VM_KERNEL_FLAGS))
                    return false;
                physical += (usize)SV39_PAGE_2M;
            } else {
                u64 flags = BOOT_VM_KERNEL_FLAGS;
                if (physical >= kernel->image_start &&
                    physical < kernel->image_end) {
                    flags = kernel_section_flags(kernel, physical);
                    if (flags == 0)
                        return false;
                }
                if (!sv39_map(space,
                              virtual_address,
                              physical,
                              SV39_PAGE_4K,
                              flags))
                    return false;
                physical += (usize)SV39_PAGE_4K;
            }
        }
    }

    *pages_out   = mapped_pages;
    *regions_out = (u32)region_count;
    return true;
}

static bool
map_mmio_range(Sv39AddressSpace* space,
               usize             physical_base,
               u64               virtual_base,
               u64               size,
               u64               page_size,
               u64*              pages_out)
{
    if (size == 0 || (physical_base & (usize)(page_size - 1U)) != 0 ||
        (virtual_base & (page_size - 1U)) != 0 || (size % page_size) != 0)
        return false;

    const u64 page_count = size / SV39_PAGE_4K;
    if (*pages_out > UINT64_MAX - page_count)
        return false;

    u64 offset = 0;
    while (offset < size) {
        if (!sv39_map(space,
                      virtual_base + offset,
                      physical_base + (usize)offset,
                      page_size,
                      BOOT_VM_MMIO_FLAGS))
            return false;
        offset += page_size;
    }
    *pages_out += page_count;
    return true;
}

static bool
platform_mmio_is_valid(const BootVmPlatform* platform)
{
    if (platform == NULL || platform->mmio_region_count > 64U ||
        (platform->mmio_region_count != 0U && platform->mmio_regions == NULL))
        return false;

    for (size_t i = 0; i < platform->mmio_region_count; ++i) {
        const BootVmMmioRegion* region = &platform->mmio_regions[i];
        if (region->size == 0U ||
            (region->page_size != SV39_PAGE_4K &&
             region->page_size != SV39_PAGE_2M &&
             region->page_size != SV39_PAGE_1G) ||
            (region->physical_base & (usize)(region->page_size - 1U)) != 0U ||
            (region->virtual_offset & (region->page_size - 1U)) != 0U ||
            (region->size % region->page_size) != 0U ||
            region->virtual_offset >= VM_LAYOUT_MMIO_WINDOW_SIZE ||
            region->size >
                VM_LAYOUT_MMIO_WINDOW_SIZE - region->virtual_offset ||
            region->size > UINTPTR_MAX - region->physical_base)
            return false;

        const u64 end = region->virtual_offset + region->size;
        for (size_t j = 0; j < i; ++j) {
            const BootVmMmioRegion* previous = &platform->mmio_regions[j];
            const u64 previous_end = previous->virtual_offset + previous->size;
            const usize previous_physical_end =
                previous->physical_base + (usize)previous->size;
            const usize physical_end =
                region->physical_base + (usize)region->size;
            if ((region->virtual_offset < previous_end &&
                 previous->virtual_offset < end) ||
                (region->physical_base < previous_physical_end &&
                 previous->physical_base < physical_end))
                return false;
        }
    }
    return true;
}

static bool
map_platform_mmio(Sv39AddressSpace*     space,
                  const BootVmPlatform* platform,
                  u64*                  pages_out)
{
    if (!platform_mmio_is_valid(platform))
        return false;
    *pages_out = 0;
    for (size_t i = 0; i < platform->mmio_region_count; ++i) {
        const BootVmMmioRegion* region = &platform->mmio_regions[i];
        u64                     virtual_base;
        if (!add_u64(VM_LAYOUT_MMIO_BASE,
                     region->virtual_offset,
                     &virtual_base) ||
            !map_mmio_range(space,
                            region->physical_base,
                            virtual_base,
                            region->size,
                            region->page_size,
                            pages_out))
            return false;
    }
    return true;
}

static bool
translation_matches(const Sv39AddressSpace* space,
                    u64                     virtual_address,
                    usize                   expected_physical,
                    u64                     expected_flags)
{
    Sv39Translation translation;
    return sv39_translate(space, virtual_address, &translation) &&
           translation.physical_address == expected_physical &&
           translation.flags == expected_flags;
}

static bool
validate_kernel_aliases(const Sv39AddressSpace*   space,
                        const BootVmKernelLayout* kernel,
                        const MemoryInfo*         memory)
{
    for (usize physical  = kernel->image_start; physical < kernel->image_end;
         physical       += (usize)SV39_PAGE_4K) {
        const u64 flags  = kernel_section_flags(kernel, physical);
        const u64 offset = (u64)(physical - kernel->image_start);
        u64       high_virtual;
        u64       direct_virtual;
        if (flags == 0 ||
            !add_u64(VM_LAYOUT_KERNEL_BASE, offset, &high_virtual) ||
            !direct_map_address(memory, physical, &direct_virtual) ||
            !translation_matches(space, (u64)physical, physical, flags) ||
            !translation_matches(space, high_virtual, physical, flags) ||
            !translation_matches(space, direct_virtual, physical, flags))
            return false;
    }
    return true;
}

static bool
validate_direct_ram(const Sv39AddressSpace*   space,
                    const BootVmKernelLayout* kernel,
                    const MemoryInfo*         memory)
{
    const size_t count = memory_get_ram_region_count();
    for (size_t i = 0; i < count; ++i) {
        MemoryRange region;
        u64         virtual_address;
        if (!memory_get_ram_region(i, &region))
            return false;
        const u64 expected_flags = direct_map_flags(kernel, region.base);
        if (!direct_map_address(memory, region.base, &virtual_address) ||
            expected_flags == 0 ||
            !translation_matches(space,
                                 virtual_address,
                                 region.base,
                                 expected_flags))
            return false;

        const usize last       = region.limit - (usize)SV39_PAGE_4K;
        const u64   last_flags = direct_map_flags(kernel, last);
        if (last_flags == 0 ||
            !direct_map_address(memory, last, &virtual_address) ||
            !translation_matches(space, virtual_address, last, last_flags)) {
            return false;
        }

        if (i + 1U < count) {
            MemoryRange next;
            if (!memory_get_ram_region(i + 1U, &next))
                return false;
            if (region.limit < next.base) {
                if (!direct_map_address(memory, region.limit, &virtual_address))
                    return false;
                Sv39Translation missing;
                if (sv39_translate(space, virtual_address, &missing))
                    return false;
            }
        }
    }
    return true;
}

static bool
validate_mmio(const Sv39AddressSpace* space, const BootVmPlatform* platform)
{
    if (!platform_mmio_is_valid(platform))
        return false;
    for (size_t i = 0; i < platform->mmio_region_count; ++i) {
        const BootVmMmioRegion* region   = &platform->mmio_regions[i];
        const u64               probes[] = { 0U, region->size - SV39_PAGE_4K };
        for (size_t probe = 0; probe < 2U; ++probe) {
            const u64 offset = probes[probe];
            const u64 virtual_address =
                VM_LAYOUT_MMIO_BASE + region->virtual_offset + offset;
            const usize physical_address =
                region->physical_base + (usize)offset;
            Sv39Translation translation;
            if (!sv39_translate(space, virtual_address, &translation) ||
                translation.physical_address != physical_address ||
                translation.flags != BOOT_VM_MMIO_FLAGS)
                return false;
        }
    }
    return true;
}

bool
boot_vm_validate(const BootVmSpace*        space,
                 const BootVmKernelLayout* kernel,
                 const BootVmPlatform*     platform)
{
    if (space == NULL || space->cookie != BOOT_VM_COOKIE ||
        !kernel_layout_is_valid(kernel) ||
        !sv39_validate(&space->address_space))
        return false;

    MemoryInfo memory;
    if (!memory_get_info(&memory) || !kernel_image_is_in_ram(kernel, &memory) ||
        (u64)(memory.physical_limit - memory.physical_base) >
            VM_LAYOUT_DIRECT_MAP_SIZE ||
        !validate_kernel_aliases(&space->address_space, kernel, &memory) ||
        !validate_direct_ram(&space->address_space, kernel, &memory) ||
        !validate_mmio(&space->address_space, platform))
        return false;

    Sv39Translation null_translation;
    u64             high_image_end;
    if (!add_u64(VM_LAYOUT_KERNEL_BASE,
                 (u64)(kernel->image_end - kernel->image_start),
                 &high_image_end))
        return false;
    return !sv39_translate(&space->address_space, 0, &null_translation) &&
           !sv39_translate(&space->address_space,
                           (u64)kernel->image_end,
                           &null_translation) &&
           !sv39_translate(&space->address_space,
                           high_image_end,
                           &null_translation);
}

bool
boot_vm_retire_identity(BootVmSpace* space, const BootVmKernelLayout* kernel)
{
    if (space == NULL || space->cookie != BOOT_VM_COOKIE ||
        !kernel_layout_is_valid(kernel) ||
        space->identity_pages !=
            (u64)(kernel->image_end - kernel->image_start) / SV39_PAGE_4K ||
        space->kernel_pages !=
            (u64)(kernel->image_end - kernel->image_start) / SV39_PAGE_4K)
        return false;

    /* Preflight the complete range before making the first destructive edit. */
    for (usize physical  = kernel->image_start; physical < kernel->image_end;
         physical       += (usize)SV39_PAGE_4K) {
        Sv39Translation translation;
        const u64       flags = kernel_section_flags(kernel, physical);
        if (flags == 0 ||
            !sv39_translate(&space->address_space,
                            (u64)physical,
                            &translation) ||
            translation.physical_address != physical ||
            translation.page_size != SV39_PAGE_4K || translation.flags != flags)
            return false;
    }

    for (usize physical  = kernel->image_start; physical < kernel->image_end;
         physical       += (usize)SV39_PAGE_4K) {
        Sv39Translation removed;
        if (!sv39_unmap(&space->address_space, (u64)physical, &removed) ||
            removed.physical_address != physical ||
            removed.page_size != SV39_PAGE_4K ||
            removed.flags != kernel_section_flags(kernel, physical))
            return false;
    }
    space->identity_pages = 0;
    return true;
}

bool
boot_vm_validate_retired(const BootVmSpace*        space,
                         const BootVmKernelLayout* kernel,
                         const BootVmPlatform*     platform)
{
    if (space == NULL || space->cookie != BOOT_VM_COOKIE ||
        space->identity_pages != 0 || !kernel_layout_is_valid(kernel) ||
        !sv39_validate(&space->address_space))
        return false;

    MemoryInfo memory;
    if (!memory_get_info(&memory) || !kernel_image_is_in_ram(kernel, &memory) ||
        (u64)(memory.physical_limit - memory.physical_base) >
            VM_LAYOUT_DIRECT_MAP_SIZE ||
        !validate_direct_ram(&space->address_space, kernel, &memory) ||
        !validate_mmio(&space->address_space, platform))
        return false;

    for (usize physical  = kernel->image_start; physical < kernel->image_end;
         physical       += (usize)SV39_PAGE_4K) {
        const u64       flags  = kernel_section_flags(kernel, physical);
        const u64       offset = (u64)(physical - kernel->image_start);
        u64             high_virtual;
        u64             direct_virtual;
        Sv39Translation missing;
        if (flags == 0 ||
            !add_u64(VM_LAYOUT_KERNEL_BASE, offset, &high_virtual) ||
            !direct_map_address(&memory, physical, &direct_virtual) ||
            sv39_translate(&space->address_space, (u64)physical, &missing) ||
            !translation_matches(&space->address_space,
                                 high_virtual,
                                 physical,
                                 flags) ||
            !translation_matches(&space->address_space,
                                 direct_virtual,
                                 physical,
                                 flags))
            return false;
    }

    Sv39Translation missing;
    return !sv39_translate(&space->address_space, 0, &missing);
}

bool
boot_vm_build(BootVmSpace*              space,
              const BootVmKernelLayout* kernel,
              const BootVmPlatform*     platform)
{
    if (space == NULL || space->cookie != 0 ||
        !kernel_layout_is_valid(kernel) || !platform_mmio_is_valid(platform) ||
        !vm_layout_validate())
        return false;

    MemoryInfo memory;
    if (!memory_get_info(&memory) || !kernel_image_is_in_ram(kernel, &memory) ||
        (u64)(memory.physical_limit - memory.physical_base) >
            VM_LAYOUT_DIRECT_MAP_SIZE)
        return false;

    *space = (BootVmSpace){ 0 };
    if (!sv39_address_space_init(&space->address_space))
        return false;
    space->cookie = BOOT_VM_COOKIE;

    bool success = map_kernel_image(&space->address_space, kernel);
    if (success) {
        space->identity_pages =
            (u64)(kernel->image_end - kernel->image_start) / SV39_PAGE_4K;
        space->kernel_pages = space->identity_pages;
        success             = map_direct_ram(&space->address_space,
                                 kernel,
                                 &memory,
                                 &space->direct_map_pages,
                                 &space->ram_regions);
    }
    if (success)
        success = map_platform_mmio(&space->address_space,
                                    platform,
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

bool
boot_vm_destroy(BootVmSpace* space)
{
    if (space == NULL || space->cookie != BOOT_VM_COOKIE ||
        !sv39_address_space_destroy(&space->address_space))
        return false;
    *space = (BootVmSpace){ 0 };
    return true;
}

bool
boot_vm_get_info(const BootVmSpace* space, BootVmInfo* out)
{
    if (space == NULL || out == NULL || space->cookie != BOOT_VM_COOKIE)
        return false;
    Sv39Info page_tables;
    if (!sv39_get_info(&space->address_space, &page_tables))
        return false;
    *out = (BootVmInfo){
        .identity_pages   = space->identity_pages,
        .kernel_pages     = space->kernel_pages,
        .direct_map_pages = space->direct_map_pages,
        .mmio_pages       = space->mmio_pages,
        .ram_regions      = space->ram_regions,
        .page_table_pages = page_tables.table_pages,
        .leaf_entries     = page_tables.leaf_entries,
    };
    return true;
}
