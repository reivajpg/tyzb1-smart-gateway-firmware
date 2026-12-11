#ifndef GW_OTA_H
#define GW_OTA_H

/*
 * TYZB1 LAN OTA (SDK glue, KM4 only). plain,
 * unauthenticated HTTP on the LAN; only the cheap anti-brick checks of
 * gw_prov_ota.c plus a read-back checksum and the two-slot boot.
 *
 * Triggers:
 *  - HTTP on <STA IP>:GW_OTA_LISTEN_PORT (8080): GET|POST /ota pulls
 *    http://<client IP>:8000/OTA_All.bin (?port=N, ?host=a.b.c.d override).
 *    GET / and GET /version return board id, firmware version, slot and
 *    "confirmed=0|1 boots=N"; GET /ota/status the last OTA state (with a
 *    reason= for failures) and the boot line; GET /boot the boot state
 *    (gw_boot.h); GET|POST /reboot resets the chip. /ota?rollback_test=1
 *    installs an image that never confirms (rollback test); POST
 *    /boot/rollback-test does the same for the image on trial; POST
 *    /boot/watchdog-test stops feeding the watchdog.
 *    An OTA is refused (409) while the running image is on trial.
 *  - Button hold of 4-6 s (gw_prov.c, GWE_BUTTON_OTA): pulls
 *    http://GW_OTA_HOST:GW_OTA_PORT/GW_OTA_RESOURCE.
 * Since tyzb1-v1.0 the update runs our own writer (gw_prov_ota_writer.c)
 * on flash_api only; the SDK http_update_ota() is no longer called. Since
 * tyzb1-v1.0 it downloads twice (probe, erase with no connection open,
 * download) and records the install for gw_boot.c before the switch.
 * Success resets into the new slot, failure leaves the running image
 * untouched.
 * Progress goes to the gateway_diag stream on TCP :81 (ota_* events).
 */

/* From gw_prov_start(): starts the STA listener task. */
void gw_ota_start(void);
/* 1 while the :8080 listener is bound to the current STA address. */
int gw_ota_listening(void);
/* Manager task, on GWE_BUTTON_OTA: OTA from the build-time host if the STA is up. */
void gw_ota_button(void);

#endif
