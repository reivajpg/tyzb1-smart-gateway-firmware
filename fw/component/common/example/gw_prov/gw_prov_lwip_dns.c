/*
 * Captive DNS for the setup AP: a raw lwIP UDP PCB bound to <AP IP>:53.
 * The receive callback runs in the TCPIP thread (no task, no socket) and
 * answers with gw_dns_build_reply() (gw_prov_dns.c). The PCB is created and
 * removed inside the TCPIP thread (LWIP_TCPIP_CORE_LOCKING is 0 in lwipopts.h).
 */
#define GW_PROV_LWIP 1

#include <FreeRTOS.h>
#include <semphr.h>
#include <string.h>

#include <lwip/ip_addr.h>
#include <lwip/pbuf.h>
#include <lwip/tcpip.h>
#include <lwip/udp.h>

#include "gw_prov_dns.h"
#include "gw_prov_sdk.h"

#define GW_DNS_PORT 53
#define GW_DNS_MAX_QUERY 300u
#define GW_DNS_MAX_REPLY 320u
#define GW_DNS_OP_TIMEOUT_MS 2000u

struct dns_op {
    uint32_t ip_be;
    int start;
    int result;
};

static struct udp_pcb *s_pcb;
static uint32_t s_ip_be;
static SemaphoreHandle_t s_done;
static uint8_t s_query[GW_DNS_MAX_QUERY];
static uint8_t s_reply[GW_DNS_MAX_REPLY];

static void dns_recv(void *arg, struct udp_pcb *pcb, struct pbuf *p,
                     const ip_addr_t *addr, u16_t port)
{
    size_t n, m;
    struct pbuf *out;

    (void)arg;
    if (!p)
        return;
    /* Static buffers are safe: this callback only runs in the TCPIP thread. */
    n = p->tot_len;
    if (n > 0 && n <= sizeof(s_query) &&
        pbuf_copy_partial(p, s_query, (u16_t)n, 0) == n) {
        m = gw_dns_build_reply(s_query, n, s_reply, sizeof(s_reply), s_ip_be);
        out = m ? pbuf_alloc(PBUF_TRANSPORT, (u16_t)m, PBUF_RAM) : NULL;
        if (out) {
            if (pbuf_take(out, s_reply, (u16_t)m) == ERR_OK)
                udp_sendto(pcb, out, addr, port);
            pbuf_free(out);
        }
    }
    pbuf_free(p);
}

static void dns_op_in_tcpip(void *ctx)
{
    struct dns_op *op = ctx;

    op->result = -1;
    if (s_pcb) {
        udp_remove(s_pcb);
        s_pcb = NULL;
    }
    if (op->start) {
        ip_addr_t local;

        ip_addr_set_ip4_u32(&local, op->ip_be);
        s_ip_be = op->ip_be;
        s_pcb = udp_new();
        if (s_pcb && udp_bind(s_pcb, &local, GW_DNS_PORT) == ERR_OK) {
            udp_recv(s_pcb, dns_recv, NULL);
            op->result = 0;
        } else if (s_pcb) {
            udp_remove(s_pcb);
            s_pcb = NULL;
        }
    } else {
        op->result = 0;
    }
    xSemaphoreGive(s_done);
}

static int dns_op(int start, uint32_t ip_be)
{
    static struct dns_op op;

    if (!s_done) {
        s_done = xSemaphoreCreateBinary();
        if (!s_done)
            return -1;
    }
    (void)xSemaphoreTake(s_done, 0);
    op.ip_be = ip_be;
    op.start = start;
    op.result = -1;
    if (tcpip_callback_with_block(dns_op_in_tcpip, &op, 1) != ERR_OK)
        return -1;
    /* op is static: a late TCPIP callback after a timeout still writes valid memory. */
    if (xSemaphoreTake(s_done, pdMS_TO_TICKS(GW_DNS_OP_TIMEOUT_MS)) != pdTRUE)
        return -1;
    return op.result;
}

int gw_dns_start(uint32_t ap_ip_be)
{
    return ap_ip_be ? dns_op(1, ap_ip_be) : -1;
}

void gw_dns_stop(void)
{
    (void)dns_op(0, 0);
}
