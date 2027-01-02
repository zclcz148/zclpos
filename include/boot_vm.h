#ifndef ZCLPOS_BOOT_VM_H
#define ZCLPOS_BOOT_VM_H

#include <stdbool.h>
#include <stddef.h>
#include "types.h"

#include "sv39.h"
#include "vm_layout.h"

/* Platform-supplied MMIO regions; the generic mapper owns no device addresses.
 */
typedef struct {
    usize physical_base;
    u64   virtual_offset;
    u64   size;
    u64   page_size;
} BootVmMmioRegion;

typedef struct BootVmPlatform {
    const BootVmMmioRegion* mmio_regions;
    size_t                  mmio_region_count;
} BootVmPlatform;

typedef struct {
    usize image_start;
    usize image_end;
    usize text_start;
    usize text_end;
    usize rodata_start;
    usize rodata_end;
    usize data_start;
    usize data_end;
    usize bss_start;
    usize bss_end;
} BootVmKernelLayout;

typedef struct {
    Sv39AddressSpace address_space;
    u64              cookie;
    u64              identity_pages;
    u64              kernel_pages;
    u64              direct_map_pages;
    u64              mmio_pages;
    u32              ram_regions;
} BootVmSpace;

typedef struct {
    u64    identity_pages;
    u64    kernel_pages;
    u64    direct_map_pages;
    u64    mmio_pages;
    u32    ram_regions;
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
bool boot_vm_build(BootVmSpace*              space,
                   const BootVmKernelLayout* kernel,
                   const BootVmPlatform*     platform);
bool boot_vm_destroy(BootVmSpace* space);

/* Retire the low identity aliases. The S-mode runtime must call this only
 * after high-half execution and direct-map activation; host tests may exercise
 * the page-table edit before activation. The caller must execute a local
 * SFENCE.VMA before using the retired address range. Empty tables are
 * reclaimed.
 */
bool boot_vm_retire_identity(BootVmSpace*              space,
                             const BootVmKernelLayout* kernel);

/* Validate the post-retirement topology: no low image aliases remain, while
 * high-half kernel and RAM direct-map aliases remain intact.
 */
bool boot_vm_validate_retired(const BootVmSpace*        space,
                              const BootVmKernelLayout* kernel,
                              const BootVmPlatform*     platform);
bool boot_vm_validate(const BootVmSpace*        space,
                      const BootVmKernelLayout* kernel,
                      const BootVmPlatform*     platform);
bool boot_vm_get_info(const BootVmSpace* space, BootVmInfo* out);

#endif
