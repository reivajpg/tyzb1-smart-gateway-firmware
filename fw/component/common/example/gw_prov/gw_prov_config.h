#ifndef GW_PROV_CONFIG_H
#define GW_PROV_CONFIG_H

#ifndef BOOT_BUTTON_WINDOW_MS
#define BOOT_BUTTON_WINDOW_MS 5000u
#endif
#ifndef FORCE_AP_HOLD_MS
#define FORCE_AP_HOLD_MS 3000u
#endif
#ifndef BOOT_JOIN_ATTEMPTS
#define BOOT_JOIN_ATTEMPTS 3u
#endif
#ifndef BOOT_JOIN_GAP_MS
#define BOOT_JOIN_GAP_MS 3000u
#endif
#ifndef RETRY_BACKOFF_MS
#define RETRY_BACKOFF_MS 2000u, 5000u, 10000u, 20000u, 30000u, 60000u
#endif
#ifndef OFFLINE_AP_DELAY_MS
#define OFFLINE_AP_DELAY_MS 300000u
#endif
#ifndef FALLBACK_RETRY_MS
#define FALLBACK_RETRY_MS 60000u
#endif
#ifndef AP_CLIENT_QUIET_MS
#define AP_CLIENT_QUIET_MS 120000u
#endif
#ifndef AP_CLOSE_GRACE_MS
#define AP_CLOSE_GRACE_MS 30000u
#endif
#ifndef AP_IDLE_TIMEOUT_MS
#define AP_IDLE_TIMEOUT_MS 600000u
#endif
#ifndef EMERGENCY_OPEN_MS
#define EMERGENCY_OPEN_MS 180000u
#endif
#ifndef COMMIT_SHOW_MS
#define COMMIT_SHOW_MS 45000u
#endif
#ifndef SAVE_MIN_GAP_MS
#define SAVE_MIN_GAP_MS 10000u
#endif
#ifndef SAVE_LOCKOUT_FAILURES
#define SAVE_LOCKOUT_FAILURES 5u
#endif
#ifndef SAVE_LOCKOUT_MS
#define SAVE_LOCKOUT_MS 60000u
#endif
#ifndef AP_MIN_FREE_HEAP
#define AP_MIN_FREE_HEAP 40960u
#endif
/* no emergency open AP; the setup AP is always WPA2. */
#ifndef GW_PROV_EMERGENCY_ENABLED
#define GW_PROV_EMERGENCY_ENABLED 0
#endif
#ifndef GW_PROV_BOOT_EMERGENCY_HOLD_MS
#define GW_PROV_BOOT_EMERGENCY_HOLD_MS 10000u
#endif
#ifndef GW_PROV_FORGET_HOLD_MS
#define GW_PROV_FORGET_HOLD_MS 10000u
#endif
/* Button classes on release: short = setup AP, 4-6 s = OTA from GW_OTA_HOST
 * (only while the STA is connected and a host is configured), >= 10 s = forget
 * Wi-Fi. Other holds do nothing. */
#ifndef GW_PROV_SHORT_MIN_MS
#define GW_PROV_SHORT_MIN_MS 60u
#endif
#ifndef GW_PROV_SHORT_MAX_MS
#define GW_PROV_SHORT_MAX_MS 1200u
#endif
#ifndef GW_PROV_OTA_MIN_MS
#define GW_PROV_OTA_MIN_MS 4000u
#endif
#ifndef GW_PROV_OTA_MAX_MS
#define GW_PROV_OTA_MAX_MS 6000u
#endif
/* Unauthenticated LAN OTA (see documentation/decisions.md).
 * The button pulls http://GW_OTA_HOST:GW_OTA_PORT/GW_OTA_RESOURCE; the STA
 * listener on GW_OTA_LISTEN_PORT requires an explicit host query parameter. */
#ifndef GW_OTA_HOST
#define GW_OTA_HOST ""
#endif
#ifndef GW_OTA_PORT
#define GW_OTA_PORT 8000u
#endif
#ifndef GW_OTA_RESOURCE
#define GW_OTA_RESOURCE "OTA_All.bin"
#endif
#ifndef GW_OTA_LISTEN_PORT
#define GW_OTA_LISTEN_PORT 8080u
#endif
/* OTA download, tyzb1-v1.0 (fw/README.md section 5): the receive window
 * of the download connection, in TCP_MSS segments, is clamped from the
 * global TCP_WND (5 segments) to this many, so that one slow-draining
 * connection holds at most this many segments (3 PBUF_POOL buffers each)
 * of the 20-buffer pool. 3 is the smallest value that keeps the window
 * update threshold (TCP_WND / 4 = 1825 B) at most half the window. Flash
 * programs are split at GW_OTA_WRITE_PIECE-byte page boundaries, each with
 * its own flash lock (interrupts are off inside one). */
#ifndef GW_OTA_RCV_WND_SEGS
#define GW_OTA_RCV_WND_SEGS 3u
#endif
#ifndef GW_OTA_WRITE_PIECE
#define GW_OTA_WRITE_PIECE 256u
#endif
/* Wi-Fi test hooks (tyzb1-v1.0): the :8080 handler waits this long for
 * the manager's verdict; a drop test disconnects the STA this long after the
 * verdict, so that the HTTP reply leaves first. */
#ifndef GW_PROV_TEST_WAIT_MS
#define GW_PROV_TEST_WAIT_MS 8000u
#endif
#ifndef GW_PROV_TEST_DROP_DELAY_MS
#define GW_PROV_TEST_DROP_DELAY_MS 1000u
#endif
/* STA receive watch after a STA <-> STA+AP mode switch (tyzb1-v1.0,
 * gw_prov_fsm.h): one ARP probe of the gateway per period, a rejoin after
 * this many silent periods in a row, for this long after the switch. */
#ifndef GW_PROV_RXWATCH_PERIOD_MS
#define GW_PROV_RXWATCH_PERIOD_MS 1000u
#endif
#ifndef GW_PROV_RXWATCH_SILENT
#define GW_PROV_RXWATCH_SILENT 4u
#endif
#ifndef GW_PROV_RXWATCH_WINDOW_MS
#define GW_PROV_RXWATCH_WINDOW_MS 45000u
#endif
#ifndef GW_PROV_LED_FAIL_MS
#define GW_PROV_LED_FAIL_MS 750u
#endif
/* Board identity embedded in application images and diagnostics. */
#ifndef GW_BOARD_ID
#define GW_BOARD_ID "TYZB1"
#endif
#ifndef GW_PROV_HOSTNAME
#define GW_PROV_HOSTNAME "smart-gateway"
#endif
/* Setup AP SSID = prefix + last two MAC bytes as 4 upper-case hex digits. */
#ifndef GW_PROV_AP_SSID_PREFIX
#define GW_PROV_AP_SSID_PREFIX "SmartGateway-"
#endif
/* The WPA2 setup-AP password is never logged or rendered.
 * WPA2 requires 8-63 printable ASCII characters.
 * GW_AP_PASSWORD (the name in documentation/decisions.md) is honoured too. */
#ifndef GW_PROV_AP_PASSWORD
#ifdef GW_AP_PASSWORD
#define GW_PROV_AP_PASSWORD GW_AP_PASSWORD
#else
#define GW_PROV_AP_PASSWORD "smartgateway"
#endif
#endif
#ifndef GW_PROV_AP_HOST
#define GW_PROV_AP_HOST "192.168.43.1"
#endif
#ifndef GW_PROV_FW_VERSION
#define GW_PROV_FW_VERSION "tyzb1-v1.0"
#endif
/* Boot confirmation (gw_prov_boot.c, tyzb1-v1.0). A new image confirms
 * itself once the STA has an IP and the :8080 listener is bound,
 * continuously for GW_BOOT_STABLE_MS. A trial boot that has not confirmed
 * after GW_BOOT_TRIAL_MS reboots; GW_BOOT_MAX_TRIES (gw_prov_boot.h) trial
 * boots without confirmation roll back. A rollback-test image never confirms
 * and reboots after GW_BOOT_TEST_TRIAL_MS. The hardware watchdog resets the
 * chip when its feeder task has not run for GW_BOOT_WDT_MS. */
#ifndef GW_BOOT_STABLE_MS
#define GW_BOOT_STABLE_MS 90000u
#endif
#ifndef GW_BOOT_TRIAL_MS
#define GW_BOOT_TRIAL_MS 300000u
#endif
#ifndef GW_BOOT_TEST_TRIAL_MS
#define GW_BOOT_TEST_TRIAL_MS 45000u
#endif
#ifndef GW_BOOT_WDT_MS
#define GW_BOOT_WDT_MS 30000u
#endif
/* mDNS (gw_mdns.c): <GW_MDNS_HOSTNAME>.local and one
 * _zigbee-coordinator._tcp service on the bridge port for Home Assistant ZHA. */
#ifndef GW_MDNS_ENABLED
#define GW_MDNS_ENABLED 1
#endif
#ifndef GW_MDNS_HOSTNAME
#define GW_MDNS_HOSTNAME "smart-gateway"
#endif
#ifndef GW_MDNS_RADIO_TYPE
#define GW_MDNS_RADIO_TYPE "ezsp"
#endif
#ifndef GW_BRIDGE_PORT
#define GW_BRIDGE_PORT 80u
#endif

/* UNVERIFIED board defaults. Pin tokens are expanded only by the SDK adapter. */
#ifndef GW_BOARD_UART_INDEX
#define GW_BOARD_UART_INDEX 0
#endif
#ifndef GW_BOARD_UART_TX
#define GW_BOARD_UART_TX PA_18
#endif
#ifndef GW_BOARD_UART_RX
#define GW_BOARD_UART_RX PA_19
#endif
#ifndef GW_BOARD_UART_RTS
#define GW_BOARD_UART_RTS PA_16
#endif
#ifndef GW_BOARD_UART_CTS
#define GW_BOARD_UART_CTS PA_17
#endif
#ifndef GW_BOARD_LED_RED
#define GW_BOARD_LED_RED PA_25
#endif
#ifndef GW_BOARD_LED_BLUE
#define GW_BOARD_LED_BLUE PB_22
#endif
#ifndef GW_BOARD_BUTTON
#define GW_BOARD_BUTTON PB_23
#endif
#ifndef GW_BOARD_FLASH_MB
#define GW_BOARD_FLASH_MB 8u
#endif
#ifndef GW_PROV_RECORD_A
#define GW_PROV_RECORD_A 0x260000u
#endif
#ifndef GW_PROV_RECORD_B
#define GW_PROV_RECORD_B 0x261000u
#endif

#define GW_PROV_SECTOR_SIZE 4096u

/* Compile-time guards for the values above (C99 has no _Static_assert). */
typedef char gw_prov_ap_password_is_wpa2[
    sizeof(GW_PROV_AP_PASSWORD) - 1 >= 8 && sizeof(GW_PROV_AP_PASSWORD) - 1 <= 63 ? 1 : -1];
typedef char gw_prov_ap_ssid_fits[sizeof(GW_PROV_AP_SSID_PREFIX) - 1 + 4 <= 32 ? 1 : -1];
typedef char gw_prov_button_classes_ordered[
    GW_PROV_SHORT_MIN_MS <= GW_PROV_SHORT_MAX_MS &&
    GW_PROV_SHORT_MAX_MS < GW_PROV_OTA_MIN_MS &&
    GW_PROV_OTA_MIN_MS <= GW_PROV_OTA_MAX_MS &&
    GW_PROV_OTA_MAX_MS < GW_PROV_FORGET_HOLD_MS ? 1 : -1];
typedef char gw_ota_ports_valid[
    GW_OTA_PORT >= 1u && GW_OTA_PORT <= 65535u &&
    GW_OTA_LISTEN_PORT >= 1u && GW_OTA_LISTEN_PORT <= 65535u &&
    GW_OTA_LISTEN_PORT != 80u && GW_OTA_LISTEN_PORT != 81u ? 1 : -1];
typedef char gw_ota_window_and_piece[
    GW_OTA_RCV_WND_SEGS >= 2u && GW_OTA_RCV_WND_SEGS <= 5u &&
    GW_OTA_WRITE_PIECE >= 4u && GW_OTA_WRITE_PIECE <= 256u &&
    (GW_OTA_WRITE_PIECE & (GW_OTA_WRITE_PIECE - 1u)) == 0 ? 1 : -1];
typedef char gw_prov_test_timers[
    GW_PROV_TEST_DROP_DELAY_MS >= 200u && GW_PROV_TEST_DROP_DELAY_MS < GW_PROV_TEST_WAIT_MS ? 1 : -1];
typedef char gw_prov_rxwatch_timers[
    GW_PROV_RXWATCH_PERIOD_MS >= 500u && GW_PROV_RXWATCH_SILENT >= 2u &&
    GW_PROV_RXWATCH_SILENT <= 10u &&
    GW_PROV_RXWATCH_WINDOW_MS > GW_PROV_RXWATCH_PERIOD_MS * GW_PROV_RXWATCH_SILENT ? 1 : -1];
typedef char gw_boot_timers_ordered[
    GW_BOOT_STABLE_MS < GW_BOOT_TRIAL_MS && GW_BOOT_TEST_TRIAL_MS < GW_BOOT_TRIAL_MS &&
    GW_BOOT_WDT_MS >= 10000u && GW_BOOT_TRIAL_MS < 0x80000000u ? 1 : -1];

#endif
