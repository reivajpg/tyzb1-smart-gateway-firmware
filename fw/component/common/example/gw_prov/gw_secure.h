#ifndef GW_SECURE_H
#define GW_SECURE_H

#include <stddef.h>

static inline void gw_secure_zero(void *p, size_t n)
{
    volatile unsigned char *bytes = p;

    while (n > 0) {
        *bytes++ = 0;
        --n;
    }
}

#endif
