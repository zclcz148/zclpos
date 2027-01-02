#define _GNU_SOURCE
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "heap.h"
#include "boot_vm.h"
#include "platform.h"
#include "memory.h"
#include "slab.h"
#include "sv39.h"
#include "vm_layout.h"

#define TEST_RAM_SIZE  (32U * 1024U * 1024U)
#define FDT_MAGIC      0xd00dfeedU
#define FDT_BEGIN_NODE 1U
#define FDT_END_NODE   2U
#define FDT_PROP       3U
#define FDT_END        9U

typedef struct {
        unsigned char bytes[8192];
        size_t length;
} Buffer;

static void put_be32(Buffer* b, uint32_t v)
{
        b->bytes[b->length++] = (unsigned char)(v >> 24);
        b->bytes[b->length++] = (unsigned char)(v >> 16);
        b->bytes[b->length++] = (unsigned char)(v >> 8);
        b->bytes[b->length++] = (unsigned char)v;
}

static void put_be64(Buffer* b, uint64_t v)
{
        put_be32(b, (uint32_t)(v >> 32));
        put_be32(b, (uint32_t)v);
}

static void pad4(Buffer* b)
{
        while ((b->length & 3U) != 0)
                b->bytes[b->length++] = 0;
}

static void token(Buffer* b, uint32_t t)
{
        put_be32(b, t);
}

static void begin_node(Buffer* b, const char* name)
{
        token(b, FDT_BEGIN_NODE);
        size_t n = strlen(name) + 1U;
        memcpy(b->bytes + b->length, name, n);
        b->length += n;
        pad4(b);
}

static void end_node(Buffer* b)
{
        token(b, FDT_END_NODE);
}

static void property(Buffer* b, uint32_t nameoff, const void* value,
                     uint32_t length)
{
        token(b, FDT_PROP);
        put_be32(b, length);
        put_be32(b, nameoff);
        if (length != 0)
                memcpy(b->bytes + b->length, value, length);
        b->length += length;
        pad4(b);
}

static void cell_property(Buffer* b, uint32_t nameoff, uint32_t value)
{
        Buffer v = { 0 };
        put_be32(&v, value);
        property(b, nameoff, v.bytes, 4);
}

static uint32_t string_offset(const char* needle)
{
        static const char strings[] =
                "#address-cells\0#size-cells\0device_type\0reg\0ranges\0"
                "no-map\0reusable\0size\0";
        size_t off = 0;
        while (off < sizeof(strings)) {
                if (strcmp(strings + off, needle) == 0)
                        return (uint32_t)off;
                off += strlen(strings + off) + 1U;
        }
        abort();
}

static uint32_t stress_random(uint32_t* state)
{
        uint32_t value = *state;
        value ^= value << 13;
        value ^= value >> 17;
        value ^= value << 5;
        *state = value;
        return value;
}

static bool host_slab_boundary_tests(void)
{
        static const size_t request_sizes[] = {
                1U,   16U,  17U,  32U,  33U,  64U,   65U,   128U,
                129U, 256U, 257U, 512U, 513U, 1024U, 1025U,
        };
        void* pointers[sizeof(request_sizes) / sizeof(request_sizes[0])] = { 0 };
        for (size_t i = 0; i < sizeof(request_sizes) / sizeof(request_sizes[0]);
             ++i) {
                pointers[i] = kmalloc(request_sizes[i]);
                if (pointers[i] == NULL || ((uintptr_t)pointers[i] & 15U) != 0U)
                        goto fail;
                memset(pointers[i], (int)(0x31U + i), request_sizes[i]);
        }
        if (!heap_validate() || !slab_validate())
                goto fail;
        for (size_t i = 0; i < sizeof(request_sizes) / sizeof(request_sizes[0]);
             ++i) {
                const unsigned char expected = (unsigned char)(0x31U + i);
                const unsigned char* bytes = pointers[i];
                if (bytes[0] != expected ||
                    bytes[request_sizes[i] - 1U] != expected)
                        goto fail;
        }
        if (kfree_checked((unsigned char*)pointers[0] + 1U))
                goto fail;
        for (size_t i = 0; i < sizeof(request_sizes) / sizeof(request_sizes[0]);
             ++i) {
                if (!kfree_checked(pointers[i]))
                        goto fail;
                pointers[i] = NULL;
        }
        if (!heap_validate() || !slab_validate())
                goto fail;

        void* first = kmalloc(16U);
        void* second = kmalloc(16U);
        if (first == NULL || second == NULL || !kfree_checked(first) ||
            kfree_checked(first) || !kfree_checked(second))
                goto fail;
        if (!slab_validate())
                goto fail;
        puts("HOST SLAB SPECIALIZED: PASS boundaries=PASS alignment=PASS "
             "interior-free=PASS double-free=PASS reclaim=PASS");
        return true;

fail:
        for (size_t i = 0; i < sizeof(request_sizes) / sizeof(request_sizes[0]);
             ++i)
                if (pointers[i] != NULL)
                        (void)kfree_checked(pointers[i]);
        return false;
}

static bool host_sv39_oom_tests(void)
{
        MemoryInfo before;
        MemoryInfo current;
        MemoryInfo after;
        Sv39AddressSpace space = { 0 };
        Sv39Info page_tables;
        uintptr_t* held_pages = NULL;
        size_t held_count = 0;
        bool passed = false;

        if (!memory_get_info(&before) || before.free_pages < 4U ||
            before.free_pages > SIZE_MAX / sizeof(*held_pages))
                return false;
        held_pages = calloc((size_t)before.free_pages, sizeof(*held_pages));
        if (held_pages == NULL || !sv39_address_space_init(&space))
                goto cleanup;

        /* Leave one frame free: a 4 KiB map needs two lower-level tables. */
        while (true) {
                if (!memory_get_info(&current))
                        goto cleanup;
                if (current.free_pages == 1U)
                        break;
                if (held_count >= (size_t)before.free_pages)
                        goto cleanup;
                const uintptr_t page = memory_page_alloc();
                if (page == 0)
                        goto cleanup;
                held_pages[held_count++] = page;
        }

        if (sv39_map(&space, UINT64_C(0x0000000010000000),
                     (uintptr_t)UINT64_C(0x81000000), SV39_PAGE_4K,
                     SV39_FLAG_READ | SV39_FLAG_WRITE) ||
            !sv39_get_info(&space, &page_tables) ||
            page_tables.table_pages != 1U || page_tables.leaf_entries != 0U ||
            !sv39_validate(&space) || !memory_get_info(&current) ||
            current.free_pages != 1U)
                goto cleanup;

        passed = true;

cleanup:
        for (size_t i = 0; i < held_count; ++i)
                if (!memory_page_free(held_pages[i]))
                        passed = false;
        if (space.cookie != 0 && !sv39_address_space_destroy(&space))
                passed = false;
        if (!memory_get_info(&after) || after.free_pages != before.free_pages)
                passed = false;
        free(held_pages);
        return passed;
}

static bool host_boot_vm_tests(uintptr_t kernel_begin, uintptr_t kernel_end)
{
        MemoryInfo before;
        MemoryInfo current;
        MemoryInfo after;
        MemoryRange first_region;
        MemoryRange second_region;
        MemoryRange third_region;
        BootVmSpace space = { 0 };
        BootVmInfo info;

        if (!memory_get_info(&before) || memory_get_ram_region_count() != 3U ||
            !memory_get_ram_region(0, &first_region) ||
            !memory_get_ram_region(1, &second_region) ||
            !memory_get_ram_region(2, &third_region) ||
            first_region.base >= first_region.limit ||
            first_region.limit != before.physical_base + 10U * 1024U * 1024U ||
            second_region.base != first_region.limit + 2U * PAGE_SIZE ||
            second_region.limit != before.physical_base + 16U * 1024U * 1024U ||
            third_region.base != before.physical_base + 20U * 1024U * 1024U ||
            third_region.limit != before.physical_base + 32U * 1024U * 1024U)
                return false;

        const uintptr_t image_size = kernel_end - kernel_begin;
        const uintptr_t text_size = (uintptr_t)(64U * 1024U);
        const uintptr_t rodata_size = (uintptr_t)(16U * 1024U);
        const uintptr_t data_size = (uintptr_t)(16U * 1024U);
        if (image_size <= text_size + rodata_size + data_size)
                return false;

        const uintptr_t text_end = kernel_begin + text_size;
        const uintptr_t rodata_end = text_end + rodata_size;
        const uintptr_t data_end = rodata_end + data_size;
        const BootVmKernelLayout kernel = {
                .image_start = kernel_begin,
                .image_end = kernel_end,
                .text_start = kernel_begin,
                .text_end = text_end,
                .rodata_start = text_end,
                .rodata_end = rodata_end,
                .data_start = rodata_end,
                .data_end = data_end,
                .bss_start = data_end,
                .bss_end = kernel_end,
        };

        /* Reject overlapping platform MMIO regions before allocating page tables. */
        const BootVmMmioRegion invalid_regions[] = {
                {
                        .physical_base = (uintptr_t)UINT64_C(0x10000000),
                        .virtual_offset = UINT64_C(0x02000000),
                        .size = PAGE_SIZE,
                        .page_size = PAGE_SIZE,
                },
                {
                        .physical_base = (uintptr_t)UINT64_C(0x10000000),
                        .virtual_offset = UINT64_C(0x02001000),
                        .size = PAGE_SIZE,
                        .page_size = PAGE_SIZE,
                },
        };
        const BootVmPlatform invalid_platform = {
                .mmio_regions = invalid_regions,
                .mmio_region_count = 2U,
        };
        if (boot_vm_build(&space, &kernel, &invalid_platform) ||
            space.cookie != 0 || !memory_get_info(&current) ||
            current.free_pages != before.free_pages)
                return false;

        /* Force failure while allocating the first lower-level page-table path.
     * The builder must release its root and every partially allocated table.
     */
        if (before.free_pages > SIZE_MAX / sizeof(uintptr_t))
                return false;
        uintptr_t* held_pages =
                calloc((size_t)before.free_pages, sizeof(*held_pages));
        if (held_pages == NULL)
                return false;
        size_t held_count = 0;
        while (true) {
                if (!memory_get_info(&current))
                        goto oom_cleanup;
                if (current.free_pages <= 2U)
                        break;
                if (held_count >= (size_t)before.free_pages)
                        goto oom_cleanup;
                const uintptr_t page = memory_page_alloc();
                if (page == 0)
                        goto oom_cleanup;
                held_pages[held_count++] = page;
        }
        if (boot_vm_build(&space, &kernel, platform_boot_vm_descriptor()) ||
            space.cookie != 0 || !memory_get_info(&current) ||
            current.free_pages != 2U)
                goto oom_cleanup;
        for (size_t i = 0; i < held_count; ++i) {
                if (!memory_page_free(held_pages[i]))
                        goto oom_cleanup;
        }
        free(held_pages);
        held_pages = NULL;
        if (!memory_get_info(&after) || after.free_pages != before.free_pages)
                return false;

        if (!boot_vm_build(&space, &kernel, platform_boot_vm_descriptor()) ||
            !boot_vm_validate(&space, &kernel, platform_boot_vm_descriptor()) ||
            !boot_vm_get_info(&space, &info))
                return false;

        /* The no-map carveout must remain absent from the direct map. */
        const uint64_t no_map_virtual =
                VM_LAYOUT_DIRECT_MAP_BASE + UINT64_C(10) * 1024U * 1024U;
        Sv39Translation no_map_translation;
        if (sv39_translate(&space.address_space, no_map_virtual,
                           &no_map_translation)) {
                (void)boot_vm_destroy(&space);
                return false;
        }

        const uint64_t identity_page_count = image_size / PAGE_SIZE;
        const size_t table_pages_before_retirement = info.page_table_pages;
        const size_t leaf_entries_before_retirement = info.leaf_entries;
        if (info.identity_pages != identity_page_count ||
            info.kernel_pages != info.identity_pages ||
            info.direct_map_pages == 0 || info.ram_regions != 3U ||
            info.mmio_pages != UINT64_C(1561) || info.page_table_pages <= 1U ||
            info.leaf_entries == 0U ||
            !sv39_build_satp(&space.address_space, 0, &(uint64_t){ 0 }) ||
            !boot_vm_retire_identity(&space, &kernel) ||
            !boot_vm_validate_retired(&space, &kernel,
                                      platform_boot_vm_descriptor()) ||
            !boot_vm_get_info(&space, &info) || info.identity_pages != 0U ||
            info.kernel_pages != identity_page_count ||
            info.leaf_entries != leaf_entries_before_retirement -
                                         (size_t)identity_page_count ||
            info.page_table_pages >= table_pages_before_retirement ||
            !boot_vm_destroy(&space) || !memory_get_info(&after) ||
            after.free_pages != before.free_pages)
                return false;

        puts("HOST BOOT VM TEST: PASS platform-mmio-validation=PASS identity=retired "
             "high-half=PASS direct-map-banks=PASS ram-hole=unmapped "
             "no-map=unmapped mmio=PASS satp=prepared-only "
             "identity-retirement=PASS oom-rollback=PASS reclaim=PASS");
        return true;

oom_cleanup:
        if (space.cookie != 0)
                (void)boot_vm_destroy(&space);
        for (size_t i = 0; i < held_count; ++i)
                (void)memory_page_free(held_pages[i]);
        free(held_pages);
        return false;
}

static bool host_heap_specialized_tests(void)
{
        enum { SLOT_COUNT = 128, OPERATION_COUNT = 5000 };

        void* slots[SLOT_COUNT] = { 0 };
        size_t sizes[SLOT_COUNT] = { 0 };
        unsigned char patterns[SLOT_COUNT] = { 0 };
        uint32_t random_state = UINT32_C(0x7a31c4d9);
        int foreign_object = 0;

        if (!heap_validate() || !kfree_checked(NULL) || kmalloc(0) != NULL ||
            kcalloc(0, 1U) != NULL || kcalloc(1U, 0) != NULL ||
            kcalloc(SIZE_MAX, 2U) != NULL)
                return false;

        /* Invalid frees must leave all accounting and topology unchanged. */
        unsigned char* probe = kmalloc(257U);
        if (probe == NULL)
                return false;
        HeapInfo before_invalid;
        HeapInfo after_invalid;
        if (!heap_get_info(&before_invalid) || kfree_checked(&foreign_object) ||
            kfree_checked(probe + 1U) || kfree_checked(probe + 16U) ||
            !heap_get_info(&after_invalid) ||
            before_invalid.extent_count != after_invalid.extent_count ||
            before_invalid.extent_pages != after_invalid.extent_pages ||
            before_invalid.allocated_blocks != after_invalid.allocated_blocks ||
            before_invalid.allocated_bytes != after_invalid.allocated_bytes ||
            before_invalid.free_bytes != after_invalid.free_bytes ||
            before_invalid.allocation_failures !=
                    after_invalid.allocation_failures ||
            !heap_validate())
                return false;
        if (!kfree_checked(probe) || kfree_checked(probe) || !heap_validate())
                return false;

        /* kcalloc must clear every requested byte, not just the first cache line.
     */
        unsigned char* zero = kcalloc(4097U, 1U);
        if (zero == NULL)
                return false;
        for (size_t i = 0; i < 4097U; ++i) {
                if (zero[i] != 0U) {
                        (void)kfree_checked(zero);
                        return false;
                }
        }
        if (!kfree_checked(zero) || !heap_validate())
                return false;

        /* Deterministic pseudo-random allocate/free churn with data verification.
     */
        for (size_t operation = 0; operation < OPERATION_COUNT; ++operation) {
                const uint32_t value = stress_random(&random_state);
                const size_t slot = (size_t)(value % SLOT_COUNT);
                if (slots[slot] == NULL) {
                        const size_t size =
                                (size_t)(stress_random(&random_state) %
                                         16384U) +
                                1U;
                        void* pointer = kmalloc(size);
                        if (pointer == NULL ||
                            (((uintptr_t)pointer & 15U) != 0))
                                goto fail;
                        slots[slot] = pointer;
                        sizes[slot] = size;
                        patterns[slot] =
                                (unsigned char)((operation * 37U + slot * 19U) &
                                                0xffU);
                        memset(pointer, patterns[slot], size);
                } else {
                        const unsigned char* bytes = slots[slot];
                        if (bytes[0] != patterns[slot] ||
                            bytes[sizes[slot] - 1U] != patterns[slot] ||
                            bytes[sizes[slot] / 2U] != patterns[slot])
                                goto fail;
                        for (size_t offset = 997U; offset < sizes[slot];
                             offset += 997U)
                                if (bytes[offset] != patterns[slot])
                                        goto fail;
                        if (!kfree_checked(slots[slot]))
                                goto fail;
                        slots[slot] = NULL;
                        sizes[slot] = 0;
                }
                if ((operation % 101U) == 0U && !heap_validate())
                        goto fail;
        }

        for (size_t slot = 0; slot < SLOT_COUNT; ++slot) {
                if (slots[slot] != NULL) {
                        const unsigned char* bytes = slots[slot];
                        if (bytes[0] != patterns[slot] ||
                            bytes[sizes[slot] - 1U] != patterns[slot] ||
                            !kfree_checked(slots[slot]))
                                goto fail;
                        slots[slot] = NULL;
                }
        }
        HeapInfo after_churn;
        if (!heap_validate() || !heap_get_info(&after_churn) ||
            after_churn.allocated_blocks != 0 ||
            after_churn.allocated_bytes != 0 ||
            after_churn.extent_count != 1U || after_churn.extent_pages != 1U)
                return false;

        /* A large allocation crosses many pages and must release its extent. */
        HeapInfo before_large;
        HeapInfo during_large;
        HeapInfo after_large;
        const size_t large_size = 128U * 1024U + 37U;
        if (!heap_get_info(&before_large))
                return false;
        unsigned char* large = kmalloc(large_size);
        if (large == NULL)
                return false;
        large[0] = 0x4aU;
        large[large_size - 1U] = 0xa4U;
        if (large[0] != 0x4aU || large[large_size - 1U] != 0xa4U ||
            !heap_get_info(&during_large) ||
            during_large.extent_pages <= before_large.extent_pages ||
            during_large.extent_count <= before_large.extent_count ||
            !heap_validate()) {
                (void)kfree_checked(large);
                return false;
        }
        if (!kfree_checked(large) || !heap_get_info(&after_large) ||
            after_large.extent_count != before_large.extent_count ||
            after_large.extent_pages != before_large.extent_pages ||
            after_large.free_bytes != before_large.free_bytes ||
            after_large.allocated_blocks != before_large.allocated_blocks ||
            after_large.allocated_bytes != before_large.allocated_bytes ||
            !heap_validate())
                return false;

        /* This request exceeds the synthetic RAM size; failure must be atomic. */
        HeapInfo before_oom;
        HeapInfo after_oom;
        if (!heap_get_info(&before_oom) ||
            kmalloc((size_t)TEST_RAM_SIZE * 2U) != NULL ||
            !heap_get_info(&after_oom) ||
            after_oom.extent_count != before_oom.extent_count ||
            after_oom.extent_pages != before_oom.extent_pages ||
            after_oom.free_bytes != before_oom.free_bytes ||
            after_oom.allocated_blocks != before_oom.allocated_blocks ||
            after_oom.allocated_bytes != before_oom.allocated_bytes ||
            after_oom.allocation_failures !=
                    before_oom.allocation_failures + 1U ||
            !heap_validate())
                return false;

        puts("HOST HEAP SPECIALIZED: PASS invalid-free=PASS churn-ops=5000 "
             "cross-page=PASS oom-rollback=PASS invariants=PASS");
        return true;

fail:
        for (size_t slot = 0; slot < SLOT_COUNT; ++slot)
                if (slots[slot] != NULL)
                        (void)kfree_checked(slots[slot]);
        return false;
}

static void make_fdt(unsigned char* destination, uintptr_t ram_base,
                     uintptr_t fdt_address)
{
        Buffer structure = { 0 };
        begin_node(&structure, "");
        cell_property(&structure, string_offset("#address-cells"), 2);
        cell_property(&structure, string_offset("#size-cells"), 2);

        /* Real-world trees commonly use #size-cells = <0> below /cpus. */
        begin_node(&structure, "cpus");
        cell_property(&structure, string_offset("#address-cells"), 1);
        cell_property(&structure, string_offset("#size-cells"), 0);
        begin_node(&structure, "cpu@0");
        Buffer cpu_reg = { 0 };
        put_be32(&cpu_reg, 0);
        property(&structure, string_offset("reg"), cpu_reg.bytes, 4);
        end_node(&structure);
        end_node(&structure);

        begin_node(&structure, "memory@80000000");
        const char device_type[] = "memory";
        property(&structure, string_offset("device_type"), device_type,
                 sizeof(device_type));
        Buffer reg = { 0 };
        put_be64(&reg, (uint64_t)ram_base);
        put_be64(&reg, 16U * 1024U * 1024U);
        put_be64(&reg, (uint64_t)(ram_base + 20U * 1024U * 1024U));
        put_be64(&reg, 12U * 1024U * 1024U);
        property(&structure, string_offset("reg"), reg.bytes,
                 (uint32_t)reg.length);
        end_node(&structure);

        begin_node(&structure, "reserved-memory");
        cell_property(&structure, string_offset("#address-cells"), 2);
        cell_property(&structure, string_offset("#size-cells"), 2);
        property(&structure, string_offset("ranges"), NULL, 0);
        begin_node(&structure, "opensbi-firmware@...");
        Buffer firmware_reserved = { 0 };
        put_be64(&firmware_reserved, (uint64_t)(ram_base + 2U * 1024U * 1024U));
        put_be64(&firmware_reserved, 64U * 1024U);
        property(&structure, string_offset("reg"), firmware_reserved.bytes,
                 (uint32_t)firmware_reserved.length);
        end_node(&structure);

        begin_node(&structure, "test-nomap@...");
        Buffer reserved = { 0 };
        put_be64(&reserved, (uint64_t)(ram_base + 10U * 1024U * 1024U));
        put_be64(&reserved, 2U * 4096U);
        property(&structure, string_offset("reg"), reserved.bytes,
                 (uint32_t)reserved.length);
        property(&structure, string_offset("no-map"), NULL, 0U);
        end_node(&structure);
        end_node(&structure);
        end_node(&structure);
        token(&structure, FDT_END);

        static const unsigned char strings[] =
                "#address-cells\0#size-cells\0device_type\0reg\0ranges\0"
                "no-map\0reusable\0size\0";
        Buffer blob = { 0 };
        for (size_t i = 0; i < 40U; ++i)
                blob.bytes[blob.length++] = 0;
        /* One 64-bit reservation plus the terminating zero pair. */
        const uint32_t reserve_offset = 40U;
        put_be64(&blob, (uint64_t)(ram_base + 8U * 1024U * 1024U));
        put_be64(&blob, 4096U);
        put_be64(&blob, 0);
        put_be64(&blob, 0);
        const uint32_t structure_offset = (uint32_t)blob.length;
        memcpy(blob.bytes + blob.length, structure.bytes, structure.length);
        blob.length += structure.length;
        const uint32_t strings_offset = (uint32_t)blob.length;
        memcpy(blob.bytes + blob.length, strings, sizeof(strings));
        blob.length += sizeof(strings);

        Buffer header = { 0 };
        put_be32(&header, FDT_MAGIC);
        put_be32(&header, (uint32_t)blob.length);
        put_be32(&header, structure_offset);
        put_be32(&header, strings_offset);
        put_be32(&header, reserve_offset);
        put_be32(&header, 17U);
        put_be32(&header, 16U);
        put_be32(&header, 0U);
        put_be32(&header, (uint32_t)sizeof(strings));
        put_be32(&header, (uint32_t)structure.length);
        memcpy(blob.bytes, header.bytes, header.length);
        (void)fdt_address;
        memcpy(destination, blob.bytes, blob.length);
}

static void make_zero_base_fdt(unsigned char* destination,
                               bool dynamic_reserved)
{
        Buffer structure = { 0 };
        begin_node(&structure, "");
        cell_property(&structure, string_offset("#address-cells"), 2U);
        cell_property(&structure, string_offset("#size-cells"), 2U);

        begin_node(&structure, "memory@0");
        const char device_type[] = "memory";
        property(&structure, string_offset("device_type"), device_type,
                 sizeof(device_type));
        Buffer memory_reg = { 0 };
        put_be64(&memory_reg, 0U);
        put_be64(&memory_reg, 64U * 1024U * 1024U);
        property(&structure, string_offset("reg"), memory_reg.bytes,
                 (uint32_t)memory_reg.length);
        end_node(&structure);

        if (dynamic_reserved) {
                begin_node(&structure, "reserved-memory");
                cell_property(&structure, string_offset("#address-cells"), 2U);
                cell_property(&structure, string_offset("#size-cells"), 2U);
                property(&structure, string_offset("ranges"), NULL, 0U);
                begin_node(&structure, "dynamic-pool");
                Buffer dynamic_size = { 0 };
                put_be64(&dynamic_size, 2U * 1024U * 1024U);
                property(&structure, string_offset("size"), dynamic_size.bytes,
                         (uint32_t)dynamic_size.length);
                end_node(&structure);
                end_node(&structure);
        }

        end_node(&structure);
        token(&structure, FDT_END);

        static const unsigned char strings[] =
                "#address-cells\0#size-cells\0device_type\0reg\0ranges\0"
                "no-map\0reusable\0size\0";
        Buffer blob = { 0 };
        for (size_t i = 0; i < 40U; ++i)
                blob.bytes[blob.length++] = 0;
        const uint32_t reserve_offset = 40U;
        /* Keep every low page except physical page zero reserved. */
        put_be64(&blob, PAGE_SIZE);
        put_be64(&blob, UINT64_C(0x100000) - PAGE_SIZE);
        put_be64(&blob, 0U);
        put_be64(&blob, 0U);
        const uint32_t structure_offset = (uint32_t)blob.length;
        memcpy(blob.bytes + blob.length, structure.bytes, structure.length);
        blob.length += structure.length;
        const uint32_t strings_offset = (uint32_t)blob.length;
        memcpy(blob.bytes + blob.length, strings, sizeof(strings));
        blob.length += sizeof(strings);

        Buffer header = { 0 };
        put_be32(&header, FDT_MAGIC);
        put_be32(&header, (uint32_t)blob.length);
        put_be32(&header, structure_offset);
        put_be32(&header, strings_offset);
        put_be32(&header, reserve_offset);
        put_be32(&header, 17U);
        put_be32(&header, 16U);
        put_be32(&header, 0U);
        put_be32(&header, (uint32_t)sizeof(strings));
        put_be32(&header, (uint32_t)structure.length);
        memcpy(blob.bytes, header.bytes, header.length);
        memcpy(destination, blob.bytes, blob.length);
}

static bool host_fdt_firmware_reservation_allocator_test(uintptr_t ram_base)
{
        MemoryInfo before;
        MemoryInfo after;
        MemoryReservation firmware_reservation;
        uintptr_t* pages = NULL;
        size_t allocated = 0;
        bool passed = false;
        const uintptr_t firmware_begin =
                ram_base + (uintptr_t)(2U * 1024U * 1024U);
        const uintptr_t firmware_end =
                firmware_begin + (uintptr_t)(64U * 1024U);

        if (!memory_get_info(&before) || before.free_pages == 0U ||
            before.free_pages > SIZE_MAX / sizeof(*pages) ||
            memory_get_firmware_reservation_count() != 2U ||
            !memory_get_firmware_reservation(0U, &firmware_reservation) ||
            firmware_reservation.physical_base !=
                    ram_base + (uintptr_t)(2U * 1024U * 1024U) ||
            firmware_reservation.size != 64U * 1024U)
                return false;
        pages = malloc((size_t)before.free_pages * sizeof(*pages));
        if (pages == NULL)
                return false;

        while (allocated < (size_t)before.free_pages) {
                const uintptr_t page = memory_page_alloc();
                if (page == 0U ||
                    (page >= firmware_begin && page < firmware_end))
                        goto cleanup;
                pages[allocated++] = page;
        }
        if (memory_page_alloc() != 0U)
                goto cleanup;
        passed = true;

cleanup:
        while (allocated != 0U) {
                --allocated;
                if (!memory_page_free(pages[allocated]))
                        passed = false;
        }
        if (!memory_get_info(&after) || after.free_pages != before.free_pages)
                passed = false;
        free(pages);
        return passed;
}

static bool host_zero_page_allocator_test(void)
{
        const uintptr_t host_base = UINT64_C(0x00100000);
        const size_t arena_size = 64U * 1024U * 1024U;
        void* arena = mmap((void*)host_base, arena_size, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
                           -1, 0);
        if (arena == MAP_FAILED || (uintptr_t)arena != host_base) {
                if (arena != MAP_FAILED)
                        (void)munmap(arena, arena_size);
                puts("HOST MEMORY ZERO-BASE TEST: unable to reserve low physical arena");
                return false;
        }

        const uintptr_t fdt_address = host_base + 31U * 1024U * 1024U;
        make_zero_base_fdt((unsigned char*)fdt_address, false);
        const uintptr_t kernel_begin = host_base + 64U * 1024U;
        const uintptr_t kernel_end = host_base + 320U * 1024U;
        bool passed = memory_init(fdt_address, kernel_begin, kernel_end);
        MemoryInfo info;
        if (passed)
                passed = memory_get_info(&info) && info.physical_base == 0U &&
                         info.free_pages != 0U &&
                         !info.fdt_reserved_memory_present &&
                         info.fdt_reserved_memory_regions == 0U &&
                         memory_get_firmware_reservation_count() == 0U;

        uintptr_t page = 0U;
        if (passed) {
                page = memory_page_alloc();
                passed = page == host_base;
        }
        if (page != 0U) {
                const volatile uint64_t* words = (const volatile uint64_t*)page;
                for (size_t i = 0; i < 8U; ++i)
                        if (words[i] != 0U)
                                passed = false;
                if (!memory_page_free(page))
                        passed = false;
        }

        if (passed) {
                make_zero_base_fdt((unsigned char*)fdt_address, true);
                passed = !memory_init(fdt_address, kernel_begin, kernel_end);
        }

        (void)munmap(arena, arena_size);
        if (passed)
                puts("HOST MEMORY ZERO-BASE TEST: PASS zero-page-reserved=PASS "
                     "first-allocation=0x100000 dynamic-reservation=fail-fast");
        return passed;
}

int main(void)
{
        if (!host_zero_page_allocator_test())
                return 1;

        /* The boot mapper also creates a low-half identity map. Keep the fake
     * physical RAM below Sv39's 2^38 low-canonical boundary on x86-64 hosts.
     */
        void* arena = mmap((void*)(uintptr_t)UINT64_C(0x40000000),
                           TEST_RAM_SIZE, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
                           -1, 0);
#ifdef MAP_32BIT
        if (arena == MAP_FAILED)
                arena = mmap(NULL, TEST_RAM_SIZE, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
#endif
        if (arena == MAP_FAILED) {
                perror("mmap");
                return 2;
        }
        const uintptr_t base = (uintptr_t)arena;
        if (base >= UINT64_C(0x0000004000000000)) {
                puts("HOST MEMORY TEST: unable to reserve low-canonical RAM arena");
                return 2;
        }
        const uintptr_t fdt_address = base + 31U * 1024U * 1024U;
        make_fdt((unsigned char*)fdt_address, base, fdt_address);

        const uintptr_t kernel_begin = base + 64U * 1024U;
        const uintptr_t kernel_end = base + 320U * 1024U;
        if (!memory_init(fdt_address, kernel_begin, kernel_end)) {
                puts("HOST MEMORY TEST: init FAIL");
                return 1;
        }
        MemoryInfo info;
        if (!memory_get_info(&info))
                return 1;
        if (info.memory_banks != 2U || info.managed_pages != 7084U ||
            !info.fdt_reserved_memory_present ||
            info.fdt_reserved_memory_regions != 2U ||
            info.fdt_reserved_memory_ram_regions != 2U ||
            info.fdt_reserved_memory_no_map_regions != 1U ||
            memory_phys_to_virt(base + 2U * 1024U * 1024U, (size_t)PAGE_SIZE) ==
                    NULL) {
                puts("HOST MEMORY TEST: range-accounting FAIL");
                return 1;
        }
        if (!host_fdt_firmware_reservation_allocator_test(base)) {
                puts("HOST FDT FIRMWARE RESERVATION TEST: FAIL");
                return 1;
        }
        puts("HOST FDT FIRMWARE RESERVATION TEST: PASS node=present "
             "regions=2 ram-overlap=2 raw-range-query=PASS no-map=1 "
             "firmware-reserved=not-allocated "
             "mappable-reserved=PASS missing-node-detected=PASS");
        if (!memory_selftest()) {
                puts("HOST MEMORY TEST: selftest FAIL");
                return 1;
        }
        if (!sv39_selftest()) {
                puts("HOST SV39 TEST: FAIL");
                return 1;
        }
        if (!host_sv39_oom_tests()) {
                puts("HOST SV39 OOM TEST: FAIL");
                return 1;
        }
        puts("HOST SV39 TEST: PASS levels=3 leaf-sizes=4K/2M/1G "
             "canonical=PASS permissions=PASS satp-build=PASS reclaim=PASS");
        puts("HOST SV39 OOM TEST: PASS partial-allocation-rollback=PASS "
             "free-page-accounting=PASS");
        if (!host_boot_vm_tests(kernel_begin, kernel_end)) {
                puts("HOST BOOT VM TEST: FAIL");
                return 1;
        }
        if (!heap_init() || !heap_selftest() || !host_slab_boundary_tests()) {
                puts("HOST HEAP TEST: FAIL");
                return 1;
        }
        if (!host_heap_specialized_tests()) {
                puts("HOST HEAP SPECIALIZED: FAIL");
                return 1;
        }
        HeapInfo heap;
        SlabInfo slab;
        if (!heap_get_info(&heap) || heap.allocated_blocks != 0 ||
            heap.extent_count == 0 || !slab_get_info(&slab) ||
            !slab_validate() || slab.pages != 0 ||
            slab.allocated_objects != 0) {
                puts("HOST HEAP TEST: accounting FAIL");
                return 1;
        }
        printf("HOST HEAP TEST: PASS extents=%zu peak-allocated-bytes=%zu\n",
               heap.extent_count, heap.peak_allocated_bytes);
        printf("HOST SLAB TEST: PASS classes=%u pages=%zu allocated=%zu\n",
               (unsigned)SLAB_CLASS_COUNT, slab.pages, slab.allocated_objects);

        /* Exercise mixed-size allocation, reuse, coalescing, and extent release. */
        enum { HEAP_STRESS_COUNT = 512 };

        void* heap_ptrs[HEAP_STRESS_COUNT] = { 0 };
        size_t heap_sizes[HEAP_STRESS_COUNT] = { 0 };
        for (size_t i = 0; i < HEAP_STRESS_COUNT; ++i) {
                const size_t size = ((i * 977U) % 8192U) + 1U;
                heap_ptrs[i] = kmalloc(size);
                heap_sizes[i] = size;
                if (heap_ptrs[i] == NULL ||
                    (((uintptr_t)heap_ptrs[i]) & 15U) != 0) {
                        puts("HOST HEAP TEST: stress allocation FAIL");
                        return 1;
                }
                memset(heap_ptrs[i], (int)(i & 0xffU), size);
        }
        if (!heap_validate()) {
                puts("HOST HEAP TEST: stress allocation invariants FAIL");
                return 1;
        }
        for (size_t i = 0; i < HEAP_STRESS_COUNT; ++i) {
                const unsigned char expected = (unsigned char)(i & 0xffU);
                const unsigned char* bytes = heap_ptrs[i];
                for (size_t j = 0; j < heap_sizes[i]; ++j) {
                        if (bytes[j] != expected) {
                                puts("HOST HEAP TEST: stress data FAIL");
                                return 1;
                        }
                }
        }
        for (size_t i = 1; i < HEAP_STRESS_COUNT; i += 2U)
                if (!kfree_checked(heap_ptrs[i])) {
                        puts("HOST HEAP TEST: odd release FAIL");
                        return 1;
                }
        if (!heap_validate()) {
                puts("HOST HEAP TEST: odd-release invariants FAIL");
                return 1;
        }
        for (size_t i = 0; i < HEAP_STRESS_COUNT; i += 2U)
                if (!kfree_checked(heap_ptrs[i])) {
                        puts("HOST HEAP TEST: even release FAIL");
                        return 1;
                }
        HeapInfo after_stress;
        if (!heap_get_info(&after_stress) ||
            after_stress.allocated_blocks != 0 ||
            after_stress.allocated_bytes != 0 ||
            after_stress.extent_count != 1U ||
            after_stress.extent_pages != 1U || !heap_validate() ||
            kfree_checked((void*)((uintptr_t)heap_ptrs[0] + 16U))) {
                /* The interior-pointer free must be rejected; the expression above
         * is expected to be false, so reaching this branch indicates failure.
         */
                puts("HOST HEAP TEST: final accounting/invalid-free FAIL");
                return 1;
        }

        uintptr_t allocated[7168];
        size_t allocated_count = 0;
        for (;;) {
                const uintptr_t page = memory_page_alloc();
                if (page == 0)
                        break;
                const bool in_bank_one = page >= base &&
                                         page < base + 16U * 1024U * 1024U;
                const bool in_bank_two = page >= base + 20U * 1024U * 1024U &&
                                         page < base + TEST_RAM_SIZE;
                const bool in_kernel = page < kernel_end &&
                                       page + PAGE_SIZE > kernel_begin;
                const bool in_memreserve =
                        page >= base + 8U * 1024U * 1024U &&
                        page < base + 8U * 1024U * 1024U + 4096U;
                const bool in_reserved_memory =
                        page >= base + 10U * 1024U * 1024U &&
                        page < base + 10U * 1024U * 1024U + 8192U;
                const bool is_fdt = page >= fdt_address &&
                                    page < fdt_address + 4096U;
                if ((!in_bank_one && !in_bank_two) || in_kernel ||
                    in_memreserve || in_reserved_memory || is_fdt ||
                    allocated_count >= 7168U) {
                        puts("HOST MEMORY TEST: reservation/hole FAIL");
                        return 1;
                }
                allocated[allocated_count++] = page;
        }
        if (allocated_count != info.managed_pages - heap.extent_pages) {
                /* Every managed page should be allocatable after reservations. */
                puts("HOST MEMORY TEST: capacity FAIL");
                return 1;
        }
        for (size_t i = allocated_count; i > 0; --i) {
                if (!memory_page_free(allocated[i - 1U])) {
                        puts("HOST MEMORY TEST: release FAIL");
                        return 1;
                }
        }
        const uintptr_t probe_page = memory_page_alloc();
        if (probe_page == 0 || !memory_page_free(probe_page) ||
            memory_page_free(probe_page)) {
                puts("HOST MEMORY TEST: double-free FAIL");
                return 1;
        }

        const unsigned char saved_magic = ((unsigned char*)fdt_address)[0];
        ((unsigned char*)fdt_address)[0] = 0;
        if (memory_init(fdt_address, kernel_begin, kernel_end)) {
                puts("HOST MEMORY TEST: malformed-FDT rejection FAIL");
                return 1;
        }
        ((unsigned char*)fdt_address)[0] = saved_magic;
        if (!memory_init(fdt_address, kernel_begin, kernel_end) ||
            memory_direct_map_is_active()) {
                puts("HOST MEMORY TEST: PA/VA setup FAIL");
                return 1;
        }
        const uintptr_t probe_physical = base + 2U * 1024U * 1024U;
        void* identity_pointer =
                memory_phys_to_virt(probe_physical, (size_t)PAGE_SIZE);
        if ((uintptr_t)identity_pointer != probe_physical ||
            memory_phys_to_virt(base + 18U * 1024U * 1024U,
                                (size_t)PAGE_SIZE) != NULL ||
            memory_phys_to_virt(base + 10U * 1024U * 1024U,
                                (size_t)PAGE_SIZE) != NULL ||
            !memory_direct_map_activate() || !memory_direct_map_is_active()) {
                puts("HOST MEMORY TEST: PA/VA activation FAIL");
                return 1;
        }
        void* direct_pointer =
                memory_phys_to_virt(probe_physical, (size_t)PAGE_SIZE);
        const uintptr_t expected_direct = (uintptr_t)VM_LAYOUT_DIRECT_MAP_BASE +
                                          (probe_physical - info.physical_base);
        if ((uintptr_t)direct_pointer != expected_direct ||
            (uintptr_t)direct_pointer == probe_physical ||
            memory_phys_to_virt(base + 18U * 1024U * 1024U,
                                (size_t)PAGE_SIZE) != NULL ||
            memory_phys_to_virt(base + 10U * 1024U * 1024U,
                                (size_t)PAGE_SIZE) != NULL) {
                puts("HOST MEMORY TEST: PA/VA translation FAIL");
                return 1;
        }
        puts("HOST PA/VA CONTRACT TEST: PASS identity-before-activation=PASS "
             "direct-map-after-activation=PASS ram-hole=reject no-map=reject");
        printf("HOST MEMORY TEST: PASS banks=%" PRIu32 " reserved=%" PRIu32
               " managed-pages=%" PRIu64 " free-pages-before-tests=%" PRIu64
               "\n",
               info.memory_banks, info.reserved_regions, info.managed_pages,
               info.free_pages);
        munmap(arena, TEST_RAM_SIZE);
        return 0;
}
