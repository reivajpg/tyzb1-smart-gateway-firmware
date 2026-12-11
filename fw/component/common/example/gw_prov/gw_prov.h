#ifndef GW_PROV_H
#define GW_PROV_H

/*
 * TYZB1 Wi-Fi provisioning manager (SDK glue, KM4 only).
 *
 * One manager task owns every Wi-Fi state change: STA joins, the concurrent
 * setup AP, scans and credential writes. The pure decision logic lives in
 * gw_prov_fsm.c; this module executes its actions with the Realtek SDK.
 */

#include <stddef.h>
#include <stdint.h>

/* From pre_example_entry(), after example_wlan_fast_connect(): replaces the SDK
 * fast-connect hooks so the stale stock bytes at FAST_RECONNECT_DATA (0x105000)
 * are never read or written. */
void gw_prov_install_hooks(void);
/* p_wlan_init_done_callback: called by the WLAN driver from wifi_on(). */
int gw_prov_init_done(void);
/* From example_entry(), before the Zigbee bridge. Creates tasks, queue, timer. */
void gw_prov_start(void);

/* STA IPv4 address in network byte order, 0 while not joined with a DHCP lease. */
uint32_t gw_prov_sta_ip(void);
int gw_prov_ap_active(void);

/* Internal: event post used by the LED/button timer and Wi-Fi event handlers.
 * Never blocks; returns 0 if queued. */
int gw_prov_post(uint8_t event, uint32_t arg);

/* Wi-Fi hardware test hooks of the STA listener (tyzb1-v1.0, no auth,
 * fw/README.md section 9). Each runs in the manager task through the FSM
 * (GWE_TEST_*) and waits up to GW_PROV_TEST_WAIT_MS for its verdict; reply
 * gets one line of plain text. Returns 0 done/accepted, 1 refused in this
 * state, -1 failed or no verdict. Caller: one request at a time. */
enum gw_prov_test { GW_PROV_TEST_AP_OPEN, GW_PROV_TEST_AP_CLOSE, GW_PROV_TEST_DROP };
int gw_prov_test(enum gw_prov_test test, char *reply, size_t cap);
/* GET /wifi body (gw_prov_wifi_format); returns the length or -1. */
int gw_prov_wifi_text(char *out, size_t cap);

#endif
