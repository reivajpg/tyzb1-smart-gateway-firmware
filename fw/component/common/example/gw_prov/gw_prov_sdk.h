#ifndef GW_PROV_SDK_H
#define GW_PROV_SDK_H

/*
 * Thin Realtek SDK adapter for the provisioning manager (gw_prov.c).
 * Every function runs in task context on KM4. Nothing here logs an SSID or
 * a password; logs carry lengths and numeric codes only.
 */

#include <stddef.h>
#include <stdint.h>

#include "gw_prov_http.h"
#include "gw_prov_record.h"

/* Join failure reasons (wifi_constants.h rtw_connect_error_flag_t numbering,
 * which is what gw_prov_http.c renders). */
#define GW_JOIN_ERR_NO_NETWORK 1u
#define GW_JOIN_ERR_CONNECT 2u
#define GW_JOIN_ERR_PASSWORD 3u
#define GW_JOIN_ERR_HANDSHAKE 4u
#define GW_JOIN_ERR_DHCP 5u
#define GW_JOIN_ERR_INTERNAL 6u
/* Not a join failure: shown as "Setup failed" by the page. */
#define GW_STORE_ERR_IO 7u
#define GW_STORE_ERR_CAPACITY 8u

uint32_t gw_now_ms(void);

/* Flash ops bound to the two record sectors only (gw_prov_flash_guard.h). */
extern const struct gw_prov_flash_ops gw_prov_flash_ops;
/* Number of refused flash requests since boot (should stay 0). */
uint32_t gw_prov_flash_refusals(void);

/* Wi-Fi. */
void gw_sdk_wifi_wait_up(void);
void gw_sdk_autoreconnect_off(void);
void gw_sdk_register_events(void);
/* ssid buffer: at least 33 bytes; returns length. */
size_t gw_sdk_ap_ssid(char *ssid);
int gw_sdk_ap_start(const char *ssid, size_t ssid_len);
void gw_sdk_ap_stop(void);
/* Blocking join + DHCP. Returns 0 and stores the IP, or a GW_JOIN_ERR_* code. */
uint32_t gw_sdk_join(const struct gw_prov_record *r, int use_hint, uint32_t *ip_be,
                     uint8_t *channel);
void gw_sdk_disconnect(void);
/* Current STA state for link supervision. */
int gw_sdk_sta_link_ok(void);
uint32_t gw_sdk_sta_netif_ip(void);
uint32_t gw_sdk_ap_ip(void);
/* Stations associated to the setup AP, or -1 (review S7). */
int gw_sdk_ap_station_count(void);
/* Logs the radio band capability once (chip, channel plan). */
void gw_sdk_log_radio_caps(void);
/* Radio channel of the STA interface (wifi_get_channel), 0 if unknown. */
int gw_sdk_sta_channel(void);
/* RSSI of the joined AP in dBm; 0 on success, -1 if unknown. */
int gw_sdk_sta_rssi(int *rssi);
/* Channel of the running setup AP (0 when down) and the error code of the
 * last gw_sdk_ap_start() (0 success, -6 STA on a DFS channel, ...). */
int gw_sdk_ap_channel(void);
int gw_sdk_ap_last_error(void);
/* STA receive watch (tyzb1-v1.0): frames received on the STA
 * interface so far (wraps), and one ARP request for the STA's default
 * gateway, queued to the lwIP thread (never blocks; skipped without a
 * gateway or while the previous request is still queued). */
uint32_t gw_sdk_sta_rx_frames(void);
void gw_sdk_sta_probe_gateway(void);
uint32_t gw_sdk_free_heap(void);
void gw_sdk_reboot(void);

/* Scan into a private staging list; gw_sdk_scan_poll() publishes it. */
int gw_sdk_scan_start(void);
/* Returns 1 when a finished scan has been copied into out (sorted by RSSI). */
int gw_sdk_scan_poll(struct gw_scan_entry *out, size_t cap, size_t *count);
int gw_sdk_scan_busy(void);

/* Captive DNS (gw_prov_lwip_dns.c, via gw_prov_dns.h with GW_PROV_LWIP). */
int gw_dns_start(uint32_t ap_ip_be);
void gw_dns_stop(void);

#endif
