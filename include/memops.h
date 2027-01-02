#ifndef ZCLPOS_MEMOPS_H
#define ZCLPOS_MEMOPS_H

#include <stddef.h>

void* memset(void* destination, int byte, size_t count);

void* memcpy(void* destination, const void* source, size_t count);

#endif
