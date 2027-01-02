#include "types.h"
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
    FDT_MAGIC      = 0xd00dfeedU,
    FDT_BEGIN_NODE = 1U,
    FDT_END_NODE   = 2U,
    FDT_PROP       = 3U,
    FDT_NOP        = 4U,
    FDT_END        = 9U,
    FDT_MAX_DEPTH  = 32,
    FDT_MAX_RANGES = 32,
    /* 32 RAM banks split by 32 no-map carveouts can yield at most 1056 runs. */
    FDT_MAX_RAM_REGIONS = FDT_MAX_RANGES * (FDT_MAX_RANGES + 1),
    FDT_HEADER_SIZE     = 40,
    FDT_MAX_TOTAL_SIZE  = 2U * 1024U * 1024U,
    MAX_PHYS_PAGES      = 1024U * 1024U,
    BITMAP_BYTES        = MAX_PHYS_PAGES / 8U,
};

#define FDT_MEMORY_STRING          "memory"
#define FDT_RESERVED_MEMORY_STRING "reserved-memory"
#define FDT_STATUS_DISABLED        "disabled"

_Static_assert((MAX_PHYS_PAGES % 8U) == 0, "bitmap must be byte aligned");

static u8                usable_bitmap[BITMAP_BYTES];
static u8                allocated_bitmap[BITMAP_BYTES];
static usize             phys_base;
static usize             phys_limit;
static size_t            scan_hint;
static u64               managed_pages;
static u64               free_pages;
static MemoryInfo        memory_info;
static MemoryRange       ram_regions[FDT_MAX_RAM_REGIONS];
static size_t            ram_region_count;
static MemoryReservation firmware_reservations[FDT_MAX_RANGES];
static size_t            firmware_reservation_count;
static bool              allocator_ready;
static bool              direct_map_active;
static MemoryInitError   last_init_error = MEMORY_INIT_OK;

typedef struct {
    u64 start;
    u64 size;
} PhysRange;

typedef struct {
    const u8* blob;
    u32       total_size;
    u32       version;
    u32       structure_offset;
    u32       structure_size;
    u32       strings_offset;
    u32       strings_size;
} FdtView;

typedef struct {
    bool      is_memory;
    bool      is_reserved_parent;
    bool      in_reserved_memory;
    bool      disabled;
    bool      reserved_ranges_seen;
    bool      no_map;
    bool      reusable;
    bool      reserved_size_seen;
    u8        reg_address_cells;
    u8        reg_size_cells;
    u8        child_address_cells;
    u8        child_size_cells;
    const u8* reg;
    u32       reg_length;
} FdtNode;

typedef struct {
    PhysRange memory[FDT_MAX_RANGES];
    PhysRange reserved[FDT_MAX_RANGES];
    PhysRange firmware_reserved[FDT_MAX_RANGES];
    PhysRange no_map[FDT_MAX_RANGES];
    size_t    memory_count;
    size_t    reserved_count;
    size_t    firmware_reserved_count;
    size_t    no_map_count;
    size_t    reserved_memory_region_count;
    size_t    reserved_memory_no_map_count;
    bool      reserved_memory_node_seen;
} FdtRanges;

static u32
read_be32(const u8* p)
{
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | (u32)p[3];
}

static u64
read_be64(const u8* p)
{
    return ((u64)read_be32(p) << 32) | read_be32(p + 4);
}

static bool
add_u64(u64 a, u64 b, u64* out)
{
    if (UINT64_MAX - a < b)
        return false;
    *out = a + b;
    return true;
}

static bool
range_append(PhysRange* ranges, size_t* count, u64 start, u64 size)
{
    u64 end;
    if (size == 0 || !add_u64(start, size, &end) || *count >= FDT_MAX_RANGES)
        return false;
    ranges[*count] = (PhysRange){ .start = start, .size = size };
    ++*count;
    return true;
}

static bool
fdt_view_init(const void* blob_pointer, FdtView* view)
{
    if (blob_pointer == NULL || view == NULL)
        return false;
    const usize address = (usize)blob_pointer;
    if ((address & 7U) != 0)
        return false;

    const u8* blob = blob_pointer;
    if (UINTPTR_MAX - address < FDT_HEADER_SIZE || read_be32(blob) != FDT_MAGIC)
        return false;
    const u32 total                   = read_be32(blob + 4);
    const u32 struct_offset           = read_be32(blob + 8);
    const u32 strings_offset          = read_be32(blob + 12);
    const u32 reserve_offset          = read_be32(blob + 16);
    const u32 version                 = read_be32(blob + 20);
    const u32 last_compatible_version = read_be32(blob + 24);
    const u32 strings_size            = read_be32(blob + 32);
    const u32 struct_size             = version >= 17U ?
                                            read_be32(blob + 36) :
                                            (strings_offset >= struct_offset ?
                                                 strings_offset - struct_offset :
                                                 0U);

    if (total < FDT_HEADER_SIZE || total > FDT_MAX_TOTAL_SIZE ||
        UINTPTR_MAX - address < total || version < 16U ||
        last_compatible_version > 17U || struct_offset > total ||
        strings_offset > total || reserve_offset > total ||
        struct_size > total - struct_offset ||
        strings_size > total - strings_offset ||
        reserve_offset < FDT_HEADER_SIZE || reserve_offset >= struct_offset ||
        struct_offset + struct_size > strings_offset)
        return false;

    /* The FDT reservation map is an array of 64-bit address/size pairs. */
    if ((reserve_offset & 7U) != 0 || reserve_offset > total - 16U)
        return false;

    view->blob             = blob;
    view->total_size       = total;
    view->version          = version;
    view->structure_offset = struct_offset;
    view->structure_size   = struct_size;
    view->strings_offset   = strings_offset;
    view->strings_size     = strings_size;
    return true;
}

static bool
fdt_property_name(const FdtView* view, u32 name_offset, const char** name_out)
{
    if (name_offset >= view->strings_size)
        return false;
    const char* name =
        (const char*)(view->blob + view->strings_offset + name_offset);
    const u32 remaining  = view->strings_size - name_offset;
    bool      terminated = false;
    for (u32 i = 0; i < remaining; ++i) {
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

static bool
string_equals(const u8* value, u32 length, const char* expected)
{
    size_t i = 0;
    while (expected[i] != '\0') {
        if (i >= length || value[i] != (u8)expected[i])
            return false;
        ++i;
    }
    return i < length && value[i] == 0;
}

static bool
cstring_equals(const char* value, const char* expected)
{
    size_t i = 0;
    while (value[i] != '\0' && expected[i] != '\0') {
        if (value[i] != expected[i])
            return false;
        ++i;
    }
    return value[i] == '\0' && expected[i] == '\0';
}

static bool
parse_reg_property(const u8*  reg,
                   u32        length,
                   u8         address_cells,
                   u8         size_cells,
                   PhysRange* ranges,
                   size_t*    count)
{
    if (reg == NULL || address_cells == 0 || address_cells > 2U ||
        size_cells == 0 || size_cells > 2U)
        return false;
    const u32 tuple_cells = (u32)address_cells + (u32)size_cells;
    const u32 tuple_bytes = tuple_cells * 4U;
    if (tuple_bytes == 0 || (length % tuple_bytes) != 0)
        return false;

    for (u32 offset = 0; offset < length; offset += tuple_bytes) {
        u64 start = 0;
        u64 size  = 0;
        for (u8 i = 0; i < address_cells; ++i)
            start = (start << 32) | read_be32(reg + offset + (u32)i * 4U);
        const u32 size_offset = offset + (u32)address_cells * 4U;
        for (u8 i = 0; i < size_cells; ++i)
            size = (size << 32) | read_be32(reg + size_offset + (u32)i * 4U);
        if (size != 0 && !range_append(ranges, count, start, size))
            return false;
    }
    return true;
}

static bool
parse_fdt_structure(const FdtView* view, FdtRanges* ranges)
{
    FdtNode   nodes[FDT_MAX_DEPTH];
    size_t    depth         = 0;
    bool      root_seen     = false;
    bool      ended         = false;
    u32       offset        = view->structure_offset;
    const u32 structure_end = view->structure_offset + view->structure_size;

    while (offset <= structure_end && structure_end - offset >= 4U) {
        const u32 token  = read_be32(view->blob + offset);
        offset          += 4U;

        if (token == FDT_BEGIN_NODE) {
            if (depth >= FDT_MAX_DEPTH)
                return false;
            const u32 name_start = offset;
            while (offset < structure_end && view->blob[offset] != 0)
                ++offset;
            if (offset >= structure_end)
                return false;
            const u32 name_length = offset - name_start;
            ++offset;
            offset = (offset + 3U) & ~u32_c(3);
            if (offset > structure_end)
                return false;

            FdtNode node = { 0 };
            if (depth == 0) {
                if (root_seen || name_length != 0)
                    return false;
                root_seen                = true;
                node.child_address_cells = 2;
                node.child_size_cells    = 1;
            } else {
                const FdtNode* parent    = &nodes[depth - 1U];
                node.reg_address_cells   = parent->child_address_cells;
                node.reg_size_cells      = parent->child_size_cells;
                node.child_address_cells = node.reg_address_cells;
                node.child_size_cells    = node.reg_size_cells;
                node.in_reserved_memory  = parent->in_reserved_memory ||
                                          parent->is_reserved_parent;
                if (depth == 1U &&
                    name_length ==
                        (u32)(sizeof(FDT_RESERVED_MEMORY_STRING) - 1U)) {
                    const char* node_name =
                        (const char*)(view->blob + name_start);
                    node.is_reserved_parent =
                        cstring_equals(node_name, FDT_RESERVED_MEMORY_STRING);
                    if (node.is_reserved_parent) {
                        if (ranges->reserved_memory_node_seen)
                            return false;
                        ranges->reserved_memory_node_seen = true;
                    }
                }
            }
            nodes[depth++] = node;
        } else if (token == FDT_END_NODE) {
            if (depth == 0)
                return false;
            FdtNode* node = &nodes[depth - 1U];
            if (node->is_reserved_parent && !node->reserved_ranges_seen)
                return false;
            if (!node->disabled && node->in_reserved_memory &&
                (node->reserved_size_seen || (node->no_map && node->reusable) ||
                 (node->no_map && node->reg == NULL)))
                return false;
            if (!node->disabled && node->is_memory && node->reg != NULL) {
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
                const size_t reserved_before = ranges->reserved_count;
                if (!parse_reg_property(node->reg,
                                        node->reg_length,
                                        node->reg_address_cells,
                                        node->reg_size_cells,
                                        ranges->reserved,
                                        &ranges->reserved_count))
                    return false;
                ranges->reserved_memory_region_count +=
                    ranges->reserved_count - reserved_before;
                if (!parse_reg_property(node->reg,
                                        node->reg_length,
                                        node->reg_address_cells,
                                        node->reg_size_cells,
                                        ranges->firmware_reserved,
                                        &ranges->firmware_reserved_count))
                    return false;
                if (node->no_map) {
                    const size_t no_map_before = ranges->no_map_count;
                    if (!parse_reg_property(node->reg,
                                            node->reg_length,
                                            node->reg_address_cells,
                                            node->reg_size_cells,
                                            ranges->no_map,
                                            &ranges->no_map_count))
                        return false;
                    ranges->reserved_memory_no_map_count +=
                        ranges->no_map_count - no_map_before;
                }
            }
            --depth;
        } else if (token == FDT_PROP) {
            if (depth == 0 || structure_end - offset < 8U)
                return false;
            const u32 length       = read_be32(view->blob + offset);
            const u32 name_offset  = read_be32(view->blob + offset + 4U);
            offset                += 8U;
            if (length > structure_end - offset)
                return false;
            const u8*   value = view->blob + offset;
            const char* name;
            if (!fdt_property_name(view, name_offset, &name))
                return false;
            FdtNode* node = &nodes[depth - 1U];

            if (cstring_equals(name, "#address-cells") && length == 4U) {
                const u32 cells = read_be32(value);
                /* PCI buses legitimately use three address cells.  Preserve
         * that bus context while scanning unrelated nodes; RAM and
         * reserved-memory reg tuples remain limited to 1-2 cells by
         * parse_reg_property(). */
                if (cells > 4U)
                    return false;
                node->child_address_cells = (u8)cells;
            } else if (cstring_equals(name, "#size-cells") && length == 4U) {
                const u32 cells = read_be32(value);
                if (cells > 2U)
                    return false;
                node->child_size_cells = (u8)cells;
            } else if (cstring_equals(name, "device_type")) {
                node->is_memory =
                    string_equals(value, length, FDT_MEMORY_STRING);
            } else if (cstring_equals(name, "status")) {
                node->disabled =
                    string_equals(value, length, FDT_STATUS_DISABLED);
            } else if (cstring_equals(name, "reg")) {
                node->reg        = value;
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
            offset += (length + 3U) & ~u32_c(3);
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

static bool
parse_fdt_reservations(const FdtView* view, FdtRanges* ranges)
{
    const u32 reserve_offset = read_be32(view->blob + 16U);
    u32       offset         = reserve_offset;
    /* The reservation map must end before the structure block begins. */
    const u32 maximum = view->structure_offset;
    for (size_t entry = 0; entry < FDT_MAX_RANGES; ++entry) {
        if (offset > maximum || maximum - offset < 16U)
            return false;
        const u64 start  = read_be64(view->blob + offset);
        const u64 size   = read_be64(view->blob + offset + 8U);
        offset          += 16U;
        if (start == 0 && size == 0)
            return true;
        if (!range_append(ranges->reserved,
                          &ranges->reserved_count,
                          start,
                          size))
            return false;
    }
    return false;
}

static usize
align_down_page(u64 value)
{
    return (usize)(value & ~(PAGE_SIZE - 1U));
}

static bool
align_up_page(u64 value, usize* out)
{
    u64 adjusted;
    if (!add_u64(value, PAGE_SIZE - 1U, &adjusted))
        return false;
    *out = (usize)(adjusted & ~(PAGE_SIZE - 1U));
    return true;
}

/* Build page-aligned RAM intervals eligible for the ordinary direct map.
 * Merge overlapping banks first, then subtract no-map carveouts so a physical
 * page is never mapped twice or mapped contrary to its FDT attributes.
 */
static bool
prepare_ram_regions(const FdtRanges* ranges)
{
    ram_region_count = 0;

    for (size_t i = 0; i < ranges->memory_count; ++i) {
        u64   raw_end;
        usize base;
        if (!add_u64(ranges->memory[i].start,
                     ranges->memory[i].size,
                     &raw_end) ||
            !align_up_page(ranges->memory[i].start, &base))
            return false;
        const usize limit = align_down_page(raw_end);
        if (base >= limit)
            continue;
        if (ram_region_count >= FDT_MAX_RAM_REGIONS)
            return false;

        size_t position = ram_region_count;
        while (position != 0 && ram_regions[position - 1U].base > base) {
            ram_regions[position] = ram_regions[position - 1U];
            --position;
        }
        ram_regions[position] = (MemoryRange){ .base = base, .limit = limit };
        ++ram_region_count;
    }

    size_t merged = 0;
    for (size_t i = 0; i < ram_region_count; ++i) {
        const MemoryRange current = ram_regions[i];
        if (merged != 0 && current.base <= ram_regions[merged - 1U].limit) {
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
        u64   raw_end;
        usize hole_end;
        if (!add_u64(ranges->no_map[hole_index].start,
                     ranges->no_map[hole_index].size,
                     &raw_end) ||
            !align_up_page(raw_end, &hole_end))
            return false;
        const usize hole_start =
            align_down_page(ranges->no_map[hole_index].start);

        size_t region_index = 0;
        while (region_index < ram_region_count) {
            const MemoryRange current = ram_regions[region_index];
            if (hole_end <= current.base || hole_start >= current.limit) {
                ++region_index;
                continue;
            }

            if (hole_start <= current.base && hole_end >= current.limit) {
                for (size_t move = region_index + 1U; move < ram_region_count;
                     ++move)
                    ram_regions[move - 1U] = ram_regions[move];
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
            for (size_t move = ram_region_count; move > region_index + 1U;
                 --move)
                ram_regions[move] = ram_regions[move - 1U];
            ram_regions[region_index].limit = hole_start;
            ram_regions[region_index + 1U]  = (MemoryRange){
                 .base  = hole_end,
                 .limit = current.limit,
            };
            ++ram_region_count;
            region_index += 2U;
        }
    }

    return ram_region_count != 0;
}

static bool
bitmap_get(const u8* bitmap, size_t index)
{
    return (bitmap[index >> 3] & (u8)(1U << (index & 7U))) != 0;
}

static void
bitmap_set(u8* bitmap, size_t index)
{
    bitmap[index >> 3] |= (u8)(1U << (index & 7U));
}

static void
bitmap_clear(u8* bitmap, size_t index)
{
    bitmap[index >> 3] &= (u8) ~(u8)(1U << (index & 7U));
}

static void
mark_range_usable(const PhysRange* range)
{
    u64   raw_end;
    usize start;
    usize end;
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
    size_t last  = (size_t)((end - phys_base) / PAGE_SIZE);
    for (size_t page = first; page < last; ++page)
        bitmap_set(usable_bitmap, page);
}

static void
mark_range_reserved(const PhysRange* range)
{
    u64   raw_end;
    usize end;
    if (!add_u64(range->start, range->size, &raw_end) ||
        !align_up_page(raw_end, &end))
        return;
    usize start = align_down_page(range->start);
    if (start < phys_base)
        start = phys_base;
    if (end > phys_limit)
        end = phys_limit;
    if (start >= end)
        return;

    size_t first = (size_t)((start - phys_base) / PAGE_SIZE);
    size_t last  = (size_t)((end - phys_base) / PAGE_SIZE);
    for (size_t page = first; page < last; ++page)
        bitmap_clear(usable_bitmap, page);
}

bool
memory_init(usize fdt_physical_address, usize kernel_begin, usize kernel_end)
{
    allocator_ready            = false;
    direct_map_active          = false;
    memory_info                = (MemoryInfo){ 0 };
    ram_region_count           = 0;
    firmware_reservation_count = 0;
    managed_pages              = 0;
    free_pages                 = 0;
    scan_hint                  = 0;
    last_init_error            = MEMORY_INIT_OK;

    FdtView   view;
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

    u64 minimum   = UINT64_MAX;
    u64 maximum   = 0;
    u64 ram_bytes = 0;
    for (size_t i = 0; i < ranges.memory_count; ++i) {
        u64 end;
        if (!add_u64(ranges.memory[i].start, ranges.memory[i].size, &end)) {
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

    const usize base = align_down_page(minimum);
    usize       limit;
    if (!align_up_page(maximum, &limit) || limit <= base) {
        last_init_error = MEMORY_INIT_BAD_RAM_RANGE;
        return false;
    }
    if (((limit - base) / PAGE_SIZE) > MAX_PHYS_PAGES) {
        last_init_error = MEMORY_INIT_PHYSICAL_SPAN_TOO_LARGE;
        return false;
    }

    phys_base  = base;
    phys_limit = limit;
    for (size_t i = 0; i < BITMAP_BYTES; ++i) {
        usable_bitmap[i]    = 0;
        allocated_bitmap[i] = 0;
    }

    for (size_t i = 0; i < ranges.memory_count; ++i)
        mark_range_usable(&ranges.memory[i]);

    const PhysRange kernel_range = {
        .start = kernel_begin,
        .size  = (u64)(kernel_end - kernel_begin),
    };
    const PhysRange fdt_range = {
        .start = fdt_physical_address,
        .size  = view.total_size,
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

    const size_t page_count = (size_t)((phys_limit - phys_base) / PAGE_SIZE);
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
        u64 reserved_end;
        if (!add_u64(ranges.firmware_reserved[reserved_index].start,
                     ranges.firmware_reserved[reserved_index].size,
                     &reserved_end) ||
            ranges.firmware_reserved[reserved_index].start > UINTPTR_MAX ||
            ranges.firmware_reserved[reserved_index].size > UINTPTR_MAX ||
            reserved_end > UINTPTR_MAX) {
            last_init_error = MEMORY_INIT_BAD_FDT_STRUCTURE;
            return false;
        }
        firmware_reservations[reserved_index] = (MemoryReservation){
            .physical_base =
                (usize)ranges.firmware_reserved[reserved_index].start,
            .size = ranges.firmware_reserved[reserved_index].size,
        };
        for (size_t memory_index = 0; memory_index < ranges.memory_count;
             ++memory_index) {
            u64 memory_end;
            if (!add_u64(ranges.memory[memory_index].start,
                         ranges.memory[memory_index].size,
                         &memory_end)) {
                last_init_error = MEMORY_INIT_BAD_RAM_RANGE;
                return false;
            }
            if (ranges.firmware_reserved[reserved_index].start < memory_end &&
                ranges.memory[memory_index].start < reserved_end) {
                ++firmware_reserved_ram_regions;
                break;
            }
        }
    }

    firmware_reservation_count = ranges.firmware_reserved_count;
    memory_info                = (MemoryInfo){
                       .physical_base  = phys_base,
                       .physical_limit = phys_limit,
                       .ram_bytes      = ram_bytes,
                       .managed_pages  = managed_pages,
                       .free_pages     = free_pages,
                       .memory_banks   = (u32)ranges.memory_count,
                       .reserved_regions =
            (u32)ranges.reserved_count + 2U + (zero_page_reserved ? 1U : 0U),
                       .fdt_reserved_memory_regions = (u32)ranges.reserved_memory_region_count,
                       .fdt_reserved_memory_ram_regions = (u32)firmware_reserved_ram_regions,
                       .fdt_reserved_memory_no_map_regions =
            (u32)ranges.reserved_memory_no_map_count,
                       .fdt_reserved_memory_present = ranges.reserved_memory_node_seen,
                       .fdt_size                    = view.total_size,
    };
    allocator_ready = true;
    return true;
}

MemoryInitError
memory_last_init_error(void)
{
    return last_init_error;
}

static bool
physical_range_is_direct_mappable(usize physical_address, size_t length)
{
    if (length == 0U || UINTPTR_MAX - physical_address < length)
        return false;
    const usize end = physical_address + (usize)length;
    for (size_t i = 0; i < ram_region_count; ++i) {
        const MemoryRange* region = &ram_regions[i];
        if (physical_address >= region->base && end <= region->limit)
            return true;
    }
    return false;
}

void*
memory_phys_to_virt(usize physical_address, size_t length)
{
    if (!allocator_ready ||
        !physical_range_is_direct_mappable(physical_address, length))
        return NULL;
    if (!direct_map_active)
        return (void*)physical_address;

    const usize offset = physical_address - phys_base;
    if ((u64)offset >= VM_LAYOUT_DIRECT_MAP_SIZE ||
        (u64)length > VM_LAYOUT_DIRECT_MAP_SIZE - (u64)offset ||
        UINTPTR_MAX - (usize)VM_LAYOUT_DIRECT_MAP_BASE < offset)
        return NULL;
    const usize virtual_address = (usize)VM_LAYOUT_DIRECT_MAP_BASE + offset;
    if (UINTPTR_MAX - virtual_address < (usize)length)
        return NULL;
    return (void*)virtual_address;
}

bool
memory_direct_map_activate(void)
{
    if (!allocator_ready || direct_map_active)
        return false;
    if ((u64)(phys_limit - phys_base) > VM_LAYOUT_DIRECT_MAP_SIZE)
        return false;
    for (size_t i = 0; i < ram_region_count; ++i) {
        const u64 offset = (u64)(ram_regions[i].base - phys_base);
        const u64 size   = (u64)(ram_regions[i].limit - ram_regions[i].base);
        if (offset >= VM_LAYOUT_DIRECT_MAP_SIZE ||
            size > VM_LAYOUT_DIRECT_MAP_SIZE - offset)
            return false;
    }
    direct_map_active = true;
    return true;
}

bool
memory_direct_map_is_active(void)
{
    return direct_map_active;
}

usize
memory_page_alloc_contiguous(size_t requested_pages)
{
    if (!allocator_ready || requested_pages == 0 ||
        free_pages < requested_pages)
        return 0;
    const size_t page_count = (size_t)((phys_limit - phys_base) / PAGE_SIZE);
    if (requested_pages > page_count)
        return 0;
    size_t       found     = SIZE_MAX;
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
        const usize   address = phys_base + (usize)index * PAGE_SIZE;
        volatile u64* words =
            (volatile u64*)memory_phys_to_virt(address, (size_t)PAGE_SIZE);
        if (words == NULL) {
            bitmap_clear(allocated_bitmap, index);
            for (size_t rollback = 0; rollback < i; ++rollback)
                bitmap_clear(allocated_bitmap, found + rollback);
            return 0;
        }
        for (size_t word = 0; word < (size_t)(PAGE_SIZE / sizeof(u64)); ++word)
            words[word] = 0;
    }
    free_pages -= requested_pages;
    scan_hint   = (found + requested_pages) % page_count;
    return phys_base + (usize)found * PAGE_SIZE;
}

usize
memory_page_alloc(void)
{
    return memory_page_alloc_contiguous(1U);
}

bool
memory_page_free_contiguous(usize physical_address, size_t requested_pages)
{
    if (!allocator_ready || requested_pages == 0 ||
        (physical_address & (usize)(PAGE_SIZE - 1U)) != 0 ||
        physical_address < phys_base || physical_address >= phys_limit)
        return false;
    const size_t first = (size_t)((physical_address - phys_base) / PAGE_SIZE);
    const size_t page_count = (size_t)((phys_limit - phys_base) / PAGE_SIZE);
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

bool
memory_page_free(usize physical_address)
{
    return memory_page_free_contiguous(physical_address, 1U);
}

bool
memory_get_info(MemoryInfo* out)
{
    if (!allocator_ready || out == NULL)
        return false;
    *out            = memory_info;
    out->free_pages = free_pages;
    return true;
}

size_t
memory_get_ram_region_count(void)
{
    return allocator_ready ? ram_region_count : 0;
}

bool
memory_get_ram_region(size_t index, MemoryRange* out)
{
    if (!allocator_ready || out == NULL || index >= ram_region_count)
        return false;
    *out = ram_regions[index];
    return true;
}

size_t
memory_get_firmware_reservation_count(void)
{
    return allocator_ready ? firmware_reservation_count : 0U;
}

bool
memory_get_firmware_reservation(size_t index, MemoryReservation* out)
{
    if (!allocator_ready || out == NULL || index >= firmware_reservation_count)
        return false;
    *out = firmware_reservations[index];
    return true;
}

bool
memory_selftest(void)
{
    if (!allocator_ready)
        return false;
    const u64   before = free_pages;
    const usize first  = memory_page_alloc();
    if (first == 0)
        return false;
    const usize second = memory_page_alloc();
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

    const volatile u64* first_words =
        (const volatile u64*)memory_phys_to_virt(first, (size_t)PAGE_SIZE);
    const volatile u64* second_words =
        (const volatile u64*)memory_phys_to_virt(second, (size_t)PAGE_SIZE);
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
    ((volatile u64*)first_words)[0]  = u64_c(0x504147454652414d);
    ((volatile u64*)second_words)[0] = u64_c(0x5a434c504f534d45);
    const bool contents_ok = first_words[0] == u64_c(0x504147454652414d) &&
                             second_words[0] == u64_c(0x5a434c504f534d45);

    const bool  first_freed          = memory_page_free(first);
    const bool  second_freed         = memory_page_free(second);
    const bool  double_free_rejected = !memory_page_free(first);
    const bool  unaligned_rejected   = !memory_page_free(first + 8U);
    const usize run                  = memory_page_alloc_contiguous(2U);
    const bool contiguous_ok = run != 0 && memory_page_free_contiguous(run, 2U);
    return zeroed && contents_ok && first_freed && second_freed &&
           double_free_rejected && unaligned_rejected && contiguous_ok &&
           free_pages == before;
}
