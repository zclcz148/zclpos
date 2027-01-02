#include <inttypes.h>
#include <stdio.h>

#include "vm_layout.h"

static bool expect(bool condition, const char* name)
{
        if (!condition) {
                fprintf(stderr, "HOST VM LAYOUT TEST: FAIL %s\n", name);
                return false;
        }
        return true;
}

int main(void)
{
        if (!expect(vm_layout_validate(), "fixed-layout-validation") ||
            !expect(vm_layout_is_canonical(UINT64_C(0x0000000000000000)),
                    "canonical-low-zero") ||
            !expect(vm_layout_is_canonical(VM_LAYOUT_USER_MAX - 1U),
                    "canonical-low-top") ||
            !expect(vm_layout_is_canonical(VM_LAYOUT_KERNEL_BASE),
                    "canonical-high-base") ||
            !expect(vm_layout_is_canonical(UINT64_MAX), "canonical-high-max") ||
            !expect(!vm_layout_is_canonical(UINT64_C(0x0000004000000000)),
                    "reject-noncanonical-low") ||
            !expect(!vm_layout_is_canonical(UINT64_C(0xffffff8000000000)),
                    "reject-noncanonical-gap") ||
            !expect(vm_layout_range_is_valid(VM_LAYOUT_USER_MIN,
                                             VM_LAYOUT_USER_MAX),
                    "user-range") ||
            !expect(!vm_layout_range_is_valid(VM_LAYOUT_USER_MAX,
                                              VM_LAYOUT_USER_MIN),
                    "reject-reversed-range") ||
            !expect(VM_LAYOUT_IS_PAGE_ALIGNED(VM_LAYOUT_MMIO_BASE),
                    "page-alignment")) {
                return 1;
        }

        puts("HOST VM LAYOUT TEST: PASS canonical=PASS page-alignment=PASS "
             "non-overlap=PASS user-kernel-directmap-mmio=PASS");
        return 0;
}
