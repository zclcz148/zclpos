#include "slab.h"

#include "types.h"

#include "arch/irq.h"
#include "memory.h"

#define SLAB_MAGIC        u64_c(0x5a434c534c414231)
#define SLAB_ALIGNMENT    ((size_t)16U)
#define SLAB_BITMAP_BYTES 32U
#define SLAB_PAGE_MASK    (~((usize)PAGE_SIZE - 1U))

typedef struct SlabPage SlabPage;

struct __attribute__((aligned(16))) SlabPage {
    u64       magic;
    usize     physical_address;
    SlabPage* next;
    void*     free_head;
    u16       class_index;
    u16       capacity;
    u16       allocated;
    u16       reserved;
    u8        bitmap[SLAB_BITMAP_BYTES];
};

_Static_assert((sizeof(SlabPage) & 15U) == 0U, "slab header alignment");
_Static_assert(sizeof(SlabPage) <= PAGE_SIZE, "slab header fits page");
_Static_assert(((PAGE_SIZE - sizeof(SlabPage)) / 16U) <= SLAB_BITMAP_BYTES * 8U,
               "slab bitmap covers the smallest size class");

static const size_t class_sizes[SLAB_CLASS_COUNT] = {
    16U, 32U, 64U, 128U, 256U, 512U, 1024U,
};
static SlabPage* class_pages[SLAB_CLASS_COUNT];
static SlabInfo  slab_info;
static bool      slab_ready;

static size_t
slab_objects_offset(void)
{
    const size_t size = sizeof(SlabPage);
    return (size + SLAB_ALIGNMENT - 1U) & ~(SLAB_ALIGNMENT - 1U);
}

static size_t
slab_capacity(size_t class_index)
{
    const size_t remaining = (size_t)PAGE_SIZE - slab_objects_offset();
    const size_t capacity  = remaining / class_sizes[class_index];
    return capacity > UINT16_MAX ? UINT16_MAX : capacity;
}

static bool
bitmap_test(const SlabPage* page, size_t index)
{
    return (page->bitmap[index / 8U] & (u8)(1U << (index % 8U))) != 0U;
}

static void
bitmap_set(SlabPage* page, size_t index)
{
    page->bitmap[index / 8U] |= (u8)(1U << (index % 8U));
}

static void
bitmap_clear(SlabPage* page, size_t index)
{
    page->bitmap[index / 8U] &= (u8) ~(u8)(1U << (index % 8U));
}

static usize
slab_object_begin(const SlabPage* page)
{
    return (usize)page + slab_objects_offset();
}

static void*
slab_page_create(size_t class_index)
{
    const usize address = memory_page_alloc();
    if (address == 0U)
        return NULL;

    SlabPage* page = (SlabPage*)memory_phys_to_virt(address, (size_t)PAGE_SIZE);
    if (page == NULL) {
        (void)memory_page_free(address);
        return NULL;
    }
    page->magic            = SLAB_MAGIC;
    page->physical_address = address;
    page->class_index      = (u16)class_index;
    page->capacity         = (u16)slab_capacity(class_index);
    page->allocated        = 0U;
    page->reserved         = 0U;
    page->next             = class_pages[class_index];
    page->free_head        = NULL;

    const size_t object_size = class_sizes[class_index];
    const usize  begin       = slab_object_begin(page);
    for (size_t i = page->capacity; i > 0U; --i) {
        void* object    = (void*)(begin + (i - 1U) * object_size);
        *(void**)object = page->free_head;
        page->free_head = object;
    }
    class_pages[class_index] = page;
    ++slab_info.pages;
    ++slab_info.slabs;
    slab_info.capacity_objects += page->capacity;
    return page;
}

bool
slab_init(void)
{
    if (slab_ready)
        return false;
    for (size_t i = 0; i < SLAB_CLASS_COUNT; ++i)
        class_pages[i] = NULL;
    slab_info  = (SlabInfo){ 0 };
    slab_ready = true;
    return true;
}

void*
slab_alloc(size_t size)
{
    if (!slab_ready || size == 0U || size > SLAB_MAX_OBJECT_SIZE)
        return NULL;
    size_t class_index = 0U;
    while (class_index < SLAB_CLASS_COUNT && class_sizes[class_index] < size)
        ++class_index;
    if (class_index == SLAB_CLASS_COUNT)
        return NULL;

    usize irq_state;
    irq_state      = arch_irq_save();
    SlabPage* page = class_pages[class_index];
    while (page != NULL && page->free_head == NULL)
        page = page->next;
    if (page == NULL) {
        page = slab_page_create(class_index);
        if (page == NULL) {
            ++slab_info.allocation_failures;
            arch_irq_restore(irq_state);
            return NULL;
        }
    }

    void* object        = page->free_head;
    page->free_head     = *(void**)object;
    const usize  offset = (usize)object - slab_object_begin(page);
    const size_t index  = (size_t)(offset / class_sizes[class_index]);
    if (index >= page->capacity || bitmap_test(page, index)) {
        ++slab_info.allocation_failures;
        arch_irq_restore(irq_state);
        return NULL;
    }
    bitmap_set(page, index);
    ++page->allocated;
    ++slab_info.allocated_objects;
    arch_irq_restore(irq_state);
    return object;
}

static void
slab_page_remove(SlabPage* page)
{
    const size_t class_index = page->class_index;
    SlabPage**   link        = &class_pages[class_index];
    while (*link != NULL && *link != page)
        link = &(*link)->next;
    if (*link != page)
        return;
    *link                 = page->next;
    const size_t capacity = page->capacity;
    page->magic           = 0U;
    --slab_info.pages;
    --slab_info.slabs;
    slab_info.capacity_objects -= capacity;
    (void)memory_page_free(page->physical_address);
}

bool
slab_release_if_owned(void* pointer, bool* valid)
{
    if (valid != NULL)
        *valid = false;
    if (pointer == NULL || !slab_ready)
        return false;

    const usize address   = (usize)pointer;
    const usize page_base = address & SLAB_PAGE_MASK;
    usize       irq_state;
    irq_state = arch_irq_save();
    for (size_t class_index = 0; class_index < SLAB_CLASS_COUNT;
         ++class_index) {
        SlabPage* page = class_pages[class_index];
        while (page != NULL) {
            if ((usize)page == page_base) {
                const size_t object_size = class_sizes[class_index];
                const usize  begin       = slab_object_begin(page);
                const usize  end = begin + (usize)page->capacity * object_size;
                if (page->magic != SLAB_MAGIC ||
                    page->class_index != class_index || address < begin ||
                    address >= end || ((address - begin) % object_size) != 0U) {
                    arch_irq_restore(irq_state);
                    return true;
                }
                const size_t index = (size_t)((address - begin) / object_size);
                if (!bitmap_test(page, index) || page->allocated == 0U) {
                    arch_irq_restore(irq_state);
                    return true;
                }
                bitmap_clear(page, index);
                *(void**)pointer = page->free_head;
                page->free_head  = pointer;
                --page->allocated;
                --slab_info.allocated_objects;
                if (valid != NULL)
                    *valid = true;
                if (page->allocated == 0U)
                    slab_page_remove(page);
                arch_irq_restore(irq_state);
                return true;
            }
            page = page->next;
        }
    }
    arch_irq_restore(irq_state);
    return false;
}

bool
slab_validate(void)
{
    if (!slab_ready)
        return false;
    size_t pages     = 0U;
    size_t allocated = 0U;
    size_t capacity  = 0U;
    for (size_t class_index = 0; class_index < SLAB_CLASS_COUNT;
         ++class_index) {
        size_t class_page_count = 0U;
        for (SlabPage* page = class_pages[class_index]; page != NULL;
             page           = page->next) {
            if (++class_page_count > slab_info.pages ||
                page->magic != SLAB_MAGIC || page->class_index != class_index ||
                memory_phys_to_virt(page->physical_address,
                                    (size_t)PAGE_SIZE) != page ||
                page->capacity != slab_capacity(class_index) ||
                page->allocated == 0U || page->allocated > page->capacity ||
                ((usize)page & ((usize)PAGE_SIZE - 1U)) != 0U)
                return false;

            size_t bitmap_allocated = 0U;
            for (size_t i = 0; i < page->capacity; ++i)
                if (bitmap_test(page, i))
                    ++bitmap_allocated;
            if (bitmap_allocated != page->allocated)
                return false;

            size_t free_count = 0U;
            void*  node       = page->free_head;
            while (node != NULL) {
                if (++free_count > page->capacity)
                    return false;
                const usize address = (usize)node;
                const usize begin   = slab_object_begin(page);
                const usize end =
                    begin + (usize)page->capacity * class_sizes[class_index];
                if (address < begin || address >= end ||
                    ((address - begin) % class_sizes[class_index]) != 0U)
                    return false;
                const size_t index =
                    (size_t)((address - begin) / class_sizes[class_index]);
                if (bitmap_test(page, index))
                    return false;
                node = *(void**)node;
            }
            if (free_count + page->allocated != page->capacity)
                return false;
            if (pages == SIZE_MAX || allocated > SIZE_MAX - page->allocated ||
                capacity > SIZE_MAX - page->capacity)
                return false;
            ++pages;
            allocated += page->allocated;
            capacity  += page->capacity;
        }
    }
    return pages == slab_info.pages && pages == slab_info.slabs &&
           allocated == slab_info.allocated_objects &&
           capacity == slab_info.capacity_objects;
}

bool
slab_get_info(SlabInfo* out)
{
    if (!slab_ready || out == NULL)
        return false;
    usize irq_state;
    irq_state = arch_irq_save();
    *out      = slab_info;
    arch_irq_restore(irq_state);
    return true;
}

bool
slab_selftest(void)
{
    void* objects[SLAB_CLASS_COUNT] = { 0 };
    void* duplicate_probe           = NULL;
    int   foreign                   = 0;
    if (!slab_ready || !slab_validate())
        return false;
    for (size_t i = 0; i < SLAB_CLASS_COUNT; ++i) {
        objects[i] = slab_alloc(class_sizes[i]);
        if (objects[i] == NULL ||
            ((usize)objects[i] & (SLAB_ALIGNMENT - 1U)) != 0U)
            goto fail;
        for (size_t j = 0; j < class_sizes[i]; ++j)
            ((u8*)objects[i])[j] = (u8)(i + j);
    }
    duplicate_probe = slab_alloc(class_sizes[2]);
    if (duplicate_probe == NULL || !slab_validate())
        goto fail;
    bool valid = false;
    if (slab_release_if_owned(&foreign, &valid) || valid)
        goto fail;
    if (!slab_release_if_owned((u8*)objects[2] + 1U, &valid) || valid)
        goto fail;
    void* freed_probe = objects[2];
    if (!slab_release_if_owned(freed_probe, &valid) || !valid)
        goto fail;
    objects[2] = NULL;
    if (!slab_release_if_owned(freed_probe, &valid) || valid)
        goto fail;
    if (!slab_release_if_owned(duplicate_probe, &valid) || !valid)
        goto fail;
    duplicate_probe = NULL;
    for (size_t i = 0; i < SLAB_CLASS_COUNT; ++i) {
        if (i == 2U)
            continue;
        if (!slab_release_if_owned(objects[i], &valid) || !valid)
            goto fail;
        objects[i] = NULL;
        if (!slab_validate())
            goto fail;
    }
    return slab_validate();

fail:
    if (duplicate_probe != NULL) {
        bool cleanup_valid = false;
        (void)slab_release_if_owned(duplicate_probe, &cleanup_valid);
    }
    for (size_t i = 0; i < SLAB_CLASS_COUNT; ++i) {
        if (objects[i] != NULL) {
            bool cleanup_valid = false;
            (void)slab_release_if_owned(objects[i], &cleanup_valid);
        }
    }
    return false;
}
