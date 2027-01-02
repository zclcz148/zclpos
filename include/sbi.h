#ifndef ZCLPOS_SBI_H
#define ZCLPOS_SBI_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    long error;
    long value;
} SbiRet;

enum {
    SBI_SUCCESS = 0,
    SBI_ERR_FAILED = -1,
    SBI_ERR_NOT_SUPPORTED = -2,
    SBI_ERR_INVALID_PARAM = -3,
    SBI_ERR_DENIED = -4,
    SBI_ERR_INVALID_ADDRESS = -5,
    SBI_ERR_ALREADY_AVAILABLE = -6,
    SBI_ERR_ALREADY_STARTED = -7,
    SBI_ERR_ALREADY_STOPPED = -8,
    SBI_ERR_NO_SHMEM = -9,
};

#define SBI_EXT_BASE UINT64_C(0x10)
#define SBI_EXT_TIME UINT64_C(0x54494d45)
#define SBI_EXT_HSM  UINT64_C(0x48534d)
#define SBI_EXT_SRST UINT64_C(0x53525354)

#define SBI_BASE_GET_SPEC_VERSION UINT64_C(0)
#define SBI_BASE_PROBE_EXTENSION  UINT64_C(3)
#define SBI_TIME_SET_TIMER        UINT64_C(0)

/* Call only from S-mode (or U-mode when explicitly permitted by the SEE). */
SbiRet sbi_ecall(uint64_t extension_id,
                 uint64_t function_id,
                 uint64_t arg0,
                 uint64_t arg1,
                 uint64_t arg2,
                 uint64_t arg3,
                 uint64_t arg4,
                 uint64_t arg5);
SbiRet sbi_get_spec_version(void);
SbiRet sbi_probe_extension(uint64_t extension_id);
SbiRet sbi_set_timer(uint64_t absolute_time);

bool sbi_is_extension_available(uint64_t extension_id);

#endif
