#ifndef ZCLPOS_TYPES_H
#define ZCLPOS_TYPES_H

#include <stdint.h>

typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;

typedef int8_t  i8;
typedef int16_t i16;
typedef int32_t i32;
typedef int64_t i64;

typedef intptr_t  isize;
typedef uintptr_t usize;

#define i8_c(n)  INT8_C(n)
#define i16_c(n) INT16_C(n)
#define i32_c(n) INT32_C(n)
#define i64_c(n) INT64_C(n)

#define u8_c(n)  UINT8_C(n)
#define u16_c(n) UINT16_C(n)
#define u32_c(n) UINT32_C(n)
#define u64_c(n) UINT64_C(n)

#define imax_c(n) INTMAX_C(n)
#define umax_c(n) UINTMAX_C(n)

#endif
