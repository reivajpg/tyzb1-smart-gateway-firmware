#include "gw_secure.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static unsigned checks;
#define CHECK(x) do { assert(x); ++checks; } while (0)

/* Not inlined so the buffer is observable after the wipe, also at -O2. */
static void (*volatile wipe)(void *, size_t) = gw_secure_zero;

static void zero_exact_ranges(void)
{
    unsigned char buf[96];
    size_t start, n, i;

    for (start = 0; start < 8; ++start) {
        for (n = 0; n <= 80; ++n) {
            memset(buf, 0xa5, sizeof(buf));
            gw_secure_zero(buf + start, n);
            for (i = 0; i < sizeof(buf); ++i)
                CHECK(buf[i] == (i >= start && i < start + n ? 0 : 0xa5));
        }
    }
    gw_secure_zero(NULL, 0);   /* n == 0 never touches the pointer */
    CHECK(1);
}

/* A stack secret is gone after the wipe, observed through volatile reads. */
static void stack_secret(void)
{
    char secret[65];
    volatile const char *view = secret;
    size_t i;

    memset(secret, 'S', sizeof(secret));
    wipe(secret, sizeof(secret));
    for (i = 0; i < sizeof(secret); ++i)
        CHECK(view[i] == 0);
}

int main(void)
{
    zero_exact_ranges();
    stack_secret();
    printf("secure: 2 groups, %u checks\n", checks);
    return 0;
}
