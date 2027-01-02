#ifndef ZCLPOS_MEMORY_H
#define ZCLPOS_MEMORY_H

#include <stdbool.h>
#include <stddef.h>
#include "types.h"

#define PAGE_SIZE u64_c(4096)

typedef enum {
    MEMORY_INIT_OK                      = 0,
    MEMORY_INIT_BAD_FDT_HEADER          = 1,
    MEMORY_INIT_BAD_FDT_STRUCTURE       = 2,
    MEMORY_INIT_BAD_FDT_RESERVATIONS    = 3,
    MEMORY_INIT_BAD_KERNEL_RANGE        = 4,
    MEMORY_INIT_BAD_RAM_RANGE           = 5,
    MEMORY_INIT_PHYSICAL_SPAN_TOO_LARGE = 6,
    MEMORY_INIT_NO_USABLE_PAGES         = 7,
} MemoryInitError;

typedef struct {
    usize physical_base;
    usize physical_limit;
    u64   ram_bytes;
    u64   managed_pages;
    u64   free_pages;
    u32   memory_banks;
    u32   reserved_regions;
    u32   fdt_reserved_memory_regions;
    u32   fdt_reserved_memory_ram_regions;
    u32   fdt_reserved_memory_no_map_regions;
    bool  fdt_reserved_memory_present;
    u32   fdt_size;
} MemoryInfo;

/* Page-aligned RAM interval [base, limit) eligible for ordinary direct mapping.
 * Device-tree no-map reservations are excluded; reserved pages remain excluded
 * from allocation independently of whether they are directly mapped.
 */
typedef struct {
    usize base;
    usize limit;
} MemoryRange;

typedef struct {
    usize physical_base;
    u64   size;
} MemoryReservation;

/* fdt_physical_address is the DTB physical address supplied by the boot ABI.
 * Early boot must still provide an identity mapping for the DTB while parsing.
 */
bool memory_init(usize fdt_physical_address, usize kernel_begin, usize kernel_end);

/*
 * Translate a RAM physical range into an accessible kernel pointer. Before the
 * direct map is activated this is the boot identity mapping; afterwards it is
 * VM_LAYOUT_DIRECT_MAP_BASE + (PA - physical_base). The complete range must
 * lie inside one RAM region that is eligible for ordinary direct mapping.
 */
void* memory_phys_to_virt(usize physical_address, size_t length);

/* Call only after the direct-map page-table entries are installed and active.
 */
bool memory_direct_map_activate(void);
bool memory_direct_map_is_active(void);

/* Allocations are 4 KiB aligned physical addresses, zeroed through PA->VA. */
MemoryInitError memory_last_init_error(void);

usize memory_page_alloc(void);
usize memory_page_alloc_contiguous(size_t page_count);
bool  memory_page_free(usize physical_address);
bool  memory_page_free_contiguous(usize physical_address, size_t page_count);
bool  memory_get_info(MemoryInfo* out);

/* Returns RAM ranges safe for ordinary direct mapping (excluding no-map). */
size_t memory_get_ram_region_count(void);
bool   memory_get_ram_region(size_t index, MemoryRange* out);

/* Raw static /reserved-memory reg entries, retained for firmware audit output.
 */
size_t memory_get_firmware_reservation_count(void);
bool   memory_get_firmware_reservation(size_t index, MemoryReservation* out);
bool   memory_selftest(void);

#endif
