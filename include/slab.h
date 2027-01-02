#ifndef ZCLPOS_SLAB_H
#define ZCLPOS_SLAB_H

#include <stdbool.h>
#include <stddef.h>

#define SLAB_MAX_OBJECT_SIZE 1024U
#define SLAB_CLASS_COUNT     7U

typedef struct {
        size_t pages;
        size_t slabs;
        size_t allocated_objects;
        size_t capacity_objects;
        size_t allocation_failures;
} SlabInfo;

bool slab_init(void);
void* slab_alloc(size_t size);
/* Returns true when pointer belongs to a slab page; *valid reports free result. */
bool slab_release_if_owned(void* pointer, bool* valid);
bool slab_validate(void);
bool slab_get_info(SlabInfo* out);
bool slab_selftest(void);

#endif
