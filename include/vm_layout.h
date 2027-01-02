#ifndef ZCLPOS_VM_LAYOUT_H
#define ZCLPOS_VM_LAYOUT_H

#include <stdbool.h>
#include <stdint.h>

/* Sv39 uses 39-bit virtual addresses sign-extended to XLEN=64. */
#define VM_LAYOUT_VA_BITS   39U
#define VM_LAYOUT_PAGE_SIZE UINT64_C(4096)
#define VM_LAYOUT_PAGE_MASK (VM_LAYOUT_PAGE_SIZE - UINT64_C(1))

/* Low canonical half: reserved null page followed by the user address space. */
#define VM_LAYOUT_USER_MIN UINT64_C(0x0000000000010000)
#define VM_LAYOUT_USER_MAX UINT64_C(0x0000004000000000) /* exclusive */

/* High canonical half. These are reservations, not active mappings yet. */
#define VM_LAYOUT_KERNEL_BASE      UINT64_C(0xffffffc000000000)
#define VM_LAYOUT_KERNEL_LIMIT     UINT64_C(0xffffffc040000000)
#define VM_LAYOUT_DIRECT_MAP_BASE  UINT64_C(0xffffffd000000000)
#define VM_LAYOUT_DIRECT_MAP_LIMIT UINT64_C(0xffffffd040000000)
#define VM_LAYOUT_MMIO_BASE        UINT64_C(0xffffffE000000000)
#define VM_LAYOUT_MMIO_LIMIT       UINT64_C(0xffffffE040000000)

#define VM_LAYOUT_KERNEL_WINDOW_SIZE \
        (VM_LAYOUT_KERNEL_LIMIT - VM_LAYOUT_KERNEL_BASE)
#define VM_LAYOUT_DIRECT_MAP_SIZE \
        (VM_LAYOUT_DIRECT_MAP_LIMIT - VM_LAYOUT_DIRECT_MAP_BASE)
#define VM_LAYOUT_MMIO_WINDOW_SIZE (VM_LAYOUT_MMIO_LIMIT - VM_LAYOUT_MMIO_BASE)

#define VM_LAYOUT_IS_PAGE_ALIGNED(value) \
        ((((uint64_t)(value)) & VM_LAYOUT_PAGE_MASK) == UINT64_C(0))

static inline bool vm_layout_is_canonical(uint64_t address)
{
        const uint64_t sign = (address >> 38U) & UINT64_C(1);
        const uint64_t upper = address >> VM_LAYOUT_VA_BITS;
        return sign == 0U ? upper == 0U : upper == UINT64_C(0x1ffffff);
}

static inline bool vm_layout_range_is_valid(uint64_t begin, uint64_t end)
{
        return begin < end && vm_layout_is_canonical(begin) &&
               vm_layout_is_canonical(end - UINT64_C(1));
}

/* Validate the fixed reservations without depending on linker/runtime state. */
static inline bool vm_layout_validate(void)
{
        if (!vm_layout_range_is_valid(VM_LAYOUT_USER_MIN, VM_LAYOUT_USER_MAX) ||
            !vm_layout_range_is_valid(VM_LAYOUT_KERNEL_BASE,
                                      VM_LAYOUT_KERNEL_LIMIT) ||
            !vm_layout_range_is_valid(VM_LAYOUT_DIRECT_MAP_BASE,
                                      VM_LAYOUT_DIRECT_MAP_LIMIT) ||
            !vm_layout_range_is_valid(VM_LAYOUT_MMIO_BASE,
                                      VM_LAYOUT_MMIO_LIMIT)) {
                return false;
        }

        if (!VM_LAYOUT_IS_PAGE_ALIGNED(VM_LAYOUT_USER_MIN) ||
            !VM_LAYOUT_IS_PAGE_ALIGNED(VM_LAYOUT_USER_MAX) ||
            !VM_LAYOUT_IS_PAGE_ALIGNED(VM_LAYOUT_KERNEL_BASE) ||
            !VM_LAYOUT_IS_PAGE_ALIGNED(VM_LAYOUT_KERNEL_LIMIT) ||
            !VM_LAYOUT_IS_PAGE_ALIGNED(VM_LAYOUT_DIRECT_MAP_BASE) ||
            !VM_LAYOUT_IS_PAGE_ALIGNED(VM_LAYOUT_DIRECT_MAP_LIMIT) ||
            !VM_LAYOUT_IS_PAGE_ALIGNED(VM_LAYOUT_MMIO_BASE) ||
            !VM_LAYOUT_IS_PAGE_ALIGNED(VM_LAYOUT_MMIO_LIMIT)) {
                return false;
        }

        return VM_LAYOUT_USER_MAX <= VM_LAYOUT_KERNEL_BASE &&
               VM_LAYOUT_KERNEL_LIMIT <= VM_LAYOUT_DIRECT_MAP_BASE &&
               VM_LAYOUT_DIRECT_MAP_LIMIT <= VM_LAYOUT_MMIO_BASE &&
               VM_LAYOUT_KERNEL_WINDOW_SIZE == UINT64_C(0x40000000) &&
               VM_LAYOUT_DIRECT_MAP_SIZE == UINT64_C(0x40000000) &&
               VM_LAYOUT_MMIO_WINDOW_SIZE == UINT64_C(0x40000000);
}

#endif
