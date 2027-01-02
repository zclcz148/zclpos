#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "arch/irq.h"
#include "sbi.h"

int main(void)
{
        const ArchIrqState state = arch_irq_save();
        arch_irq_restore(state);

        const SbiRet call = sbi_ecall(SBI_EXT_BASE, SBI_BASE_GET_SPEC_VERSION,
                                      0, 0, 0, 0, 0, 0);
        assert(call.error == SBI_ERR_NOT_SUPPORTED);

        const SbiRet version = sbi_get_spec_version();
        assert(version.error == SBI_ERR_NOT_SUPPORTED);
        assert(!sbi_is_extension_available(SBI_EXT_TIME));

        puts("HOST HAL TEST: PASS irq-save-restore=PASS sbi-host-stub=PASS");
        return 0;
}
