#include "memops.h"

/* Minimal byte-wise memory primitives for freestanding M- and S-mode images. */
void* memset(void* destination, int byte, size_t count)
{
        volatile unsigned char* out = destination;
        for (size_t i = 0; i < count; ++i)
                out[i] = (unsigned char)byte;
        return destination;
}

void* memcpy(void* destination, const void* source, size_t count)
{
        volatile unsigned char* out = destination;
        const volatile unsigned char* in = source;
        for (size_t i = 0; i < count; ++i)
                out[i] = in[i];
        return destination;
}
