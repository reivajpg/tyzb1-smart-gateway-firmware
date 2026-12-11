#include "gw_prov_dns.h"

#include <string.h>

#define DNS_HEADER_SIZE 12u
#define DNS_QUESTION_TAIL 4u
#define DNS_NAME_MAX 255u
#define DNS_OPT_FIXED 11u   /* root name, TYPE, CLASS, TTL, RDLENGTH */
#define DNS_TYPE_OPT 41u

/*
 * Captive DNS: answer one well-formed query (QR=0, OPCODE=0, QDCOUNT=1,
 * ANCOUNT=NSCOUNT=0, uncompressed QNAME <= 255 bytes). ARCOUNT may be 1 only
 * for a single EDNS(0) OPT record (Android and iOS stubs send one); it is
 * accepted and dropped, so the reply has ARCOUNT=0 (no EDNS in the answer).
 * A/IN gets the AP address with TTL 10, any other type NOERROR/NODATA.
 */
size_t gw_dns_build_reply(const uint8_t *q, size_t qlen, uint8_t *out, size_t cap,
                          uint32_t ip_be)
{
    static const uint8_t answer_head[] = {
        0xc0, 0x0c, 0, 1, 0, 1, 0, 0, 0, 10, 0, 4
    };
    size_t pos = DNS_HEADER_SIZE;
    size_t question_end, answer_len;
    int is_a;

    if (!q || !out || qlen < DNS_HEADER_SIZE + 1 + DNS_QUESTION_TAIL ||
        (q[2] & 0xf8u) || q[4] != 0 || q[5] != 1 ||
        q[6] || q[7] || q[8] || q[9] || q[10] || q[11] > 1)
        return 0;

    for (;;) {
        size_t label;

        if (pos >= qlen || pos - DNS_HEADER_SIZE >= DNS_NAME_MAX)
            return 0;
        label = q[pos++];
        if (!label)
            break;
        if (label > 63 || label > qlen - pos)
            return 0;
        pos += label;
    }

    if (qlen - pos < DNS_QUESTION_TAIL)
        return 0;
    question_end = pos + DNS_QUESTION_TAIL;
    if (q[11]) {
        const uint8_t *opt = q + question_end;
        size_t rest = qlen - question_end;

        if (rest < DNS_OPT_FIXED || opt[0] != 0 || opt[1] != 0 || opt[2] != DNS_TYPE_OPT ||
            rest - DNS_OPT_FIXED != (((size_t)opt[9] << 8) | opt[10]))
            return 0;
    } else if (qlen != question_end) {
        return 0;
    }

    is_a = q[pos] == 0 && q[pos + 1] == 1 && q[pos + 2] == 0 && q[pos + 3] == 1;
    answer_len = is_a ? sizeof(answer_head) + sizeof(ip_be) : 0;
    if (cap < question_end || cap - question_end < answer_len)
        return 0;

    memmove(out, q, question_end);
    out[2] = 0x81;
    out[3] = 0x80;
    out[7] = (uint8_t)is_a;
    out[11] = 0;
    if (is_a) {
        memcpy(out + question_end, answer_head, sizeof(answer_head));
        memcpy(out + question_end + sizeof(answer_head), &ip_be, sizeof(ip_be));
    }
    return question_end + answer_len;
}

#ifdef GW_PROV_LWIP
/* The SDK adapter supplies the TCPIP-thread UDP callback and PCB lifecycle. */
#endif
