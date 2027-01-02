#include "sv39.h"

#include "arch/irq.h"
#include "memory.h"

/* RISC-V Sv39 PTE layout. PPN[2:0] occupies bits 53:10. */
enum {
        SV39_ENTRIES_PER_TABLE = 512,
        SV39_TOP_LEVEL = 2,
        SV39_LOWEST_LEVEL = 0,
};

#define SV39_PTE_VALID    (UINT64_C(1) << 0)
#define SV39_PTE_READ     (UINT64_C(1) << 1)
#define SV39_PTE_WRITE    (UINT64_C(1) << 2)
#define SV39_PTE_EXEC     (UINT64_C(1) << 3)
#define SV39_PTE_USER     (UINT64_C(1) << 4)
#define SV39_PTE_GLOBAL   (UINT64_C(1) << 5)
#define SV39_PTE_ACCESSED (UINT64_C(1) << 6)
#define SV39_PTE_DIRTY    (UINT64_C(1) << 7)
#define SV39_PTE_PERMISSION_MASK                                          \
        (SV39_PTE_READ | SV39_PTE_WRITE | SV39_PTE_EXEC | SV39_PTE_USER | \
         SV39_PTE_GLOBAL)
#define SV39_PTE_DEFINED_LOW_MASK UINT64_C(0xff)
#define SV39_PPN_BITS             44U
#define SV39_PPN_MASK             ((UINT64_C(1) << SV39_PPN_BITS) - UINT64_C(1))
#define SV39_PTE_PPN_MASK         (SV39_PPN_MASK << 10)
#define SV39_MAX_PHYSICAL_ADDRESS ((UINT64_C(1) << 56) - UINT64_C(1))
#define SV39_SATP_MODE            (UINT64_C(8) << 60)
#define SV39_SATP_ASID_SHIFT      44U
#define SV39_SPACE_COOKIE         UINT64_C(0x5356333941444452)

_Static_assert(SV39_PAGE_4K == PAGE_SIZE,
               "Sv39 base pages must match the physical allocator page size");
_Static_assert(sizeof(uint64_t) * SV39_ENTRIES_PER_TABLE == PAGE_SIZE,
               "an Sv39 page table must occupy exactly one page");
_Static_assert((SV39_ENTRIES_PER_TABLE & (SV39_ENTRIES_PER_TABLE - 1)) == 0,
               "page-table entry count must be a power of two");

static bool address_space_ready(const Sv39AddressSpace* space)
{
        return space != NULL && space->cookie == SV39_SPACE_COOKIE &&
               space->root_physical != 0 &&
               (space->root_physical & (uintptr_t)(PAGE_SIZE - 1U)) == 0 &&
               (uint64_t)space->root_physical <= SV39_MAX_PHYSICAL_ADDRESS &&
               space->table_pages != 0;
}

static bool virtual_address_is_canonical(uint64_t address)
{
        const uint64_t upper = address >> 39;
        const bool sign = ((address >> 38) & UINT64_C(1)) != 0;
        return sign ? upper == UINT64_C(0x1ffffff) : upper == 0;
}

static unsigned table_index(uint64_t address, unsigned level)
{
        const unsigned shift = 12U + 9U * level;
        return (unsigned)((address >> shift) & UINT64_C(0x1ff));
}

static uint64_t level_page_size(unsigned level)
{
        return UINT64_C(1) << (12U + 9U * level);
}

static bool page_size_to_level(uint64_t page_size, unsigned* level_out)
{
        if (level_out == NULL)
                return false;
        if (page_size == SV39_PAGE_4K) {
                *level_out = 0;
                return true;
        }
        if (page_size == SV39_PAGE_2M) {
                *level_out = 1;
                return true;
        }
        if (page_size == SV39_PAGE_1G) {
                *level_out = 2;
                return true;
        }
        return false;
}

static bool physical_range_is_valid(uintptr_t physical_address,
                                    uint64_t page_size)
{
        const uint64_t address = (uint64_t)physical_address;
        if ((address & (page_size - 1U)) != 0 ||
            address > SV39_MAX_PHYSICAL_ADDRESS)
                return false;
        return page_size - 1U <= SV39_MAX_PHYSICAL_ADDRESS - address;
}

static bool protection_flags_are_valid(uint64_t flags)
{
        const uint64_t access =
                flags & (SV39_PTE_READ | SV39_PTE_WRITE | SV39_PTE_EXEC);
        if ((flags & ~SV39_PTE_PERMISSION_MASK) != 0 || access == 0)
                return false;
        /* RISC-V reserves leaf PTEs that set W without R. */
        return (flags & SV39_PTE_WRITE) == 0 || (flags & SV39_PTE_READ) != 0;
}

static bool pte_is_leaf(uint64_t pte)
{
        return (pte & (SV39_PTE_READ | SV39_PTE_WRITE | SV39_PTE_EXEC)) != 0;
}

static uintptr_t pte_physical_address(uint64_t pte)
{
        const uint64_t ppn = (pte & SV39_PTE_PPN_MASK) >> 10;
        return (uintptr_t)(ppn << 12);
}

static uint64_t make_nonleaf_pte(uintptr_t physical_address)
{
        return (((uint64_t)physical_address >> 12) << 10) | SV39_PTE_VALID;
}

static uint64_t make_leaf_pte(uintptr_t physical_address, uint64_t flags)
{
        uint64_t pte = (((uint64_t)physical_address >> 12) << 10) |
                       SV39_PTE_VALID | flags | SV39_PTE_ACCESSED;
        if ((flags & SV39_PTE_WRITE) != 0)
                pte |= SV39_PTE_DIRTY;
        return pte;
}

static bool leaf_pte_is_valid(uint64_t pte, unsigned level)
{
        const uint64_t allowed = SV39_PTE_PPN_MASK | SV39_PTE_DEFINED_LOW_MASK;
        if ((pte & SV39_PTE_VALID) == 0 || (pte & ~allowed) != 0 ||
            !pte_is_leaf(pte))
                return false;

        const uint64_t flags = pte & SV39_PTE_PERMISSION_MASK;
        if (!protection_flags_are_valid(flags))
                return false;

        const uintptr_t physical_address = pte_physical_address(pte);
        const uint64_t page_size = level_page_size(level);
        return physical_range_is_valid(physical_address, page_size);
}

static bool nonleaf_pte_is_valid(uint64_t pte)
{
        const uint64_t allowed = SV39_PTE_PPN_MASK | SV39_PTE_VALID;
        return (pte & SV39_PTE_VALID) != 0 && !pte_is_leaf(pte) &&
               (pte & ~allowed) == 0 && pte_physical_address(pte) != 0;
}

static uint64_t* page_table_at(uintptr_t physical_address)
{
        return (uint64_t*)memory_phys_to_virt(physical_address,
                                              (size_t)PAGE_SIZE);
}

typedef struct {
        uint64_t* parent_table;
        unsigned parent_index;
        uintptr_t child_physical;
} CreatedTable;

static void rollback_created_tables(CreatedTable* created, size_t count,
                                    Sv39AddressSpace* space)
{
        while (count != 0) {
                CreatedTable* item = &created[count - 1U];
                if (!memory_page_free(item->child_physical))
                        return;
                item->parent_table[item->parent_index] = 0;
                --space->table_pages;
                --count;
        }
}

static bool table_is_empty(const uint64_t* table)
{
        for (size_t i = 0; i < SV39_ENTRIES_PER_TABLE; ++i)
                if (table[i] != 0)
                        return false;
        return true;
}

static bool validate_table(const uint64_t* table, unsigned level,
                           size_t* table_pages, size_t* leaf_entries)
{
        if (table == NULL || table_pages == NULL || leaf_entries == NULL)
                return false;
        for (size_t i = 0; i < SV39_ENTRIES_PER_TABLE; ++i) {
                const uint64_t pte = table[i];
                if (pte == 0)
                        continue;
                if ((pte & SV39_PTE_VALID) == 0)
                        return false;

                if (pte_is_leaf(pte)) {
                        if (!leaf_pte_is_valid(pte, level))
                                return false;
                        ++*leaf_entries;
                        continue;
                }

                if (level == SV39_LOWEST_LEVEL || !nonleaf_pte_is_valid(pte))
                        return false;
                ++*table_pages;
                if (!validate_table(page_table_at(pte_physical_address(pte)),
                                    level - 1U, table_pages, leaf_entries))
                        return false;
        }
        return true;
}

static bool address_space_tables_are_valid(const Sv39AddressSpace* space)
{
        size_t table_pages = 1U;
        size_t leaf_entries = 0U;
        const uint64_t* root = page_table_at(space->root_physical);
        const bool topology_valid = root != NULL &&
                                    validate_table(root, SV39_TOP_LEVEL,
                                                   &table_pages, &leaf_entries);
        return topology_valid && table_pages == space->table_pages &&
               leaf_entries == space->leaf_entries;
}

static bool destroy_subtables(uint64_t* table, unsigned level)
{
        if (level == SV39_LOWEST_LEVEL)
                return true;

        for (size_t i = 0; i < SV39_ENTRIES_PER_TABLE; ++i) {
                const uint64_t pte = table[i];
                if (pte == 0 || pte_is_leaf(pte))
                        continue;
                if (!nonleaf_pte_is_valid(pte))
                        return false;

                const uintptr_t child_physical = pte_physical_address(pte);
                uint64_t* child = page_table_at(child_physical);
                if (child == NULL || !destroy_subtables(child, level - 1U) ||
                    !memory_page_free(child_physical))
                        return false;
                table[i] = 0;
        }
        return true;
}

bool sv39_address_space_init(Sv39AddressSpace* space)
{
        if (space == NULL || space->cookie != 0)
                return false;

        const uintptr_t irq_state = arch_irq_save();
        const uintptr_t root = memory_page_alloc();
        if (root == 0 || ((uint64_t)root > SV39_MAX_PHYSICAL_ADDRESS)) {
                if (root != 0)
                        (void)memory_page_free(root);
                arch_irq_restore(irq_state);
                return false;
        }

        if (page_table_at(root) == NULL) {
                (void)memory_page_free(root);
                arch_irq_restore(irq_state);
                return false;
        }

        *space = (Sv39AddressSpace){
                .root_physical = root,
                .table_pages = 1U,
                .leaf_entries = 0U,
                .cookie = SV39_SPACE_COOKIE,
        };
        arch_irq_restore(irq_state);
        return true;
}

bool sv39_address_space_destroy(Sv39AddressSpace* space)
{
        if (!address_space_ready(space))
                return false;

        const uintptr_t irq_state = arch_irq_save();
        if (!address_space_tables_are_valid(space)) {
                arch_irq_restore(irq_state);
                return false;
        }

        uint64_t* root = page_table_at(space->root_physical);
        const bool children_freed = root != NULL &&
                                    destroy_subtables(root, SV39_TOP_LEVEL);
        const bool root_freed = children_freed &&
                                memory_page_free(space->root_physical);
        if (root_freed) {
                *space = (Sv39AddressSpace){ 0 };
        }
        arch_irq_restore(irq_state);
        return root_freed;
}

bool sv39_map(Sv39AddressSpace* space, uint64_t virtual_address,
              uintptr_t physical_address, uint64_t page_size, uint64_t flags)
{
        unsigned target_level;
        if (!address_space_ready(space) ||
            !virtual_address_is_canonical(virtual_address) ||
            !page_size_to_level(page_size, &target_level) ||
            (virtual_address & (page_size - 1U)) != 0 ||
            !physical_range_is_valid(physical_address, page_size) ||
            !protection_flags_are_valid(flags))
                return false;

        const uintptr_t irq_state = arch_irq_save();
        uint64_t* table = page_table_at(space->root_physical);
        if (table == NULL) {
                arch_irq_restore(irq_state);
                return false;
        }
        CreatedTable created[SV39_TOP_LEVEL];
        size_t created_count = 0;
        bool success = false;

        for (unsigned level = SV39_TOP_LEVEL; level > target_level; --level) {
                const unsigned index = table_index(virtual_address, level);
                const uint64_t current = table[index];
                if (current == 0) {
                        const uintptr_t child_physical = memory_page_alloc();
                        if (child_physical == 0 ||
                            (uint64_t)child_physical >
                                    SV39_MAX_PHYSICAL_ADDRESS) {
                                if (child_physical != 0)
                                        (void)memory_page_free(child_physical);
                                goto done;
                        }
                        uint64_t* child_table = page_table_at(child_physical);
                        if (child_table == NULL) {
                                (void)memory_page_free(child_physical);
                                goto done;
                        }
                        created[created_count++] = (CreatedTable){
                                .parent_table = table,
                                .parent_index = index,
                                .child_physical = child_physical,
                        };
                        table[index] = make_nonleaf_pte(child_physical);
                        ++space->table_pages;
                        table = child_table;
                        continue;
                }

                if (pte_is_leaf(current) || !nonleaf_pte_is_valid(current))
                        goto done;
                table = page_table_at(pte_physical_address(current));
                if (table == NULL)
                        goto done;
        }

        {
                const unsigned index =
                        table_index(virtual_address, target_level);
                if (table[index] != 0)
                        goto done;
                table[index] = make_leaf_pte(physical_address, flags);
                ++space->leaf_entries;
                success = true;
        }

done:
        if (!success && created_count != 0)
                rollback_created_tables(created, created_count, space);
        arch_irq_restore(irq_state);
        return success;
}

bool sv39_unmap(Sv39AddressSpace* space, uint64_t virtual_address,
                Sv39Translation* removed)
{
        if (!address_space_ready(space) ||
            !virtual_address_is_canonical(virtual_address))
                return false;

        const uintptr_t irq_state = arch_irq_save();
        uint64_t* table = page_table_at(space->root_physical);
        if (table == NULL) {
                arch_irq_restore(irq_state);
                return false;
        }
        CreatedTable path[SV39_TOP_LEVEL];
        size_t path_count = 0;
        bool success = false;

        for (unsigned level = SV39_TOP_LEVEL;; --level) {
                const unsigned index = table_index(virtual_address, level);
                const uint64_t pte = table[index];
                if (pte == 0 || (pte & SV39_PTE_VALID) == 0)
                        goto done;

                if (pte_is_leaf(pte)) {
                        if (!leaf_pte_is_valid(pte, level))
                                goto done;
                        const uint64_t page_size = level_page_size(level);
                        const uintptr_t physical_base =
                                pte_physical_address(pte);
                        const uint64_t flags = pte & SV39_PTE_PERMISSION_MASK;
                        table[index] = 0;
                        --space->leaf_entries;

                        if (removed != NULL) {
                                *removed = (Sv39Translation){
                                        .physical_address =
                                                physical_base +
                                                (uintptr_t)(virtual_address &
                                                            (page_size - 1U)),
                                        .page_size = page_size,
                                        .flags = flags,
                                };
                        }

                        while (path_count != 0) {
                                CreatedTable* parent = &path[path_count - 1U];
                                uint64_t* child =
                                        page_table_at(parent->child_physical);
                                if (child == NULL || !table_is_empty(child))
                                        break;
                                if (!memory_page_free(parent->child_physical))
                                        break;
                                parent->parent_table[parent->parent_index] = 0;
                                --space->table_pages;
                                --path_count;
                        }
                        success = true;
                        goto done;
                }

                if (level == SV39_LOWEST_LEVEL || !nonleaf_pte_is_valid(pte))
                        goto done;
                path[path_count++] = (CreatedTable){
                        .parent_table = table,
                        .parent_index = index,
                        .child_physical = pte_physical_address(pte),
                };
                table = page_table_at(path[path_count - 1U].child_physical);
                if (table == NULL)
                        goto done;
        }

done:
        arch_irq_restore(irq_state);
        return success;
}

bool sv39_translate(const Sv39AddressSpace* space, uint64_t virtual_address,
                    Sv39Translation* out)
{
        if (!address_space_ready(space) || out == NULL ||
            !virtual_address_is_canonical(virtual_address))
                return false;

        const uintptr_t irq_state = arch_irq_save();
        const uint64_t* table = page_table_at(space->root_physical);
        if (table == NULL) {
                arch_irq_restore(irq_state);
                return false;
        }
        bool success = false;

        for (unsigned level = SV39_TOP_LEVEL;; --level) {
                const uint64_t pte = table[table_index(virtual_address, level)];
                if (pte == 0 || (pte & SV39_PTE_VALID) == 0)
                        break;

                if (pte_is_leaf(pte)) {
                        if (!leaf_pte_is_valid(pte, level))
                                break;
                        const uint64_t page_size = level_page_size(level);
                        const uintptr_t physical_base =
                                pte_physical_address(pte);
                        const uint64_t offset = virtual_address &
                                                (page_size - 1U);
                        *out = (Sv39Translation){
                                .physical_address =
                                        physical_base + (uintptr_t)offset,
                                .page_size = page_size,
                                .flags = pte & SV39_PTE_PERMISSION_MASK,
                        };
                        success = true;
                        break;
                }

                if (level == SV39_LOWEST_LEVEL || !nonleaf_pte_is_valid(pte))
                        break;
                table = page_table_at(pte_physical_address(pte));
                if (table == NULL)
                        break;
        }

        arch_irq_restore(irq_state);
        return success;
}

bool sv39_get_info(const Sv39AddressSpace* space, Sv39Info* out)
{
        if (!address_space_ready(space) || out == NULL)
                return false;
        const uintptr_t irq_state = arch_irq_save();
        *out = (Sv39Info){
                .table_pages = space->table_pages,
                .leaf_entries = space->leaf_entries,
        };
        arch_irq_restore(irq_state);
        return true;
}

bool sv39_validate(const Sv39AddressSpace* space)
{
        if (!address_space_ready(space))
                return false;
        const uintptr_t irq_state = arch_irq_save();
        const bool valid = address_space_tables_are_valid(space);
        arch_irq_restore(irq_state);
        return valid;
}

bool sv39_build_satp(const Sv39AddressSpace* space, uint16_t asid,
                     uint64_t* satp_out)
{
        if (!address_space_ready(space) || satp_out == NULL ||
            ((uint64_t)space->root_physical >> 12) > SV39_PPN_MASK)
                return false;

        const uintptr_t irq_state = arch_irq_save();
        *satp_out = SV39_SATP_MODE | ((uint64_t)asid << SV39_SATP_ASID_SHIFT) |
                    ((uint64_t)space->root_physical >> 12);
        arch_irq_restore(irq_state);
        return true;
}

bool sv39_selftest(void)
{
        MemoryInfo before;
        MemoryInfo after;
        Sv39AddressSpace space = { 0 };
        Sv39Info info;
        Sv39Translation translation;
        uint64_t satp;

        if (!memory_get_info(&before) || !sv39_address_space_init(&space))
                return false;

        const uintptr_t root_page = space.root_physical;
        bool passed = !sv39_address_space_init(&space) &&
                      space.root_physical == root_page &&
                      sv39_build_satp(&space, UINT16_C(0x1234), &satp) &&
                      (satp >> 60) == 8U &&
                      ((satp >> SV39_SATP_ASID_SHIFT) & UINT64_C(0xffff)) ==
                              0x1234U &&
                      (satp & SV39_PPN_MASK) ==
                              ((uint64_t)space.root_physical >> 12);

        /* Invalid inputs must not allocate page-table pages or alter mappings. */
        passed = passed &&
                 !sv39_map(&space, UINT64_C(0x0000008000000000),
                           (uintptr_t)UINT64_C(0x80200000), SV39_PAGE_4K,
                           SV39_FLAG_READ) &&
                 !sv39_map(&space, UINT64_C(0x0000000020000001),
                           (uintptr_t)UINT64_C(0x80400000), SV39_PAGE_2M,
                           SV39_FLAG_READ) &&
                 !sv39_map(&space, UINT64_C(0x0000000020000000),
                           (uintptr_t)UINT64_C(0x80401000), SV39_PAGE_2M,
                           SV39_FLAG_READ) &&
                 !sv39_map(&space, UINT64_C(0x0000000020000000),
                           (uintptr_t)UINT64_C(0x80400000), SV39_PAGE_2M,
                           SV39_FLAG_WRITE) &&
                 !sv39_map(&space, UINT64_C(0x0000000020000000),
                           (uintptr_t)UINT64_C(0x80400000), SV39_PAGE_2M, 0) &&
                 !sv39_map(&space, UINT64_C(0x0000000020000000),
                           (uintptr_t)UINT64_C(0x0100000000000000),
                           SV39_PAGE_2M, SV39_FLAG_READ);

        passed = passed &&
                 sv39_map(&space, UINT64_C(0x0000000012345000),
                          (uintptr_t)UINT64_C(0x80234000), SV39_PAGE_4K,
                          SV39_FLAG_READ | SV39_FLAG_WRITE) &&
                 sv39_map(&space, UINT64_C(0x0000000020000000),
                          (uintptr_t)UINT64_C(0x80400000), SV39_PAGE_2M,
                          SV39_FLAG_READ | SV39_FLAG_EXEC) &&
                 sv39_map(&space, UINT64_C(0x0000000040000000),
                          (uintptr_t)UINT64_C(0x80000000), SV39_PAGE_1G,
                          SV39_FLAG_READ) &&
                 sv39_map(&space, UINT64_C(0xffffffc000001000),
                          (uintptr_t)UINT64_C(0x80601000), SV39_PAGE_4K,
                          SV39_FLAG_READ | SV39_FLAG_USER) &&
                 sv39_validate(&space);

        passed = passed &&
                 sv39_translate(&space, UINT64_C(0x0000000012345123),
                                &translation) &&
                 translation.physical_address ==
                         (uintptr_t)UINT64_C(0x80234123) &&
                 translation.page_size == SV39_PAGE_4K &&
                 translation.flags == (SV39_FLAG_READ | SV39_FLAG_WRITE) &&
                 sv39_translate(&space, UINT64_C(0x0000000020123456),
                                &translation) &&
                 translation.physical_address ==
                         (uintptr_t)UINT64_C(0x80523456) &&
                 translation.page_size == SV39_PAGE_2M &&
                 translation.flags == (SV39_FLAG_READ | SV39_FLAG_EXEC) &&
                 sv39_translate(&space, UINT64_C(0x0000000041234567),
                                &translation) &&
                 translation.physical_address ==
                         (uintptr_t)UINT64_C(0x81234567) &&
                 translation.page_size == SV39_PAGE_1G &&
                 sv39_translate(&space, UINT64_C(0xffffffc000001abc),
                                &translation) &&
                 translation.physical_address ==
                         (uintptr_t)UINT64_C(0x80601abc) &&
                 !sv39_translate(&space, UINT64_C(0x0000000030000000),
                                 &translation) &&
                 !sv39_translate(&space, UINT64_C(0x0000008000000000),
                                 &translation);

        /* Parent/child overlap and duplicate mappings are rejected. */
        passed = passed &&
                 !sv39_map(&space, UINT64_C(0x0000000012345000),
                           (uintptr_t)UINT64_C(0x80700000), SV39_PAGE_4K,
                           SV39_FLAG_READ) &&
                 !sv39_map(&space, UINT64_C(0x0000000000000000),
                           (uintptr_t)UINT64_C(0x80800000), SV39_PAGE_1G,
                           SV39_FLAG_READ) &&
                 !sv39_map(&space, UINT64_C(0x0000000040001000),
                           (uintptr_t)UINT64_C(0x80900000), SV39_PAGE_4K,
                           SV39_FLAG_READ) &&
                 !sv39_map(&space, UINT64_C(0x0000000012200000),
                           (uintptr_t)UINT64_C(0x80a00000), SV39_PAGE_2M,
                           SV39_FLAG_READ) &&
                 !sv39_map(&space, UINT64_C(0x0000000020100000),
                           (uintptr_t)UINT64_C(0x80b00000), SV39_PAGE_4K,
                           SV39_FLAG_READ) &&
                 !sv39_map(&space, UINT64_C(0x0000000020000000),
                           (uintptr_t)UINT64_C(0x80400000), UINT64_C(8192),
                           SV39_FLAG_READ) &&
                 sv39_validate(&space) && sv39_get_info(&space, &info) &&
                 info.leaf_entries == 4U && info.table_pages == 5U;

        passed = passed &&
                 sv39_unmap(&space, UINT64_C(0x0000000012345abc),
                            &translation) &&
                 translation.page_size == SV39_PAGE_4K &&
                 translation.physical_address ==
                         (uintptr_t)UINT64_C(0x80234abc) &&
                 sv39_unmap(&space, UINT64_C(0x0000000020123456),
                            &translation) &&
                 translation.page_size == SV39_PAGE_2M &&
                 translation.physical_address ==
                         (uintptr_t)UINT64_C(0x80523456) &&
                 sv39_unmap(&space, UINT64_C(0x0000000041234567),
                            &translation) &&
                 translation.page_size == SV39_PAGE_1G &&
                 translation.physical_address ==
                         (uintptr_t)UINT64_C(0x81234567) &&
                 sv39_unmap(&space, UINT64_C(0xffffffc000001abc),
                            &translation) &&
                 translation.page_size == SV39_PAGE_4K &&
                 sv39_validate(&space) && sv39_get_info(&space, &info) &&
                 info.leaf_entries == 0U && info.table_pages == 1U &&
                 !sv39_unmap(&space, UINT64_C(0x0000000012345000), NULL);

        if (!sv39_address_space_destroy(&space))
                passed = false;
        if (space.cookie != 0 || space.root_physical != 0)
                passed = false;
        if (!memory_get_info(&after) || after.free_pages != before.free_pages)
                passed = false;
        return passed;
}
