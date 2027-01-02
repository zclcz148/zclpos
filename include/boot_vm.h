#ifndef ZCLPOS_BOOT_VM_H
#define ZCLPOS_BOOT_VM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "sv39.h"
#include "vm_layout.h"

/* Platform-supplied MMIO regions; the generic mapper owns no device addresses.
 */
typedef struct {
        uintptr_t physical_base;
        uint64_t virtual_offset;
        uint64_t size;
        uint64_t page_size;
} BootVmMmioRegion;

typedef struct BootVmPlatform {
        const BootVmMmioRegion* mmio_regions;
        size_t mmio_region_count;
} BootVmPlatform;

typedef struct {
        uintptr_t image_start;
        uintptr_t image_end;
        uintptr_t text_start;
        uintptr_t text_end;
        uintptr_t rodata_start;
        uintptr_t rodata_end;
        uintptr_t data_start;
        uintptr_t data_end;
        uintptr_t bss_start;
        uintptr_t bss_end;
} BootVmKernelLayout;

typedef struct {
        Sv39AddressSpace address_space;
        uint64_t cookie;
        uint64_t identity_pages;
        uint64_t kernel_pages;
        uint64_t direct_map_pages;
        uint64_t mmio_pages;
        uint32_t ram_regions;
} BootVmSpace;

typedef struct {
        uint64_t identity_pages;
        uint64_t kernel_pages;
        uint64_t direct_map_pages;
        uint64_t mmio_pages;
        uint32_t ram_regions;
        size_t page_table_pages;
        size_t leaf_entries;
} BootVmInfo;

/*
 * Build identity, high-half kernel, RAM direct-map, and platform MMIO maps.
 * The caller must pass a zero-initialized BootVmSpace; failure leaves it empty.
 * This only edits page tables; it does not write satp or execute SFENCE.VMA.
 * The direct-map base represents memory.physical_base, not physical address 0:
 * VA = VM_LAYOUT_DIRECT_MAP_BASE + (PA - physical_base).
 */
bool boot_vm_build(BootVmSpace* space, const BootVmKernelLayout* kernel,
                   const BootVmPlatform* platform);
bool boot_vm_destroy(BootVmSpace* space);
/* Retire the low identity aliases. The S-mode runtime must call this only
 * after high-half execution and direct-map activation; host tests may exercise
 * the page-table edit before activation. The caller must execute a local
 * SFENCE.VMA before using the retired address range. Empty tables are
 * reclaimed.
 */
bool boot_vm_retire_identity(BootVmSpace* space,
                             const BootVmKernelLayout* kernel);
/* Validate the post-retirement topology: no low image aliases remain, while
 * high-half kernel and RAM direct-map aliases remain intact.
 */
bool boot_vm_validate_retired(const BootVmSpace* space,
                              const BootVmKernelLayout* kernel,
                              const BootVmPlatform* platform);
bool boot_vm_validate(const BootVmSpace* space,
                      const BootVmKernelLayout* kernel,
                      const BootVmPlatform* platform);
bool boot_vm_get_info(const BootVmSpace* space, BootVmInfo* out);

#endif
