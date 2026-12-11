#include "gw_prov_dns.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static const uint8_t query[] = {
    0x54, 0x32, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0,
    5, 'g', 'w', 'a', 'p', 'p', 4, 't', 'e', 's', 't', 0,
    0, 1, 0, 1
};
static const uint8_t octets[] = { 192, 168, 43, 1 };
static const uint8_t answer[] = {
    0xc0, 0x0c, 0, 1, 0, 1, 0, 0, 0, 10, 0, 4, 192, 168, 43, 1
};

static uint32_t ip(void)
{
    uint32_t value;

    memcpy(&value, octets, sizeof(value));
    return value;
}

static void packets(void)
{
    const uint8_t no_answer_types[] = { 16, 28, 65 };
    uint8_t request[sizeof(query)], reply[sizeof(query) + sizeof(answer)];
    size_t i;

    memcpy(request, query, sizeof(query));
    assert(gw_dns_build_reply(request, sizeof(request), reply, sizeof(reply), ip()) == sizeof(reply));
    assert(reply[0] == 0x54 && reply[1] == 0x32);
    assert(reply[2] == 0x81 && reply[3] == 0x80 && reply[7] == 1);
    assert(memcmp(reply + 12, query + 12, sizeof(query) - 12) == 0);
    assert(memcmp(reply + sizeof(query), answer, sizeof(answer)) == 0);
    assert(gw_dns_build_reply(request, sizeof(request), reply, sizeof(reply) - 1, ip()) == 0);
    assert(gw_dns_build_reply(request, sizeof(request), reply, sizeof(query) - 1, ip()) == 0);
    for (i = 0; i < sizeof(no_answer_types); ++i) {
        request[sizeof(request) - 3] = no_answer_types[i];
        assert(gw_dns_build_reply(request, sizeof(request), reply, sizeof(request), ip()) == sizeof(request));
        assert(reply[7] == 0 && reply[2] == 0x81 && reply[3] == 0x80);
    }
    memcpy(request, query, sizeof(query));
    request[sizeof(request) - 1] = 3;
    assert(gw_dns_build_reply(request, sizeof(request), reply, sizeof(reply), ip()) == sizeof(request));
    assert(reply[7] == 0);
    for (i = 0; i < sizeof(query); ++i)
        assert(gw_dns_build_reply(query, i, reply, sizeof(reply), ip()) == 0);
}

static void rejected(void)
{
    static const struct { size_t pos; uint8_t byte; } invalid[] = {
        { 2, 0x80 }, { 2, 0x09 }, { 4, 1 }, { 5, 0 }, { 5, 2 },
        { 6, 1 }, { 7, 1 }, { 8, 1 }, { 9, 1 }, { 10, 1 }, { 11, 1 },
        { 12, 0xc0 }, { 12, 64 }, { 12, 63 }
    };
    uint8_t request[sizeof(query) + 1], reply[320];
    size_t i;

    for (i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        memcpy(request, query, sizeof(query));
        request[invalid[i].pos] = invalid[i].byte;
        assert(gw_dns_build_reply(request, sizeof(query), reply, sizeof(reply), ip()) == 0);
    }
    memcpy(request, query, sizeof(query));
    request[sizeof(query)] = 1;
    assert(gw_dns_build_reply(request, sizeof(request), reply, sizeof(reply), ip()) == 0);
    assert(gw_dns_build_reply(NULL, 0, reply, sizeof(reply), ip()) == 0);
    assert(gw_dns_build_reply(query, sizeof(query), NULL, sizeof(reply), ip()) == 0);
}

static void name_limit(void)
{
    uint8_t request[272] = { 0 }, reply[320];
    size_t i, p = 12;

    request[5] = 1;
    for (i = 0; i < 4; ++i) {
        size_t label = i == 3 ? 61 : 63;

        request[p++] = (uint8_t)label;
        memset(request + p, 'a', label);
        p += label;
    }
    request[p + 2] = 1;
    request[p + 4] = 1;
    assert(p == 266);
    assert(gw_dns_build_reply(request, p + 5, reply, sizeof(reply), ip()) == p + 21);
    ++request[204];
    request[p] = 'a';
    request[p + 1] = 0;
    request[p + 3] = 1;
    request[p + 5] = 1;
    assert(gw_dns_build_reply(request, p + 6, reply, sizeof(reply), ip()) == 0);

    /* A single label: 63 bytes is legal, 64 is not (with all bytes present). */
    for (i = 63; i <= 64; ++i) {
        memset(request, 0, sizeof(request));
        request[5] = 1;
        request[12] = (uint8_t)i;
        memset(request + 13, 'b', i);
        p = 13 + i;
        request[p + 2] = 1;
        request[p + 4] = 1;
        assert(gw_dns_build_reply(request, p + 5, reply, sizeof(reply), ip()) ==
               (i == 63 ? p + 5 + 16 : 0));
    }
}

static uint32_t random_value(uint32_t *state)
{
    *state ^= *state << 13;
    *state ^= *state >> 17;
    *state ^= *state << 5;
    return *state;
}

static void fuzz(void)
{
    uint32_t seed = 0x631dc9a1u;
    uint8_t request[320], reply[320];
    unsigned i;
    size_t n, cap, j, result;

    for (i = 0; i < 4096; ++i) {
        n = random_value(&seed) % sizeof(request);
        cap = random_value(&seed) % sizeof(reply);
        for (j = 0; j < n; ++j)
            request[j] = (uint8_t)random_value(&seed);

        if (i % 3 == 0) {
            n = sizeof(query);
            memcpy(request, query, n);
            request[random_value(&seed) % n] ^= (uint8_t)random_value(&seed);
        }
        memset(reply, 0x5a, sizeof(reply));
        result = gw_dns_build_reply(request, n, reply, cap, ip());
        assert(result <= cap);
        for (j = result; j < sizeof(reply); ++j)
            assert(reply[j] == 0x5a);
        if (result)
            assert(result <= n + sizeof(answer) && reply[11] == 0 && reply[2] == 0x81);
    }
}

/* EDNS(0): Android/iOS stubs add one OPT record; it is accepted and dropped. */
static void edns(void)
{
    static const uint8_t opt[] = { 0, 0, 41, 0x10, 0, 0, 0, 0, 0, 0, 0 };
    static const uint8_t cookie[] = { 0, 10, 0, 8, 1, 2, 3, 4, 5, 6, 7, 8 };
    uint8_t request[sizeof(query) + sizeof(opt) + sizeof(cookie) + 1];
    uint8_t reply[sizeof(request) + sizeof(answer)];
    size_t n = sizeof(query) + sizeof(opt);

    memcpy(request, query, sizeof(query));
    request[11] = 1;
    memcpy(request + sizeof(query), opt, sizeof(opt));
    /* A with OPT: answer without OPT (ARCOUNT 0), same answer bytes. */
    assert(gw_dns_build_reply(request, n, reply, sizeof(reply), ip()) == sizeof(query) + sizeof(answer));
    assert(reply[7] == 1 && reply[11] == 0 && reply[2] == 0x81 && reply[3] == 0x80);
    assert(memcmp(reply + 12, query + 12, sizeof(query) - 12) == 0);
    assert(memcmp(reply + sizeof(query), answer, sizeof(answer)) == 0);
    assert(gw_dns_build_reply(request, n, reply, sizeof(query) + sizeof(answer), ip()) ==
           sizeof(query) + sizeof(answer));
    assert(gw_dns_build_reply(request, n, reply, sizeof(query) + sizeof(answer) - 1, ip()) == 0);
    /* OPT with an option payload (RDLENGTH 12). */
    request[sizeof(query) + 10] = sizeof(cookie);
    memcpy(request + n, cookie, sizeof(cookie));
    assert(gw_dns_build_reply(request, n + sizeof(cookie), reply, sizeof(reply), ip()) ==
           sizeof(query) + sizeof(answer));
    /* RDLENGTH must match the remaining bytes exactly. */
    assert(gw_dns_build_reply(request, n + sizeof(cookie) - 1, reply, sizeof(reply), ip()) == 0);
    request[n + sizeof(cookie)] = 0;
    assert(gw_dns_build_reply(request, n + sizeof(cookie) + 1, reply, sizeof(reply), ip()) == 0);
    request[sizeof(query) + 10] = 0;
    /* AAAA with OPT: NODATA, still no OPT in the reply. */
    request[sizeof(query) - 3] = 28;
    assert(gw_dns_build_reply(request, n, reply, sizeof(reply), ip()) == sizeof(query));
    assert(reply[7] == 0 && reply[11] == 0);
    request[sizeof(query) - 3] = 1;
    /* Not an OPT: wrong type, non-root owner, truncated, two additionals. */
    request[sizeof(query) + 2] = 1;
    assert(gw_dns_build_reply(request, n, reply, sizeof(reply), ip()) == 0);
    request[sizeof(query) + 2] = 41;
    request[sizeof(query) + 1] = 1;
    assert(gw_dns_build_reply(request, n, reply, sizeof(reply), ip()) == 0);
    request[sizeof(query) + 1] = 0;
    request[sizeof(query)] = 1;
    assert(gw_dns_build_reply(request, n, reply, sizeof(reply), ip()) == 0);
    request[sizeof(query)] = 0;
    assert(gw_dns_build_reply(request, n - 1, reply, sizeof(reply), ip()) == 0);
    assert(gw_dns_build_reply(request, sizeof(query), reply, sizeof(reply), ip()) == 0);
    request[11] = 2;
    assert(gw_dns_build_reply(request, n, reply, sizeof(reply), ip()) == 0);
    request[11] = 1;
    assert(gw_dns_build_reply(request, n, reply, sizeof(reply), ip()) == sizeof(query) + sizeof(answer));
    /* OPT bytes present but ARCOUNT 0: trailing garbage, refused. */
    request[11] = 0;
    assert(gw_dns_build_reply(request, n, reply, sizeof(reply), ip()) == 0);
}

int main(void)
{
    packets();
    edns();
    rejected();
    name_limit();
    fuzz();
    puts("dns: 5 groups (incl. EDNS0 OPT), 4096 deterministic fuzz packets");
    return 0;
}
