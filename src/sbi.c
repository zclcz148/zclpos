#include "types.h"
#include "sbi.h"

SbiRet
sbi_ecall(u64 extension_id,
          u64 function_id,
          u64 arg0,
          u64 arg1,
          u64 arg2,
          u64 arg3,
          u64 arg4,
          u64 arg5)
{
#if defined(__riscv)
    register u64 a0 __asm__("a0") = arg0;
    register u64 a1 __asm__("a1") = arg1;
    register u64 a2 __asm__("a2") = arg2;
    register u64 a3 __asm__("a3") = arg3;
    register u64 a4 __asm__("a4") = arg4;
    register u64 a5 __asm__("a5") = arg5;
    register u64 a6 __asm__("a6") = function_id;
    register u64 a7 __asm__("a7") = extension_id;

    __asm__ volatile("ecall"
                     : "+r"(a0), "+r"(a1)
                     : "r"(a2), "r"(a3), "r"(a4), "r"(a5), "r"(a6), "r"(a7)
                     : "memory");
    return (SbiRet){ .error = (long)a0, .value = (long)a1 };
#else
    (void)extension_id;
    (void)function_id;
    (void)arg0;
    (void)arg1;
    (void)arg2;
    (void)arg3;
    (void)arg4;
    (void)arg5;
    return (SbiRet){ .error = SBI_ERR_NOT_SUPPORTED, .value = 0 };
#endif
}

SbiRet
sbi_get_spec_version(void)
{
    return sbi_ecall(SBI_EXT_BASE, SBI_BASE_GET_SPEC_VERSION, 0, 0, 0, 0, 0, 0);
}

SbiRet
sbi_probe_extension(u64 extension_id)
{
    return sbi_ecall(SBI_EXT_BASE,
                     SBI_BASE_PROBE_EXTENSION,
                     extension_id,
                     0,
                     0,
                     0,
                     0,
                     0);
}

SbiRet
sbi_set_timer(u64 absolute_time)
{
    return sbi_ecall(SBI_EXT_TIME,
                     SBI_TIME_SET_TIMER,
                     absolute_time,
                     0,
                     0,
                     0,
                     0,
                     0);
}

bool
sbi_is_extension_available(u64 extension_id)
{
    const SbiRet result = sbi_probe_extension(extension_id);
    return result.error == SBI_SUCCESS && result.value != 0;
}
