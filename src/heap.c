#include "heap.h"

#include <limits.h>
#include <stdint.h>

#include "arch/irq.h"
#include "memory.h"
#include "slab.h"

#define HEAP_EXTENT_MAGIC    UINT64_C(0x5a434c4845415031)
#define HEAP_BLOCK_ALLOCATED ((size_t)1U)
#define HEAP_FLAG_MASK       ((size_t)15U)
#define HEAP_ALIGNMENT       ((size_t)16U)
#define HEAP_MIN_PAYLOAD     ((size_t)16U)

typedef struct HeapExtent HeapExtent;
typedef struct HeapBlock HeapBlock;

struct __attribute__((aligned(16))) HeapBlock {
        size_t size_flags;
        size_t previous_size;
        HeapExtent* extent;
        HeapBlock* free_previous;
        HeapBlock* free_next;
};

struct __attribute__((aligned(16))) HeapExtent {
        uint64_t magic;
        uintptr_t physical_base;
        size_t page_count;
        size_t total_size;
        HeapExtent* next;
        HeapBlock* first_block;
};

_Static_assert((sizeof(HeapBlock) & 15U) == 0, "heap block header alignment");
_Static_assert((sizeof(HeapExtent) & 15U) == 0, "heap extent header alignment");

static HeapExtent* extent_list;
static HeapExtent* root_extent;
static HeapBlock* free_list;
static HeapInfo heap_info;
static bool heap_ready;

static bool add_size(size_t a, size_t b, size_t* out)
{
        if (SIZE_MAX - a < b)
                return false;
        *out = a + b;
        return true;
}

static bool align_size(size_t value, size_t* out)
{
        size_t adjusted;
        if (!add_size(value, HEAP_ALIGNMENT - 1U, &adjusted))
                return false;
        *out = adjusted & ~(HEAP_ALIGNMENT - 1U);
        return true;
}

static size_t block_size(const HeapBlock* block)
{
        return block->size_flags & ~HEAP_FLAG_MASK;
}

static bool block_is_allocated(const HeapBlock* block)
{
        return (block->size_flags & HEAP_BLOCK_ALLOCATED) != 0;
}

static void free_list_remove(HeapBlock* block)
{
        if (block->free_previous != NULL)
                block->free_previous->free_next = block->free_next;
        else
                free_list = block->free_next;
        if (block->free_next != NULL)
                block->free_next->free_previous = block->free_previous;
        block->free_previous = NULL;
        block->free_next = NULL;
}

static void free_list_insert(HeapBlock* block)
{
        block->free_previous = NULL;
        block->free_next = free_list;
        if (free_list != NULL)
                free_list->free_previous = block;
        free_list = block;
}

static HeapExtent* find_extent_containing(uintptr_t address)
{
        for (HeapExtent* extent = extent_list; extent != NULL;
             extent = extent->next) {
                const uintptr_t begin = (uintptr_t)extent;
                if (address >= begin && address - begin < extent->total_size)
                        return extent;
        }
        return NULL;
}

static bool extent_create(size_t requested_block_size)
{
        size_t minimum;
        if (!add_size(sizeof(HeapExtent), sizeof(HeapBlock), &minimum) ||
            !add_size(minimum, requested_block_size, &minimum))
                return false;
        size_t pages = minimum / (size_t)PAGE_SIZE;
        if ((minimum % (size_t)PAGE_SIZE) != 0)
                ++pages;
        if (pages == 0 || pages > SIZE_MAX / (size_t)PAGE_SIZE)
                return false;

        const uintptr_t base = memory_page_alloc_contiguous(pages);
        if (base == 0)
                return false;
        const size_t total = pages * (size_t)PAGE_SIZE;
        HeapExtent* extent = (HeapExtent*)memory_phys_to_virt(base, total);
        if (extent == NULL) {
                (void)memory_page_free_contiguous(base, pages);
                return false;
        }
        extent->magic = HEAP_EXTENT_MAGIC;
        extent->physical_base = base;
        extent->page_count = pages;
        extent->total_size = total;
        extent->next = extent_list;

        const uintptr_t virtual_base = (uintptr_t)extent;
        const uintptr_t first_address = virtual_base + sizeof(HeapExtent);
        const uintptr_t sentinel_address =
                virtual_base + total - sizeof(HeapBlock);
        if (sentinel_address <= first_address + sizeof(HeapBlock)) {
                (void)memory_page_free_contiguous(base, pages);
                return false;
        }

        HeapBlock* first = (HeapBlock*)first_address;
        const size_t available = (size_t)(sentinel_address - first_address);
        first->size_flags = available;
        first->previous_size = 0;
        first->extent = extent;
        first->free_previous = NULL;
        first->free_next = NULL;

        HeapBlock* sentinel = (HeapBlock*)sentinel_address;
        sentinel->size_flags = HEAP_BLOCK_ALLOCATED;
        sentinel->previous_size = available;
        sentinel->extent = extent;
        sentinel->free_previous = NULL;
        sentinel->free_next = NULL;

        extent->first_block = first;
        extent_list = extent;
        if (root_extent == NULL)
                root_extent = extent;
        ++heap_info.extent_count;
        heap_info.extent_pages += pages;
        heap_info.free_bytes += available;
        free_list_insert(first);
        return true;
}

bool heap_init(void)
{
        MemoryInfo memory;
        if (heap_ready || !memory_get_info(&memory) || memory.free_pages == 0)
                return false;
        extent_list = NULL;
        root_extent = NULL;
        free_list = NULL;
        heap_info = (HeapInfo){ 0 };
        if (!slab_init())
                return false;
        heap_ready = true;
        return true;
}

void* kmalloc(size_t requested_size)
{
        if (!heap_ready || requested_size == 0)
                return NULL;
        if (requested_size <= SLAB_MAX_OBJECT_SIZE) {
                void* small = slab_alloc(requested_size);
                if (small != NULL)
                        return small;
        }
        uintptr_t irq_state;
        irq_state = arch_irq_save();
        size_t payload;
        size_t needed;
        if (!align_size(requested_size < HEAP_MIN_PAYLOAD ? HEAP_MIN_PAYLOAD :
                                                            requested_size,
                        &payload) ||
            !add_size(sizeof(HeapBlock), payload, &needed)) {
                ++heap_info.allocation_failures;
                arch_irq_restore(irq_state);
                return NULL;
        }

        HeapBlock* block = free_list;
        while (block != NULL && block_size(block) < needed)
                block = block->free_next;
        if (block == NULL) {
                if (!extent_create(needed)) {
                        ++heap_info.allocation_failures;
                        arch_irq_restore(irq_state);
                        return NULL;
                }
                block = free_list;
                while (block != NULL && block_size(block) < needed)
                        block = block->free_next;
        }
        if (block == NULL) {
                ++heap_info.allocation_failures;
                arch_irq_restore(irq_state);
                return NULL;
        }

        const size_t original_size = block_size(block);
        free_list_remove(block);
        const size_t remainder_size = original_size - needed;
        if (remainder_size >= sizeof(HeapBlock) + HEAP_MIN_PAYLOAD) {
                block->size_flags = needed | HEAP_BLOCK_ALLOCATED;
                HeapBlock* remainder = (HeapBlock*)((uintptr_t)block + needed);
                remainder->size_flags = remainder_size;
                remainder->previous_size = needed;
                remainder->extent = block->extent;
                remainder->free_previous = NULL;
                remainder->free_next = NULL;
                HeapBlock* following =
                        (HeapBlock*)((uintptr_t)remainder + remainder_size);
                following->previous_size = remainder_size;
                free_list_insert(remainder);
                heap_info.free_bytes -= needed;
        } else {
                block->size_flags = original_size | HEAP_BLOCK_ALLOCATED;
                heap_info.free_bytes -= original_size;
        }
        block->free_previous = NULL;
        block->free_next = NULL;
        ++heap_info.allocated_blocks;
        const size_t actual_payload = block_size(block) - sizeof(HeapBlock);
        heap_info.allocated_bytes += actual_payload;
        if (heap_info.allocated_bytes > heap_info.peak_allocated_bytes)
                heap_info.peak_allocated_bytes = heap_info.allocated_bytes;
        void* result = (void*)((uintptr_t)block + sizeof(HeapBlock));
        arch_irq_restore(irq_state);
        return result;
}

void* kcalloc(size_t count, size_t size)
{
        if (count == 0 || size == 0 || count > SIZE_MAX / size)
                return NULL;
        const size_t total = count * size;
        void* pointer = kmalloc(total);
        if (pointer == NULL)
                return NULL;
        unsigned char* bytes = pointer;
        for (size_t i = 0; i < total; ++i)
                bytes[i] = 0;
        return pointer;
}

static bool release_extent_if_empty(HeapExtent* extent, HeapBlock* block)
{
        if (extent == root_extent)
                return false;
        const uintptr_t first_address = (uintptr_t)extent->first_block;
        const uintptr_t sentinel_address =
                (uintptr_t)extent + extent->total_size - sizeof(HeapBlock);
        const size_t whole_free_size =
                (size_t)(sentinel_address - first_address);
        if (block != extent->first_block ||
            block_size(block) != whole_free_size)
                return false;

        free_list_remove(block);
        HeapExtent** link = &extent_list;
        while (*link != NULL && *link != extent)
                link = &(*link)->next;
        if (*link != extent) {
                free_list_insert(block);
                return false;
        }
        *link = extent->next;
        const size_t pages = extent->page_count;
        const uintptr_t physical_base = extent->physical_base;
        if (!memory_page_free_contiguous(physical_base, pages)) {
                extent->next = extent_list;
                extent_list = extent;
                free_list_insert(block);
                return false;
        }
        --heap_info.extent_count;
        heap_info.extent_pages -= pages;
        heap_info.free_bytes -= (size_t)(sentinel_address - first_address);
        return true;
}

bool kfree_checked(void* pointer)
{
        if (pointer == NULL || !heap_ready)
                return pointer == NULL;
        bool slab_valid = false;
        if (slab_release_if_owned(pointer, &slab_valid))
                return slab_valid;
        uintptr_t irq_state;
        irq_state = arch_irq_save();
        const uintptr_t address = (uintptr_t)pointer;
        HeapExtent* extent = find_extent_containing(address);
        if (extent == NULL || extent->magic != HEAP_EXTENT_MAGIC ||
            (address & (HEAP_ALIGNMENT - 1U)) != 0) {
                arch_irq_restore(irq_state);
                return false;
        }

        HeapBlock* block = extent->first_block;
        const uintptr_t sentinel_address =
                (uintptr_t)extent + extent->total_size - sizeof(HeapBlock);
        bool found = false;
        size_t walked = 0;
        while ((uintptr_t)block < sentinel_address &&
               walked++ < extent->total_size / sizeof(HeapBlock)) {
                const size_t current_size = block_size(block);
                if (current_size < sizeof(HeapBlock) + HEAP_MIN_PAYLOAD ||
                    (current_size & (HEAP_ALIGNMENT - 1U)) != 0 ||
                    current_size > sentinel_address - (uintptr_t)block ||
                    block->extent != extent)
                        break;
                if ((uintptr_t)block + sizeof(HeapBlock) == address) {
                        found = true;
                        break;
                }
                block = (HeapBlock*)((uintptr_t)block + current_size);
        }
        if (!found || !block_is_allocated(block)) {
                arch_irq_restore(irq_state);
                return false;
        }

        const size_t released_block_size = block_size(block);
        const size_t released_payload = released_block_size - sizeof(HeapBlock);
        block->size_flags &= ~HEAP_BLOCK_ALLOCATED;
        heap_info.allocated_bytes -= released_payload;
        --heap_info.allocated_blocks;

        HeapBlock* next = (HeapBlock*)((uintptr_t)block + block_size(block));
        if ((uintptr_t)next < sentinel_address && !block_is_allocated(next)) {
                free_list_remove(next);
                block->size_flags = block_size(block) + block_size(next);
                next = (HeapBlock*)((uintptr_t)block + block_size(block));
                next->previous_size = block_size(block);
        }
        if (block->previous_size != 0) {
                HeapBlock* previous =
                        (HeapBlock*)((uintptr_t)block - block->previous_size);
                if (!block_is_allocated(previous)) {
                        free_list_remove(previous);
                        previous->size_flags =
                                block_size(previous) + block_size(block);
                        block = previous;
                        next = (HeapBlock*)((uintptr_t)block +
                                            block_size(block));
                        next->previous_size = block_size(block);
                }
        }
        free_list_insert(block);
        /* Count only the block just freed; coalesced neighbors were already free.
   */
        heap_info.free_bytes += released_block_size;
        const bool released = release_extent_if_empty(extent, block);
        (void)released;
        arch_irq_restore(irq_state);
        return true;
}

void kfree(void* pointer)
{
        if (pointer != NULL)
                (void)kfree_checked(pointer);
}

bool heap_get_info(HeapInfo* out)
{
        if (!heap_ready || out == NULL)
                return false;
        uintptr_t irq_state;
        irq_state = arch_irq_save();
        *out = heap_info;
        arch_irq_restore(irq_state);
        return true;
}

static bool extent_has_free_block(const HeapExtent* extent,
                                  const HeapBlock* wanted)
{
        const uintptr_t sentinel_address =
                (uintptr_t)extent + extent->total_size - sizeof(HeapBlock);
        HeapBlock* block = extent->first_block;
        size_t walked = 0;
        while ((uintptr_t)block < sentinel_address &&
               walked++ < extent->total_size / sizeof(HeapBlock)) {
                if (block == wanted)
                        return !block_is_allocated(block);
                const size_t size = block_size(block);
                if (size < sizeof(HeapBlock) + HEAP_MIN_PAYLOAD ||
                    (size & (HEAP_ALIGNMENT - 1U)) != 0 ||
                    size > sentinel_address - (uintptr_t)block)
                        return false;
                block = (HeapBlock*)((uintptr_t)block + size);
        }
        return false;
}

static bool heap_validate_locked(void)
{
        if (!heap_ready)
                return false;
        if (extent_list == NULL || root_extent == NULL)
                return extent_list == NULL && root_extent == NULL &&
                       free_list == NULL && heap_info.extent_count == 0 &&
                       heap_info.extent_pages == 0 &&
                       heap_info.allocated_blocks == 0 &&
                       heap_info.allocated_bytes == 0 &&
                       heap_info.free_bytes == 0;

        size_t extent_count = 0;
        size_t extent_pages = 0;
        size_t free_bytes = 0;
        size_t allocated_blocks = 0;
        size_t allocated_bytes = 0;
        size_t physical_free_blocks = 0;
        bool root_seen = false;

        for (HeapExtent* extent = extent_list; extent != NULL;
             extent = extent->next) {
                if (++extent_count > heap_info.extent_count ||
                    extent->magic != HEAP_EXTENT_MAGIC ||
                    (extent->physical_base & ((uintptr_t)PAGE_SIZE - 1U)) !=
                            0U ||
                    memory_phys_to_virt(extent->physical_base,
                                        extent->total_size) != extent ||
                    extent->page_count == 0 ||
                    extent->page_count > SIZE_MAX / (size_t)PAGE_SIZE ||
                    extent->total_size !=
                            extent->page_count * (size_t)PAGE_SIZE)
                        return false;

                const uintptr_t base = (uintptr_t)extent;
                if ((base & (HEAP_ALIGNMENT - 1U)) != 0 ||
                    UINTPTR_MAX - base < extent->total_size ||
                    extent->first_block !=
                            (HeapBlock*)(base + sizeof(HeapExtent)))
                        return false;

                const uintptr_t end = base + extent->total_size;
                const uintptr_t sentinel_address = end - sizeof(HeapBlock);
                if ((uintptr_t)extent->first_block >= sentinel_address)
                        return false;

                size_t previous_size = 0;
                bool previous_was_free = false;
                HeapBlock* block = extent->first_block;
                size_t walked = 0;
                while ((uintptr_t)block < sentinel_address) {
                        const uintptr_t address = (uintptr_t)block;
                        if (++walked > extent->total_size / sizeof(HeapBlock) ||
                            (address & (HEAP_ALIGNMENT - 1U)) != 0 ||
                            block->extent != extent ||
                            block->previous_size != previous_size ||
                            (block->size_flags &
                             (HEAP_FLAG_MASK & ~HEAP_BLOCK_ALLOCATED)) != 0)
                                return false;

                        const size_t size = block_size(block);
                        if (size < sizeof(HeapBlock) + HEAP_MIN_PAYLOAD ||
                            (size & (HEAP_ALIGNMENT - 1U)) != 0 ||
                            size > sentinel_address - address)
                                return false;

                        if (block_is_allocated(block)) {
                                if (block->free_previous != NULL ||
                                    block->free_next != NULL ||
                                    !add_size(allocated_bytes,
                                              size - sizeof(HeapBlock),
                                              &allocated_bytes) ||
                                    allocated_blocks == SIZE_MAX)
                                        return false;
                                ++allocated_blocks;
                                previous_was_free = false;
                        } else {
                                if (previous_was_free ||
                                    !add_size(free_bytes, size, &free_bytes) ||
                                    physical_free_blocks == SIZE_MAX)
                                        return false;
                                ++physical_free_blocks;
                                previous_was_free = true;
                        }
                        previous_size = size;
                        block = (HeapBlock*)(address + size);
                }

                if ((uintptr_t)block != sentinel_address ||
                    block->extent != extent || block_size(block) != 0 ||
                    !block_is_allocated(block) ||
                    block->previous_size != previous_size ||
                    block->free_previous != NULL || block->free_next != NULL ||
                    (block->size_flags &
                     (HEAP_FLAG_MASK & ~HEAP_BLOCK_ALLOCATED)) != 0)
                        return false;

                if (!add_size(extent_pages, extent->page_count, &extent_pages))
                        return false;
                if (extent == root_extent)
                        root_seen = true;
        }

        if (!root_seen || extent_count != heap_info.extent_count ||
            extent_pages != heap_info.extent_pages ||
            free_bytes != heap_info.free_bytes ||
            allocated_blocks != heap_info.allocated_blocks ||
            allocated_bytes != heap_info.allocated_bytes ||
            heap_info.peak_allocated_bytes < heap_info.allocated_bytes)
                return false;

        /* Every free physical block must occur exactly once in the free list. */
        size_t listed_free_blocks = 0;
        HeapBlock* previous = NULL;
        HeapBlock* node = free_list;
        while (node != NULL) {
                if (listed_free_blocks >= physical_free_blocks)
                        return false; /* Also rejects free-list cycles. */
                HeapExtent* extent = find_extent_containing((uintptr_t)node);
                if (extent == NULL || !extent_has_free_block(extent, node) ||
                    node->free_previous != previous)
                        return false;
                previous = node;
                node = node->free_next;
                ++listed_free_blocks;
        }
        if (listed_free_blocks != physical_free_blocks)
                return false;

        return true;
}

bool heap_validate(void)
{
        if (!heap_ready)
                return false;
        uintptr_t irq_state;
        irq_state = arch_irq_save();
        const bool valid = heap_validate_locked() && slab_validate();
        arch_irq_restore(irq_state);
        return valid;
}

/*
 * Compare the allocator's stable state with a snapshot taken when the heap
 * consists of one completely free root extent.
 *
 * allocation_failure_delta accounts for the deliberate SIZE_MAX rejection
 * performed near the end of heap_selftest().
 */
static bool heap_matches_root_baseline(const HeapInfo* baseline,
                                       const HeapExtent* baseline_root,
                                       size_t allocation_failure_delta)
{
        if (baseline == NULL || baseline_root == NULL ||
            baseline->allocation_failures > SIZE_MAX - allocation_failure_delta)
                return false;

        uintptr_t irq_state;
        irq_state = arch_irq_save();

        const bool heap_is_valid = heap_validate_locked();
        const bool topology_matches =
                heap_is_valid && root_extent == baseline_root &&
                extent_list == baseline_root && baseline_root->next == NULL &&
                free_list == baseline_root->first_block && free_list != NULL &&
                free_list->free_previous == NULL &&
                free_list->free_next == NULL &&
                !block_is_allocated(free_list) &&
                block_size(free_list) == baseline->free_bytes;

        const bool accounting_matches =
                heap_info.extent_count == baseline->extent_count &&
                heap_info.extent_pages == baseline->extent_pages &&
                heap_info.allocated_blocks == baseline->allocated_blocks &&
                heap_info.allocated_bytes == baseline->allocated_bytes &&
                heap_info.free_bytes == baseline->free_bytes &&
                heap_info.allocation_failures ==
                        baseline->allocation_failures +
                                allocation_failure_delta &&
                heap_info.peak_allocated_bytes >=
                        baseline->peak_allocated_bytes;

        const bool valid = heap_is_valid && topology_matches &&
                           accounting_matches;

        arch_irq_restore(irq_state);
        return valid;
}

static bool heap_info_equal(const HeapInfo* left, const HeapInfo* right)
{
        return left != NULL && right != NULL &&
               left->extent_count == right->extent_count &&
               left->extent_pages == right->extent_pages &&
               left->allocated_blocks == right->allocated_blocks &&
               left->allocated_bytes == right->allocated_bytes &&
               left->free_bytes == right->free_bytes &&
               left->peak_allocated_bytes == right->peak_allocated_bytes &&
               left->allocation_failures == right->allocation_failures;
}

bool heap_selftest(void)
{
        enum { SELFTEST_SLOTS = 48 };

        unsigned char* initial[5] = { NULL, NULL, NULL, NULL, NULL };
        unsigned char* slots[SELFTEST_SLOTS] = { NULL };
        size_t slot_sizes[SELFTEST_SLOTS] = { 0 };
        unsigned char* large = NULL;
        int foreign_object = 0;

        if (!heap_ready || !heap_validate() || !slab_selftest())
                return false;
        if (kmalloc(0) != NULL || kcalloc(0, 8U) != NULL ||
            kcalloc(8U, 0) != NULL || kcalloc(SIZE_MAX, 2U) != NULL ||
            !kfree_checked(NULL))
                return false;

        initial[0] = kmalloc(1U);
        initial[1] = kmalloc(33U);
        initial[2] = kmalloc(2000U);
        initial[3] = kmalloc(6000U);
        initial[4] = kcalloc(32U, 8U);
        for (size_t i = 0; i < 5U; ++i)
                if (initial[i] == NULL)
                        goto fail;

        for (size_t i = 0; i < 5U; ++i)
                if (((uintptr_t)initial[i] & (HEAP_ALIGNMENT - 1U)) != 0)
                        goto fail;
        for (size_t i = 0; i < 256U; ++i)
                if (initial[4][i] != 0)
                        goto fail;

        initial[0][0] = 0xa5U;
        initial[1][32] = 0x5aU;
        initial[2][1999] = 0x3cU;
        initial[3][5999] = 0xc3U;
        if (initial[0][0] != 0xa5U || initial[1][32] != 0x5aU ||
            initial[2][1999] != 0x3cU || initial[3][5999] != 0xc3U)
                goto fail;

        /*
   * Reject foreign, unaligned, and interior pointers.  These operations
   * must not mutate either allocator topology or any accounting counter.
   */
        HeapInfo before_invalid_free;
        HeapInfo after_invalid_free;
        if (!heap_get_info(&before_invalid_free) ||
            kfree_checked(&foreign_object) || kfree_checked(initial[1] + 1U) ||
            kfree_checked(initial[1] + 16U) ||
            !heap_get_info(&after_invalid_free) ||
            !heap_info_equal(&before_invalid_free, &after_invalid_free) ||
            !heap_validate())
                goto fail;

        unsigned char* freed_b = initial[1];
        if (!kfree_checked(initial[1]))
                goto fail;
        initial[1] = NULL;
        if (kfree_checked(freed_b) || !kfree_checked(initial[0]))
                goto fail;
        initial[0] = NULL;
        if (!heap_validate())
                goto fail;

        /* Deterministic mixed-size fragmentation and two-sided coalescing. */
        for (size_t i = 0; i < SELFTEST_SLOTS; ++i) {
                slot_sizes[i] = ((i * 193U) % 1536U) + 1U;
                slots[i] = kmalloc(slot_sizes[i]);
                if (slots[i] == NULL ||
                    ((uintptr_t)slots[i] & (HEAP_ALIGNMENT - 1U)) != 0)
                        goto fail;
                for (size_t j = 0; j < slot_sizes[i]; ++j)
                        slots[i][j] = (unsigned char)(i ^ j ^ 0x6dU);
        }
        if (!heap_validate())
                goto fail;
        for (size_t i = 1; i < SELFTEST_SLOTS; i += 2U) {
                for (size_t j = 0; j < slot_sizes[i]; ++j)
                        if (slots[i][j] != (unsigned char)(i ^ j ^ 0x6dU))
                                goto fail;
                if (!kfree_checked(slots[i]))
                        goto fail;
                slots[i] = NULL;
        }
        if (!heap_validate())
                goto fail;
        for (size_t i = 0; i < SELFTEST_SLOTS; i += 2U) {
                for (size_t j = 0; j < slot_sizes[i]; ++j)
                        if (slots[i][j] != (unsigned char)(i ^ j ^ 0x6dU))
                                goto fail;
                if (!kfree_checked(slots[i]))
                        goto fail;
                slots[i] = NULL;
        }
        if (!heap_validate())
                goto fail;

        for (size_t i = 0; i < 5U; ++i) {
                if (initial[i] != NULL) {
                        if (!kfree_checked(initial[i]))
                                goto fail;
                        initial[i] = NULL;
                }
        }
        if (!heap_validate())
                goto fail;

        HeapInfo baseline;
        if (!heap_get_info(&baseline) || baseline.allocated_blocks != 0 ||
            baseline.allocated_bytes != 0 || baseline.extent_count != 1U ||
            baseline.extent_pages != 1U || baseline.free_bytes == 0 ||
            extent_list == NULL || extent_list != root_extent ||
            root_extent->next != NULL ||
            free_list != root_extent->first_block || free_list == NULL ||
            free_list->free_previous != NULL || free_list->free_next != NULL ||
            block_is_allocated(free_list) ||
            block_size(free_list) != baseline.free_bytes ||
            !heap_matches_root_baseline(&baseline, root_extent, 0U))
                goto fail;

        /*
   * This is the authoritative free-byte baseline: it is captured only
   * after the first/root extent exists and all earlier test allocations
   * have been released and coalesced.
   */
        HeapExtent* baseline_root = root_extent;

        /* A large request must fit the coalesced root extent without growth. */
        HeapInfo current;
        large = kmalloc(3500U);
        if (large == NULL || !heap_get_info(&current) ||
            current.extent_count != 1U || current.extent_pages != 1U ||
            !heap_validate())
                goto fail;
        if (!kfree_checked(large))
                goto fail;
        large = NULL;
        if (!heap_matches_root_baseline(&baseline, baseline_root, 0U))
                goto fail;

        /* Exercise a multi-page extent and verify that it is returned on free. */
        large = kmalloc(3U * (size_t)PAGE_SIZE + 77U);
        if (large == NULL)
                goto fail;
        large[0] = 0x39U;
        large[3U * (size_t)PAGE_SIZE + 76U] = 0x93U;
        if (large[0] != 0x39U || large[3U * (size_t)PAGE_SIZE + 76U] != 0x93U ||
            !heap_get_info(&current) || current.extent_pages < 4U ||
            !heap_validate())
                goto fail;
        if (!kfree_checked(large))
                goto fail;
        large = NULL;
        if (!heap_get_info(&current) || current.extent_count != 1U ||
            current.extent_pages != 1U || !heap_validate() ||
            !heap_matches_root_baseline(&baseline, baseline_root, 0U))
                goto fail;

        /* Overflow rejection must not alter allocator topology or accounting. */
        HeapInfo before_failure;
        HeapInfo after_failure;
        if (!heap_get_info(&before_failure) ||
            before_failure.extent_count != baseline.extent_count ||
            before_failure.extent_pages != baseline.extent_pages ||
            before_failure.allocated_blocks != baseline.allocated_blocks ||
            before_failure.allocated_bytes != baseline.allocated_bytes ||
            before_failure.free_bytes != baseline.free_bytes ||
            before_failure.allocation_failures !=
                    baseline.allocation_failures ||
            before_failure.peak_allocated_bytes <
                    baseline.peak_allocated_bytes ||
            before_failure.allocation_failures == SIZE_MAX ||
            kmalloc(SIZE_MAX) != NULL || !heap_get_info(&after_failure) ||
            after_failure.extent_count != before_failure.extent_count ||
            after_failure.extent_pages != before_failure.extent_pages ||
            after_failure.free_bytes != before_failure.free_bytes ||
            after_failure.allocated_blocks != before_failure.allocated_blocks ||
            after_failure.allocated_bytes != before_failure.allocated_bytes ||
            after_failure.peak_allocated_bytes <
                    before_failure.peak_allocated_bytes ||
            after_failure.allocation_failures !=
                    before_failure.allocation_failures + 1U ||
            !heap_matches_root_baseline(&baseline, baseline_root, 1U))
                goto fail;

        return true;

fail:
        if (large != NULL)
                (void)kfree_checked(large);
        for (size_t i = 0; i < 5U; ++i)
                if (initial[i] != NULL)
                        (void)kfree_checked(initial[i]);
        for (size_t i = 0; i < SELFTEST_SLOTS; ++i)
                if (slots[i] != NULL)
                        (void)kfree_checked(slots[i]);
        return false;
}
