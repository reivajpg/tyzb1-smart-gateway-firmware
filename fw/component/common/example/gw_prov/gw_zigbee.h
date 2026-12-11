#ifndef GW_ZIGBEE_H
#define GW_ZIGBEE_H

/*
 * TYZB1 ZS3L (EFR32MG21) radio bring-up, reproducing the stock Tuya
 * normal-start sequence (documentation/hardware-delta.md, "WBRG1 pin map"):
 *   1. PB4 (Zigbee boot-mode pin) driven HIGH as an output,
 *   2. PA28 (radio reset, active low) driven LOW for 100 ms, then HIGH,
 *   3. UART0 opened at 115200 8N1 with RTS/CTS, TX PA18 / RX PA19 /
 *      RTS PA16 / CTS PA17 (GW_BOARD_UART_* in gw_prov_config.h).
 * The alternate (bootloader) start is only reachable through gw_zigbee_reset()
 * (POST /zigbee/reset, tyzb1-v1.0), used for the ZS3L firmware upgrade.
 * Task context only (uses vTaskDelay); call once before any UART traffic.
 */

#include "serial_api.h"

#ifndef GW_BOARD_ZB_BOOT
#define GW_BOARD_ZB_BOOT PB_4
#endif
#ifndef GW_BOARD_ZB_RESET
#define GW_BOARD_ZB_RESET PA_28
#endif
#ifndef GW_BOARD_ZB_RESET_LOW_MS
#define GW_BOARD_ZB_RESET_LOW_MS 100u
#endif
#ifndef GW_BOARD_ZB_BAUD
#define GW_BOARD_ZB_BAUD 115200
#endif

/* Runs steps 1-3 and returns the baud rate in use. */
int gw_zigbee_open(serial_t *uart);

/* tyzb1-v1.0, for the ZS3L firmware upgrade: drives PB4 to boot_level, pulses
 * PA28 (low 100 ms, high), then sets UART0 flow control (flow 1 = RTS/CTS as in
 * gw_zigbee_open, 0 = none; the Gecko bootloader uses none). PB4 keeps boot_level
 * afterwards. Task context only. 0, or -1 before gw_zigbee_open. Writes nothing to
 * the EFR32: it only selects what the chip starts after the reset. */
int gw_zigbee_reset(int boot_level, int flow);

#endif
