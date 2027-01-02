#ifndef ZCLPOS_HEAP_H
#define ZCLPOS_HEAP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
        size_t extent_count;
        size_t extent_pages;
        size_t allocated_blocks;
        size_t allocated_bytes;
        size_t free_bytes;
        size_t peak_allocated_bytes;
        size_t allocation_failures;
} HeapInfo;

/* Initialize after memory_init(); safe to call once during boot. */
bool heap_init(void);

/* General-purpose kernel heap; returned pointers are 16-byte aligned. */
void* kmalloc(size_t size);
void* kcalloc(size_t count, size_t size);
void kfree(void* pointer);

/* Checked release is provided for diagnostics and allocator self-tests. */
bool kfree_checked(void* pointer);
bool heap_get_info(HeapInfo* out);
/* Verify extent, physical-block, boundary-tag, and free-list invariants. */
bool heap_validate(void);
bool heap_selftest(void);

#endif
