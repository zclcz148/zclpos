#ifndef ZCLPOS_SBI_H
#define ZCLPOS_SBI_H

#include <stdbool.h>
#include "types.h"

typedef struct {
    long error;
    long value;
} SbiRet;

enum {
    SBI_SUCCESS               = 0,
    SBI_ERR_FAILED            = -1,
    SBI_ERR_NOT_SUPPORTED     = -2,
    SBI_ERR_INVALID_PARAM     = -3,
    SBI_ERR_DENIED            = -4,
    SBI_ERR_INVALID_ADDRESS   = -5,
    SBI_ERR_ALREADY_AVAILABLE = -6,
    SBI_ERR_ALREADY_STARTED   = -7,
    SBI_ERR_ALREADY_STOPPED   = -8,
    SBI_ERR_NO_SHMEM          = -9,
};

#define SBI_EXT_BASE u64_c(0x10)
#define SBI_EXT_TIME u64_c(0x54494d45)
#define SBI_EXT_HSM  u64_c(0x48534d)
#define SBI_EXT_SRST u64_c(0x53525354)

#define SBI_BASE_GET_SPEC_VERSION u64_c(0)
#define SBI_BASE_PROBE_EXTENSION  u64_c(3)
#define SBI_TIME_SET_TIMER        u64_c(0)

/* Call only from S-mode (or U-mode when explicitly permitted by the SEE). */
SbiRet sbi_ecall(u64 extension_id,
                 u64 function_id,
                 u64 arg0,
                 u64 arg1,
                 u64 arg2,
                 u64 arg3,
                 u64 arg4,
                 u64 arg5);
SbiRet sbi_get_spec_version(void);

SbiRet sbi_probe_extension(u64 extension_id);

SbiRet sbi_set_timer(u64 absolute_time);

bool sbi_is_extension_available(u64 extension_id);

#endif
