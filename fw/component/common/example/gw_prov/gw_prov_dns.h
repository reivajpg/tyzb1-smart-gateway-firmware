#ifndef GW_PROV_DNS_H
#define GW_PROV_DNS_H

#include <stddef.h>
#include <stdint.h>

/* ip_be is an IPv4 address in network byte order, as stored by lwIP. */
size_t gw_dns_build_reply(const uint8_t *q, size_t qlen, uint8_t *out, size_t cap,
                          uint32_t ip_be);

#ifdef GW_PROV_LWIP
int gw_dns_start(uint32_t ap_ip_be);
void gw_dns_stop(void);
#endif

#endif
