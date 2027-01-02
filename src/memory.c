#include "memory.h"

#include "vm_layout.h"

/*
 * Phase 4.1: small freestanding FDT reader and a bitmap physical page
 * allocator. The allocator manages a physical-address span of at most 4 GiB (1M
 * pages). It is a physical allocator, not a virtual-memory subsystem. It
 * returns PAs; memory_phys_to_virt() controls CPU access before and after
 * direct-map activation. All discovered reservations are excluded before
 * allocation starts.
 */

enum {
        FDT_MAGIC = 0xd00dfeedU,
        FDT_BEGIN_NODE = 1U,
        FDT_END_NODE = 2U,
        FDT_PROP = 3U,
        FDT_NOP = 4U,
        FDT_END = 9U,
        FDT_MAX_DEPTH = 32,
        FDT_MAX_RANGES = 32,
        /* 32 RAM banks split by 32 no-map carveouts can yield at most 1056 runs. */
        FDT_MAX_RAM_REGIONS = FDT_MAX_RANGES * (FDT_MAX_RANGES + 1),
        FDT_HEADER_SIZE = 40,
        FDT_MAX_TOTAL_SIZE = 2U * 1024U * 1024U,
        MAX_PHYS_PAGES = 1024U * 1024U,
        BITMAP_BYTES = MAX_PHYS_PAGES / 8U,
};

#define FDT_MEMORY_STRING          "memory"
#define FDT_RESERVED_MEMORY_STRING "reserved-memory"
#define FDT_STATUS_DISABLED        "disabled"

_Static_assert((MAX_PHYS_PAGES % 8U) == 0, "bitmap must be byte aligned");

static uint8_t usable_bitmap[BITMAP_BYTES];
static uint8_t allocated_bitmap[BITMAP_BYTES];
static uintptr_t phys_base;
static uintptr_t phys_limit;
static size_t scan_hint;
static uint64_t managed_pages;
static uint64_t free_pages;
static MemoryInfo memory_info;
static MemoryRange ram_regions[FDT_MAX_RAM_REGIONS];
static size_t ram_region_count;
static MemoryReservation firmware_reservations[FDT_MAX_RANGES];
static size_t firmware_reservation_count;
static bool allocator_ready;
static bool direct_map_active;
static MemoryInitError last_init_error = MEMORY_INIT_OK;

typedef struct {
        uint64_t start;
        uint64_t size;
} PhysRange;

typedef struct {
        const uint8_t* blob;
        uint32_t total_size;
        uint32_t version;
        uint32_t structure_offset;
        uint32_t structure_size;
        uint32_t strings_offset;
        uint32_t strings_size;
} FdtView;

typedef struct {
        bool is_memory;
        bool is_reserved_parent;
        bool in_reserved_memory;
        bool disabled;
        bool reserved_ranges_seen;
        bool no_map;
        bool reusable;
        bool reserved_size_seen;
        uint8_t reg_address_cells;
        uint8_t reg_size_cells;
        uint8_t child_address_cells;
        uint8_t child_size_cells;
        const uint8_t* reg;
        uint32_t reg_length;
} FdtNode;

typedef struct {
        PhysRange memory[FDT_MAX_RANGES];
        PhysRange reserved[FDT_MAX_RANGES];
        PhysRange firmware_reserved[FDT_MAX_RANGES];
        PhysRange no_map[FDT_MAX_RANGES];
        size_t memory_count;
        size_t reserved_count;
        size_t firmware_reserved_count;
        size_t no_map_count;
        size_t reserved_memory_region_count;
        size_t reserved_memory_no_map_count;
        bool reserved_memory_node_seen;
} FdtRanges;

static uint32_t read_be32(const uint8_t* p)
{
        return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
               ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t read_be64(const uint8_t* p)
{
        return ((uint64_t)read_be32(p) << 32) | read_be32(p + 4);
}

static bool add_u64(uint64_t a, uint64_t b, uint64_t* out)
{
        if (UINT64_MAX - a < b)
                return false;
        *out = a + b;
        return true;
}

static bool range_append(PhysRange* ranges, size_t* count, uint64_t start,
                         uint64_t size)
{
        uint64_t end;
        if (size == 0 || !add_u64(start, size, &end) ||
            *count >= FDT_MAX_RANGES)
                return false;
        ranges[*count] = (PhysRange){ .start = start, .size = size };
        ++*count;
        return true;
}

static bool fdt_view_init(const void* blob_pointer, FdtView* view)
{
        if (blob_pointer == NULL || view == NULL)
                return false;
        const uintptr_t address = (uintptr_t)blob_pointer;
        if ((address & 7U) != 0)
                return false;

        const uint8_t* blob = blob_pointer;
        if (UINTPTR_MAX - address < FDT_HEADER_SIZE ||
            read_be32(blob) != FDT_MAGIC)
                return false;
        const uint32_t total = read_be32(blob + 4);
        const uint32_t struct_offset = read_be32(blob + 8);
        const uint32_t strings_offset = read_be32(blob + 12);
        const uint32_t reserve_offset = read_be32(blob + 16);
        const uint32_t version = read_be32(blob + 20);
        const uint32_t last_compatible_version = read_be32(blob + 24);
        const uint32_t strings_size = read_be32(blob + 32);
        const uint32_t struct_size =
                version >= 17U ? read_be32(blob + 36) :
                                 (strings_offset >= struct_offset ?
                                          strings_offset - struct_offset :
                                          0U);

        if (total < FDT_HEADER_SIZE || total > FDT_MAX_TOTAL_SIZE ||
            UINTPTR_MAX - address < total || version < 16U ||
            last_compatible_version > 17U || struct_offset > total ||
            strings_offset > total || reserve_offset > total ||
            struct_size > total - struct_offset ||
            strings_size > total - strings_offset ||
            reserve_offset < FDT_HEADER_SIZE ||
            reserve_offset >= struct_offset ||
            struct_offset + struct_size > strings_offset)
                return false;

        /* The FDT reservation map is an array of 64-bit address/size pairs. */
        if ((reserve_offset & 7U) != 0 || reserve_offset > total - 16U)
                return false;

        view->blob = blob;
        view->total_size = total;
        view->version = version;
        view->structure_offset = struct_offset;
        view->structure_size = struct_size;
        view->strings_offset = strings_offset;
        view->strings_size = strings_size;
        return true;
}

static bool fdt_property_name(const FdtView* view, uint32_t name_offset,
                              const char** name_out)
{
        if (name_offset >= view->strings_size)
                return false;
        const char* name =
                (const char*)(view->blob + view->strings_offset + name_offset);
        const uint32_t remaining = view->strings_size - name_offset;
        bool terminated = false;
        for (uint32_t i = 0; i < remaining; ++i) {
                if (name[i] == '\0') {
                        terminated = true;
                        break;
                }
        }
        if (!terminated)
                return false;
        *name_out = name;
        return true;
}

static bool string_equals(const uint8_t* value, uint32_t length,
                          const char* expected)
{
        size_t i = 0;
        while (expected[i] != '\0') {
                if (i >= length || value[i] != (uint8_t)expected[i])
                        return false;
                ++i;
        }
        return i < length && value[i] == 0;
}

static bool cstring_equals(const char* value, const char* expected)
{
        size_t i = 0;
        while (value[i] != '\0' && expected[i] != '\0') {
                if (value[i] != expected[i])
                        return false;
                ++i;
        }
        return value[i] == '\0' && expected[i] == '\0';
}

static bool parse_reg_property(const uint8_t* reg, uint32_t length,
                               uint8_t address_cells, uint8_t size_cells,
                               PhysRange* ranges, size_t* count)
{
        if (reg == NULL || address_cells == 0 || address_cells > 2U ||
            size_cells == 0 || size_cells > 2U)
                return false;
        const uint32_t tuple_cells =
                (uint32_t)address_cells + (uint32_t)size_cells;
        const uint32_t tuple_bytes = tuple_cells * 4U;
        if (tuple_bytes == 0 || (length % tuple_bytes) != 0)
                return false;

        for (uint32_t offset = 0; offset < length; offset += tuple_bytes) {
                uint64_t start = 0;
                uint64_t size = 0;
                for (uint8_t i = 0; i < address_cells; ++i)
                        start = (start << 32) |
                                read_be32(reg + offset + (uint32_t)i * 4U);
                const uint32_t size_offset =
                        offset + (uint32_t)address_cells * 4U;
                for (uint8_t i = 0; i < size_cells; ++i)
                        size = (size << 32) |
                               read_be32(reg + size_offset + (uint32_t)i * 4U);
                if (size != 0 && !range_append(ranges, count, start, size))
                        return false;
        }
        return true;
}

static bool parse_fdt_structure(const FdtView* view, FdtRanges* ranges)
{
        FdtNode nodes[FDT_MAX_DEPTH];
        size_t depth = 0;
        bool root_seen = false;
        bool ended = false;
        uint32_t offset = view->structure_offset;
        const uint32_t structure_end =
                view->structure_offset + view->structure_size;

        while (offset <= structure_end && structure_end - offset >= 4U) {
                const uint32_t token = read_be32(view->blob + offset);
                offset += 4U;

                if (token == FDT_BEGIN_NODE) {
                        if (depth >= FDT_MAX_DEPTH)
                                return false;
                        const uint32_t name_start = offset;
                        while (offset < structure_end &&
                               view->blob[offset] != 0)
                                ++offset;
                        if (offset >= structure_end)
                                return false;
                        const uint32_t name_length = offset - name_start;
                        ++offset;
                        offset = (offset + 3U) & ~UINT32_C(3);
                        if (offset > structure_end)
                                return false;

                        FdtNode node = { 0 };
                        if (depth == 0) {
                                if (root_seen || name_length != 0)
                                        return false;
                                root_seen = true;
                                node.child_address_cells = 2;
                                node.child_size_cells = 1;
                        } else {
                                const FdtNode* parent = &nodes[depth - 1U];
                                node.reg_address_cells =
                                        parent->child_address_cells;
                                node.reg_size_cells = parent->child_size_cells;
                                node.child_address_cells =
                                        node.reg_address_cells;
                                node.child_size_cells = node.reg_size_cells;
                                node.in_reserved_memory =
                                        parent->in_reserved_memory ||
                                        parent->is_reserved_parent;
                                if (depth == 1U &&
                                    name_length ==
                                            (uint32_t)(sizeof(FDT_RESERVED_MEMORY_STRING) -
                                                       1U)) {
                                        const char* node_name =
                                                (const char*)(view->blob +
                                                              name_start);
                                        node.is_reserved_parent = cstring_equals(
                                                node_name,
                                                FDT_RESERVED_MEMORY_STRING);
                                        if (node.is_reserved_parent) {
                                                if (ranges->reserved_memory_node_seen)
                                                        return false;
                                                ranges->reserved_memory_node_seen =
                                                        true;
                                        }
                                }
                        }
                        nodes[depth++] = node;
                } else if (token == FDT_END_NODE) {
                        if (depth == 0)
                                return false;
                        FdtNode* node = &nodes[depth - 1U];
                        if (node->is_reserved_parent &&
                            !node->reserved_ranges_seen)
                                return false;
                        if (!node->disabled && node->in_reserved_memory &&
                            (node->reserved_size_seen ||
                             (node->no_map && node->reusable) ||
                             (node->no_map && node->reg == NULL)))
                                return false;
                        if (!node->disabled && node->is_memory &&
                            node->reg != NULL) {
                                if (!parse_reg_property(node->reg,
                                                        node->reg_length,
                                                        node->reg_address_cells,
                                                        node->reg_size_cells,
                                                        ranges->memory,
                                                        &ranges->memory_count))
                                        return false;
                        }
                        if (!node->disabled && node->in_reserved_memory &&
                            node->reg != NULL) {
                                const size_t reserved_before =
                                        ranges->reserved_count;
                                if (!parse_reg_property(
                                            node->reg, node->reg_length,
                                            node->reg_address_cells,
                                            node->reg_size_cells,
                                            ranges->reserved,
                                            &ranges->reserved_count))
                                        return false;
                                ranges->reserved_memory_region_count +=
                                        ranges->reserved_count -
                                        reserved_before;
                                if (!parse_reg_property(
                                            node->reg, node->reg_length,
                                            node->reg_address_cells,
                                            node->reg_size_cells,
                                            ranges->firmware_reserved,
                                            &ranges->firmware_reserved_count))
                                        return false;
                                if (node->no_map) {
                                        const size_t no_map_before =
                                                ranges->no_map_count;
                                        if (!parse_reg_property(
                                                    node->reg, node->reg_length,
                                                    node->reg_address_cells,
                                                    node->reg_size_cells,
                                                    ranges->no_map,
                                                    &ranges->no_map_count))
                                                return false;
                                        ranges->reserved_memory_no_map_count +=
                                                ranges->no_map_count -
                                                no_map_before;
                                }
                        }
                        --depth;
                } else if (token == FDT_PROP) {
                        if (depth == 0 || structure_end - offset < 8U)
                                return false;
                        const uint32_t length = read_be32(view->blob + offset);
                        const uint32_t name_offset =
                                read_be32(view->blob + offset + 4U);
                        offset += 8U;
                        if (length > structure_end - offset)
                                return false;
                        const uint8_t* value = view->blob + offset;
                        const char* name;
                        if (!fdt_property_name(view, name_offset, &name))
                                return false;
                        FdtNode* node = &nodes[depth - 1U];

                        if (cstring_equals(name, "#address-cells") &&
                            length == 4U) {
                                const uint32_t cells = read_be32(value);
                                /* PCI buses legitimately use three address cells.  Preserve
         * that bus context while scanning unrelated nodes; RAM and
         * reserved-memory reg tuples remain limited to 1-2 cells by
         * parse_reg_property(). */
                                if (cells > 4U)
                                        return false;
                                node->child_address_cells = (uint8_t)cells;
                        } else if (cstring_equals(name, "#size-cells") &&
                                   length == 4U) {
                                const uint32_t cells = read_be32(value);
                                if (cells > 2U)
                                        return false;
                                node->child_size_cells = (uint8_t)cells;
                        } else if (cstring_equals(name, "device_type")) {
                                node->is_memory = string_equals(
                                        value, length, FDT_MEMORY_STRING);
                        } else if (cstring_equals(name, "status")) {
                                node->disabled = string_equals(
                                        value, length, FDT_STATUS_DISABLED);
                        } else if (cstring_equals(name, "reg")) {
                                node->reg = value;
                                node->reg_length = length;
                        } else if (node->is_reserved_parent &&
                                   cstring_equals(name, "ranges")) {
                                /* This implementation supports identity-mapped reservations. */
                                if (length != 0U)
                                        return false;
                                node->reserved_ranges_seen = true;
                        } else if (node->in_reserved_memory &&
                                   cstring_equals(name, "no-map")) {
                                if (length != 0U)
                                        return false;
                                node->no_map = true;
                        } else if (node->in_reserved_memory &&
                                   cstring_equals(name, "reusable")) {
                                if (length != 0U)
                                        return false;
                                node->reusable = true;
                        } else if (node->in_reserved_memory &&
                                   cstring_equals(name, "size")) {
                                /* Dynamic reserved-memory allocation is not implemented. */
                                node->reserved_size_seen = true;
                        }
                        offset += (length + 3U) & ~UINT32_C(3);
                        if (offset > structure_end)
                                return false;
                } else if (token == FDT_NOP) {
                        continue;
                } else if (token == FDT_END) {
                        ended = true;
                        break;
                } else {
                        return false;
                }
        }

        const bool structure_boundary_ok = view->version < 17U ||
                                           offset == structure_end;
        return ended && structure_boundary_ok && root_seen && depth == 0 &&
               ranges->memory_count != 0;
}

static bool parse_fdt_reservations(const FdtView* view, FdtRanges* ranges)
{
        const uint32_t reserve_offset = read_be32(view->blob + 16U);
        uint32_t offset = reserve_offset;
        /* The reservation map must end before the structure block begins. */
        const uint32_t maximum = view->structure_offset;
        for (size_t entry = 0; entry < FDT_MAX_RANGES; ++entry) {
                if (offset > maximum || maximum - offset < 16U)
                        return false;
                const uint64_t start = read_be64(view->blob + offset);
                const uint64_t size = read_be64(view->blob + offset + 8U);
                offset += 16U;
                if (start == 0 && size == 0)
                        return true;
                if (!range_append(ranges->reserved, &ranges->reserved_count,
                                  start, size))
                        return false;
        }
        return false;
}

static uintptr_t align_down_page(uint64_t value)
{
        return (uintptr_t)(value & ~(PAGE_SIZE - 1U));
}

static bool align_up_page(uint64_t value, uintptr_t* out)
{
        uint64_t adjusted;
        if (!add_u64(value, PAGE_SIZE - 1U, &adjusted))
                return false;
        *out = (uintptr_t)(adjusted & ~(PAGE_SIZE - 1U));
        return true;
}

/* Build page-aligned RAM intervals eligible for the ordinary direct map.
 * Merge overlapping banks first, then subtract no-map carveouts so a physical
 * page is never mapped twice or mapped contrary to its FDT attributes.
 */
static bool prepare_ram_regions(const FdtRanges* ranges)
{
        ram_region_count = 0;

        for (size_t i = 0; i < ranges->memory_count; ++i) {
                uint64_t raw_end;
                uintptr_t base;
                if (!add_u64(ranges->memory[i].start, ranges->memory[i].size,
                             &raw_end) ||
                    !align_up_page(ranges->memory[i].start, &base))
                        return false;
                const uintptr_t limit = align_down_page(raw_end);
                if (base >= limit)
                        continue;
                if (ram_region_count >= FDT_MAX_RAM_REGIONS)
                        return false;

                size_t position = ram_region_count;
                while (position != 0 &&
                       ram_regions[position - 1U].base > base) {
                        ram_regions[position] = ram_regions[position - 1U];
                        --position;
                }
                ram_regions[position] =
                        (MemoryRange){ .base = base, .limit = limit };
                ++ram_region_count;
        }

        size_t merged = 0;
        for (size_t i = 0; i < ram_region_count; ++i) {
                const MemoryRange current = ram_regions[i];
                if (merged != 0 &&
                    current.base <= ram_regions[merged - 1U].limit) {
                        if (current.limit > ram_regions[merged - 1U].limit)
                                ram_regions[merged - 1U].limit = current.limit;
                        continue;
                }
                ram_regions[merged++] = current;
        }
        ram_region_count = merged;

        /* no-map reservations must be absent from the ordinary RAM direct map. */
        for (size_t hole_index = 0; hole_index < ranges->no_map_count;
             ++hole_index) {
                uint64_t raw_end;
                uintptr_t hole_end;
                if (!add_u64(ranges->no_map[hole_index].start,
                             ranges->no_map[hole_index].size, &raw_end) ||
                    !align_up_page(raw_end, &hole_end))
                        return false;
                const uintptr_t hole_start =
                        align_down_page(ranges->no_map[hole_index].start);

                size_t region_index = 0;
                while (region_index < ram_region_count) {
                        const MemoryRange current = ram_regions[region_index];
                        if (hole_end <= current.base ||
                            hole_start >= current.limit) {
                                ++region_index;
                                continue;
                        }

                        if (hole_start <= current.base &&
                            hole_end >= current.limit) {
                                for (size_t move = region_index + 1U;
                                     move < ram_region_count; ++move)
                                        ram_regions[move - 1U] =
                                                ram_regions[move];
                                --ram_region_count;
                                continue;
                        }
                        if (hole_start <= current.base) {
                                ram_regions[region_index].base = hole_end;
                                ++region_index;
                                continue;
                        }
                        if (hole_end >= current.limit) {
                                ram_regions[region_index].limit = hole_start;
                                ++region_index;
                                continue;
                        }

                        if (ram_region_count >= FDT_MAX_RAM_REGIONS)
                                return false;
                        for (size_t move = ram_region_count;
                             move > region_index + 1U; --move)
                                ram_regions[move] = ram_regions[move - 1U];
                        ram_regions[region_index].limit = hole_start;
                        ram_regions[region_index + 1U] = (MemoryRange){
                                .base = hole_end,
                                .limit = current.limit,
                        };
                        ++ram_region_count;
                        region_index += 2U;
                }
        }

        return ram_region_count != 0;
}

static bool bitmap_get(const uint8_t* bitmap, size_t index)
{
        return (bitmap[index >> 3] & (uint8_t)(1U << (index & 7U))) != 0;
}

static void bitmap_set(uint8_t* bitmap, size_t index)
{
        bitmap[index >> 3] |= (uint8_t)(1U << (index & 7U));
}

static void bitmap_clear(uint8_t* bitmap, size_t index)
{
        bitmap[index >> 3] &= (uint8_t)~(uint8_t)(1U << (index & 7U));
}

static void mark_range_usable(const PhysRange* range)
{
        uint64_t raw_end;
        uintptr_t start;
        uintptr_t end;
        if (!add_u64(range->start, range->size, &raw_end) ||
            !align_up_page(range->start, &start))
                return;
        end = align_down_page(raw_end);
        if (start < phys_base)
                start = phys_base;
        if (end > phys_limit)
                end = phys_limit;
        if (start >= end)
                return;

        size_t first = (size_t)((start - phys_base) / PAGE_SIZE);
        size_t last = (size_t)((end - phys_base) / PAGE_SIZE);
        for (size_t page = first; page < last; ++page)
                bitmap_set(usable_bitmap, page);
}

static void mark_range_reserved(const PhysRange* range)
{
        uint64_t raw_end;
        uintptr_t end;
        if (!add_u64(range->start, range->size, &raw_end) ||
            !align_up_page(raw_end, &end))
                return;
        uintptr_t start = align_down_page(range->start);
        if (start < phys_base)
                start = phys_base;
        if (end > phys_limit)
                end = phys_limit;
        if (start >= end)
                return;

        size_t first = (size_t)((start - phys_base) / PAGE_SIZE);
        size_t last = (size_t)((end - phys_base) / PAGE_SIZE);
        for (size_t page = first; page < last; ++page)
                bitmap_clear(usable_bitmap, page);
}

bool memory_init(uintptr_t fdt_physical_address, uintptr_t kernel_begin,
                 uintptr_t kernel_end)
{
        allocator_ready = false;
        direct_map_active = false;
        memory_info = (MemoryInfo){ 0 };
        ram_region_count = 0;
        firmware_reservation_count = 0;
        managed_pages = 0;
        free_pages = 0;
        scan_hint = 0;
        last_init_error = MEMORY_INIT_OK;

        FdtView view;
        FdtRanges ranges = { 0 };
        /* The boot ABI supplies a physical DTB address; paging is not active yet,
   * so this one early-boot read intentionally uses the identity mapping.
   */
        const void* fdt_blob = (const void*)fdt_physical_address;
        if (!fdt_view_init(fdt_blob, &view)) {
                last_init_error = MEMORY_INIT_BAD_FDT_HEADER;
                return false;
        }
        if (!parse_fdt_structure(&view, &ranges)) {
                last_init_error = MEMORY_INIT_BAD_FDT_STRUCTURE;
                return false;
        }
        if (!parse_fdt_reservations(&view, &ranges)) {
                last_init_error = MEMORY_INIT_BAD_FDT_RESERVATIONS;
                return false;
        }
        if (kernel_begin >= kernel_end) {
                last_init_error = MEMORY_INIT_BAD_KERNEL_RANGE;
                return false;
        }
        if (!prepare_ram_regions(&ranges)) {
                last_init_error = MEMORY_INIT_BAD_RAM_RANGE;
                return false;
        }

        uint64_t minimum = UINT64_MAX;
        uint64_t maximum = 0;
        uint64_t ram_bytes = 0;
        for (size_t i = 0; i < ranges.memory_count; ++i) {
                uint64_t end;
                if (!add_u64(ranges.memory[i].start, ranges.memory[i].size,
                             &end)) {
                        last_init_error = MEMORY_INIT_BAD_RAM_RANGE;
                        return false;
                }
                if (ranges.memory[i].start < minimum)
                        minimum = ranges.memory[i].start;
                if (end > maximum)
                        maximum = end;
                if (UINT64_MAX - ram_bytes < ranges.memory[i].size) {
                        last_init_error = MEMORY_INIT_BAD_RAM_RANGE;
                        return false;
                }
                ram_bytes += ranges.memory[i].size;
        }

        const uintptr_t base = align_down_page(minimum);
        uintptr_t limit;
        if (!align_up_page(maximum, &limit) || limit <= base) {
                last_init_error = MEMORY_INIT_BAD_RAM_RANGE;
                return false;
        }
        if (((limit - base) / PAGE_SIZE) > MAX_PHYS_PAGES) {
                last_init_error = MEMORY_INIT_PHYSICAL_SPAN_TOO_LARGE;
                return false;
        }

        phys_base = base;
        phys_limit = limit;
        for (size_t i = 0; i < BITMAP_BYTES; ++i) {
                usable_bitmap[i] = 0;
                allocated_bitmap[i] = 0;
        }

        for (size_t i = 0; i < ranges.memory_count; ++i)
                mark_range_usable(&ranges.memory[i]);

        const PhysRange kernel_range = {
                .start = kernel_begin,
                .size = (uint64_t)(kernel_end - kernel_begin),
        };
        const PhysRange fdt_range = {
                .start = fdt_physical_address,
                .size = view.total_size,
        };
        mark_range_reserved(&kernel_range);
        mark_range_reserved(&fdt_range);
        for (size_t i = 0; i < ranges.reserved_count; ++i)
                mark_range_reserved(&ranges.reserved[i]);

        bool zero_page_reserved = false;
        if (phys_base == 0 && phys_limit >= PAGE_SIZE &&
            bitmap_get(usable_bitmap, 0U)) {
                bitmap_clear(usable_bitmap, 0U);
                zero_page_reserved = true;
        }

        const size_t page_count =
                (size_t)((phys_limit - phys_base) / PAGE_SIZE);
        for (size_t page = 0; page < page_count; ++page) {
                if (bitmap_get(usable_bitmap, page)) {
                        ++managed_pages;
                        ++free_pages;
                }
        }
        if (free_pages == 0) {
                last_init_error = MEMORY_INIT_NO_USABLE_PAGES;
                return false;
        }

        size_t firmware_reserved_ram_regions = 0;
        for (size_t reserved_index = 0;
             reserved_index < ranges.firmware_reserved_count;
             ++reserved_index) {
                uint64_t reserved_end;
                if (!add_u64(ranges.firmware_reserved[reserved_index].start,
                             ranges.firmware_reserved[reserved_index].size,
                             &reserved_end) ||
                    ranges.firmware_reserved[reserved_index].start >
                            UINTPTR_MAX ||
                    ranges.firmware_reserved[reserved_index].size >
                            UINTPTR_MAX ||
                    reserved_end > UINTPTR_MAX) {
                        last_init_error = MEMORY_INIT_BAD_FDT_STRUCTURE;
                        return false;
                }
                firmware_reservations[reserved_index] = (MemoryReservation){
                        .physical_base =
                                (uintptr_t)ranges
                                        .firmware_reserved[reserved_index]
                                        .start,
                        .size = ranges.firmware_reserved[reserved_index].size,
                };
                for (size_t memory_index = 0;
                     memory_index < ranges.memory_count; ++memory_index) {
                        uint64_t memory_end;
                        if (!add_u64(ranges.memory[memory_index].start,
                                     ranges.memory[memory_index].size,
                                     &memory_end)) {
                                last_init_error = MEMORY_INIT_BAD_RAM_RANGE;
                                return false;
                        }
                        if (ranges.firmware_reserved[reserved_index].start <
                                    memory_end &&
                            ranges.memory[memory_index].start < reserved_end) {
                                ++firmware_reserved_ram_regions;
                                break;
                        }
                }
        }

        firmware_reservation_count = ranges.firmware_reserved_count;
        memory_info = (MemoryInfo){
                .physical_base = phys_base,
                .physical_limit = phys_limit,
                .ram_bytes = ram_bytes,
                .managed_pages = managed_pages,
                .free_pages = free_pages,
                .memory_banks = (uint32_t)ranges.memory_count,
                .reserved_regions = (uint32_t)ranges.reserved_count + 2U +
                                    (zero_page_reserved ? 1U : 0U),
                .fdt_reserved_memory_regions =
                        (uint32_t)ranges.reserved_memory_region_count,
                .fdt_reserved_memory_ram_regions =
                        (uint32_t)firmware_reserved_ram_regions,
                .fdt_reserved_memory_no_map_regions =
                        (uint32_t)ranges.reserved_memory_no_map_count,
                .fdt_reserved_memory_present = ranges.reserved_memory_node_seen,
                .fdt_size = view.total_size,
        };
        allocator_ready = true;
        return true;
}

MemoryInitError memory_last_init_error(void)
{
        return last_init_error;
}

static bool physical_range_is_direct_mappable(uintptr_t physical_address,
                                              size_t length)
{
        if (length == 0U || UINTPTR_MAX - physical_address < length)
                return false;
        const uintptr_t end = physical_address + (uintptr_t)length;
        for (size_t i = 0; i < ram_region_count; ++i) {
                const MemoryRange* region = &ram_regions[i];
                if (physical_address >= region->base && end <= region->limit)
                        return true;
        }
        return false;
}

void* memory_phys_to_virt(uintptr_t physical_address, size_t length)
{
        if (!allocator_ready ||
            !physical_range_is_direct_mappable(physical_address, length))
                return NULL;
        if (!direct_map_active)
                return (void*)physical_address;

        const uintptr_t offset = physical_address - phys_base;
        if ((uint64_t)offset >= VM_LAYOUT_DIRECT_MAP_SIZE ||
            (uint64_t)length > VM_LAYOUT_DIRECT_MAP_SIZE - (uint64_t)offset ||
            UINTPTR_MAX - (uintptr_t)VM_LAYOUT_DIRECT_MAP_BASE < offset)
                return NULL;
        const uintptr_t virtual_address =
                (uintptr_t)VM_LAYOUT_DIRECT_MAP_BASE + offset;
        if (UINTPTR_MAX - virtual_address < (uintptr_t)length)
                return NULL;
        return (void*)virtual_address;
}

bool memory_direct_map_activate(void)
{
        if (!allocator_ready || direct_map_active)
                return false;
        if ((uint64_t)(phys_limit - phys_base) > VM_LAYOUT_DIRECT_MAP_SIZE)
                return false;
        for (size_t i = 0; i < ram_region_count; ++i) {
                const uint64_t offset =
                        (uint64_t)(ram_regions[i].base - phys_base);
                const uint64_t size =
                        (uint64_t)(ram_regions[i].limit - ram_regions[i].base);
                if (offset >= VM_LAYOUT_DIRECT_MAP_SIZE ||
                    size > VM_LAYOUT_DIRECT_MAP_SIZE - offset)
                        return false;
        }
        direct_map_active = true;
        return true;
}

bool memory_direct_map_is_active(void)
{
        return direct_map_active;
}

uintptr_t memory_page_alloc_contiguous(size_t requested_pages)
{
        if (!allocator_ready || requested_pages == 0 ||
            free_pages < requested_pages)
                return 0;
        const size_t page_count =
                (size_t)((phys_limit - phys_base) / PAGE_SIZE);
        if (requested_pages > page_count)
                return 0;
        size_t found = SIZE_MAX;
        const size_t starts[2] = { scan_hint, 0 };
        const size_t limits[2] = { page_count, scan_hint };
        for (size_t pass = 0; pass < 2U && found == SIZE_MAX; ++pass) {
                const size_t begin = starts[pass];
                const size_t limit = limits[pass];
                if (limit < begin || limit - begin < requested_pages)
                        continue;
                size_t candidate = begin;
                while (candidate <= limit - requested_pages) {
                        size_t run = 0;
                        while (run < requested_pages &&
                               bitmap_get(usable_bitmap, candidate + run) &&
                               !bitmap_get(allocated_bitmap, candidate + run))
                                ++run;
                        if (run == requested_pages) {
                                found = candidate;
                                break;
                        }
                        candidate += run + 1U;
                }
        }
        if (found == SIZE_MAX)
                return 0;
        for (size_t i = 0; i < requested_pages; ++i) {
                const size_t index = found + i;
                bitmap_set(allocated_bitmap, index);
                const uintptr_t address =
                        phys_base + (uintptr_t)index * PAGE_SIZE;
                volatile uint64_t* words =
                        (volatile uint64_t*)memory_phys_to_virt(
                                address, (size_t)PAGE_SIZE);
                if (words == NULL) {
                        bitmap_clear(allocated_bitmap, index);
                        for (size_t rollback = 0; rollback < i; ++rollback)
                                bitmap_clear(allocated_bitmap,
                                             found + rollback);
                        return 0;
                }
                for (size_t word = 0;
                     word < (size_t)(PAGE_SIZE / sizeof(uint64_t)); ++word)
                        words[word] = 0;
        }
        free_pages -= requested_pages;
        scan_hint = (found + requested_pages) % page_count;
        return phys_base + (uintptr_t)found * PAGE_SIZE;
}

uintptr_t memory_page_alloc(void)
{
        return memory_page_alloc_contiguous(1U);
}

bool memory_page_free_contiguous(uintptr_t physical_address,
                                 size_t requested_pages)
{
        if (!allocator_ready || requested_pages == 0 ||
            (physical_address & (uintptr_t)(PAGE_SIZE - 1U)) != 0 ||
            physical_address < phys_base || physical_address >= phys_limit)
                return false;
        const size_t first =
                (size_t)((physical_address - phys_base) / PAGE_SIZE);
        const size_t page_count =
                (size_t)((phys_limit - phys_base) / PAGE_SIZE);
        if (requested_pages > page_count - first)
                return false;
        for (size_t i = 0; i < requested_pages; ++i) {
                const size_t index = first + i;
                if (!bitmap_get(usable_bitmap, index) ||
                    !bitmap_get(allocated_bitmap, index))
                        return false;
        }
        for (size_t i = 0; i < requested_pages; ++i)
                bitmap_clear(allocated_bitmap, first + i);
        free_pages += requested_pages;
        if (first < scan_hint)
                scan_hint = first;
        return true;
}

bool memory_page_free(uintptr_t physical_address)
{
        return memory_page_free_contiguous(physical_address, 1U);
}

bool memory_get_info(MemoryInfo* out)
{
        if (!allocator_ready || out == NULL)
                return false;
        *out = memory_info;
        out->free_pages = free_pages;
        return true;
}

size_t memory_get_ram_region_count(void)
{
        return allocator_ready ? ram_region_count : 0;
}

bool memory_get_ram_region(size_t index, MemoryRange* out)
{
        if (!allocator_ready || out == NULL || index >= ram_region_count)
                return false;
        *out = ram_regions[index];
        return true;
}

size_t memory_get_firmware_reservation_count(void)
{
        return allocator_ready ? firmware_reservation_count : 0U;
}

bool memory_get_firmware_reservation(size_t index, MemoryReservation* out)
{
        if (!allocator_ready || out == NULL ||
            index >= firmware_reservation_count)
                return false;
        *out = firmware_reservations[index];
        return true;
}

bool memory_selftest(void)
{
        if (!allocator_ready)
                return false;
        const uint64_t before = free_pages;
        const uintptr_t first = memory_page_alloc();
        if (first == 0)
                return false;
        const uintptr_t second = memory_page_alloc();
        if (second == 0) {
                (void)memory_page_free(first);
                return false;
        }
        if (first == second || (first & (PAGE_SIZE - 1U)) != 0 ||
            (second & (PAGE_SIZE - 1U)) != 0) {
                (void)memory_page_free(first);
                (void)memory_page_free(second);
                return false;
        }

        const volatile uint64_t* first_words =
                (const volatile uint64_t*)memory_phys_to_virt(
                        first, (size_t)PAGE_SIZE);
        const volatile uint64_t* second_words =
                (const volatile uint64_t*)memory_phys_to_virt(
                        second, (size_t)PAGE_SIZE);
        if (first_words == NULL || second_words == NULL) {
                (void)memory_page_free(first);
                (void)memory_page_free(second);
                return false;
        }
        bool zeroed = true;
        for (size_t i = 0; i < 8U; ++i) {
                if (first_words[i] != 0 || second_words[i] != 0)
                        zeroed = false;
        }
        ((volatile uint64_t*)first_words)[0] = UINT64_C(0x504147454652414d);
        ((volatile uint64_t*)second_words)[0] = UINT64_C(0x5a434c504f534d45);
        const bool contents_ok =
                first_words[0] == UINT64_C(0x504147454652414d) &&
                second_words[0] == UINT64_C(0x5a434c504f534d45);

        const bool first_freed = memory_page_free(first);
        const bool second_freed = memory_page_free(second);
        const bool double_free_rejected = !memory_page_free(first);
        const bool unaligned_rejected = !memory_page_free(first + 8U);
        const uintptr_t run = memory_page_alloc_contiguous(2U);
        const bool contiguous_ok = run != 0 &&
                                   memory_page_free_contiguous(run, 2U);
        return zeroed && contents_ok && first_freed && second_freed &&
               double_free_rejected && unaligned_rejected && contiguous_ok &&
               free_pages == before;
}
