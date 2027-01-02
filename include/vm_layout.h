#ifndef ZCLPOS_VM_LAYOUT_H
#define ZCLPOS_VM_LAYOUT_H

#include <stdbool.h>
#include "types.h"

/* Sv39 uses 39-bit virtual addresses sign-extended to XLEN=64. */
#define VM_LAYOUT_VA_BITS   39U
#define VM_LAYOUT_PAGE_SIZE u64_c(4096)
#define VM_LAYOUT_PAGE_MASK (VM_LAYOUT_PAGE_SIZE - u64_c(1))

/* Low canonical half: reserved null page followed by the user address space. */
#define VM_LAYOUT_USER_MIN u64_c(0x0000000000010000)
#define VM_LAYOUT_USER_MAX u64_c(0x0000004000000000) /* exclusive */

/* High canonical half. These are reservations, not active mappings yet. */
#define VM_LAYOUT_KERNEL_BASE      u64_c(0xffffffc000000000)
#define VM_LAYOUT_KERNEL_LIMIT     u64_c(0xffffffc040000000)
#define VM_LAYOUT_DIRECT_MAP_BASE  u64_c(0xffffffd000000000)
#define VM_LAYOUT_DIRECT_MAP_LIMIT u64_c(0xffffffd040000000)
#define VM_LAYOUT_MMIO_BASE        u64_c(0xffffffE000000000)
#define VM_LAYOUT_MMIO_LIMIT       u64_c(0xffffffE040000000)

#define VM_LAYOUT_KERNEL_WINDOW_SIZE \
    (VM_LAYOUT_KERNEL_LIMIT - VM_LAYOUT_KERNEL_BASE)
#define VM_LAYOUT_DIRECT_MAP_SIZE \
    (VM_LAYOUT_DIRECT_MAP_LIMIT - VM_LAYOUT_DIRECT_MAP_BASE)
#define VM_LAYOUT_MMIO_WINDOW_SIZE (VM_LAYOUT_MMIO_LIMIT - VM_LAYOUT_MMIO_BASE)

#define VM_LAYOUT_IS_PAGE_ALIGNED(value) \
    ((((u64)(value)) & VM_LAYOUT_PAGE_MASK) == u64_c(0))

static inline bool
vm_layout_is_canonical(u64 address)
{
    const u64 sign  = (address >> 38U) & u64_c(1);
    const u64 upper = address >> VM_LAYOUT_VA_BITS;
    return sign == 0U ? upper == 0U : upper == u64_c(0x1ffffff);
}

static inline bool
vm_layout_range_is_valid(u64 begin, u64 end)
{
    return begin < end && vm_layout_is_canonical(begin) &&
           vm_layout_is_canonical(end - u64_c(1));
}

/* Validate the fixed reservations without depending on linker/runtime state. */
static inline bool
vm_layout_validate(void)
{
    if (!vm_layout_range_is_valid(VM_LAYOUT_USER_MIN, VM_LAYOUT_USER_MAX) ||
        !vm_layout_range_is_valid(VM_LAYOUT_KERNEL_BASE,
                                  VM_LAYOUT_KERNEL_LIMIT) ||
        !vm_layout_range_is_valid(VM_LAYOUT_DIRECT_MAP_BASE,
                                  VM_LAYOUT_DIRECT_MAP_LIMIT) ||
        !vm_layout_range_is_valid(VM_LAYOUT_MMIO_BASE, VM_LAYOUT_MMIO_LIMIT)) {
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
           VM_LAYOUT_KERNEL_WINDOW_SIZE == u64_c(0x40000000) &&
           VM_LAYOUT_DIRECT_MAP_SIZE == u64_c(0x40000000) &&
           VM_LAYOUT_MMIO_WINDOW_SIZE == u64_c(0x40000000);
}

#endif
