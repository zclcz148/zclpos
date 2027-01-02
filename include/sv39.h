#ifndef ZCLPOS_SV39_H
#define ZCLPOS_SV39_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SV39_PAGE_4K UINT64_C(4096)
#define SV39_PAGE_2M UINT64_C(2097152)
#define SV39_PAGE_1G UINT64_C(1073741824)

/* Protection flags accepted by sv39_map(). V/A/D are managed internally. */
enum {
    SV39_FLAG_READ = UINT64_C(1) << 1,
    SV39_FLAG_WRITE = UINT64_C(1) << 2,
    SV39_FLAG_EXEC = UINT64_C(1) << 3,
    SV39_FLAG_USER = UINT64_C(1) << 4,
    SV39_FLAG_GLOBAL = UINT64_C(1) << 5,
};

typedef struct {
    uintptr_t root_physical;
    size_t table_pages;
    size_t leaf_entries;
    uint64_t cookie;
} Sv39AddressSpace;

typedef struct {
    uintptr_t physical_address;
    uint64_t page_size;
    uint64_t flags;
} Sv39Translation;

typedef struct {
    size_t table_pages;
    size_t leaf_entries;
} Sv39Info;

/*
 * Page-table pages come from the physical page allocator as PAs. Every table
 * dereference is translated through memory_phys_to_virt(); PTEs retain PAs.
 * These routines prepare Sv39 page tables; they deliberately do not write
 * satp or claim that hardware translation is active.
 *
 * This implementation is single-hart. Mutating operations briefly mask MIE
 * while editing page tables and allocating/releasing table pages.
 */
/* Initialize a zero-initialized Sv39AddressSpace; double-init is rejected. */
bool sv39_address_space_init(Sv39AddressSpace* space);
bool sv39_address_space_destroy(Sv39AddressSpace* space);

/* page_size must be exactly 4 KiB, 2 MiB, or 1 GiB. */
bool sv39_map(Sv39AddressSpace* space,
              uint64_t virtual_address,
              uintptr_t physical_address,
              uint64_t page_size,
              uint64_t flags);

/*
 * Unmaps the leaf containing virtual_address, including a whole superpage.
 * If removed is non-NULL, its physical_address is the translation of the
 * supplied virtual_address, not necessarily the leaf's physical base.
 */
bool sv39_unmap(Sv39AddressSpace* space,
                uint64_t virtual_address,
                Sv39Translation* removed);

/* Returns the translated physical address, leaf size, and protection flags. */
bool sv39_translate(const Sv39AddressSpace* space,
                    uint64_t virtual_address,
                    Sv39Translation* out);
bool sv39_get_info(const Sv39AddressSpace* space, Sv39Info* out);
bool sv39_validate(const Sv39AddressSpace* space);

/* Build, but do not install, an Sv39 SATP value for a future S-mode entry. */
bool sv39_build_satp(const Sv39AddressSpace* space,
                     uint16_t asid,
                     uint64_t* satp_out);

/* Deterministic page-table, translation, superpage, and reclamation tests. */
bool sv39_selftest(void);

#endif
