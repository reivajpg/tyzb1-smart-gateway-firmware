/* FL-S211-V1.1 board profile for the TYZB1 open firmware.
 *
 * UNVERIFIED: pin values below are the upstream TYZB1 (JZZWG-TY2.0)
 * defaults, kept as placeholders until continuity checks on the
 * FL-S211-V1.1 carrier board confirm or replace them. See
 * hardware/fl-s211-v1.1.md for the verification table and procedure.
 * Do not flash a build using this profile until every row there is
 * checked.
 *
 * The firmware reads these as #ifndef-guarded macros in
 * gw_prov_config.h / gw_zigbee.h, so including this header before
 * them (or passing the same names as compiler -D defines) selects
 * this board without touching upstream code.
 */
#ifndef GW_BOARD_FL_S211_V11_H
#define GW_BOARD_FL_S211_V11_H

#define GW_BOARD_ID "FL-S211"

/* ZS3L UART0 link (115200 8N1, RTS/CTS). */
#define GW_BOARD_UART_INDEX 0
#define GW_BOARD_UART_TX PA_18
#define GW_BOARD_UART_RX PA_19
#define GW_BOARD_UART_RTS PA_16
#define GW_BOARD_UART_CTS PA_17

/* ZS3L control lines. Reset is active low; boot low during reset
 * selects the Gecko bootloader, high starts the NCP. These two are
 * the most likely to differ from TYZB1 (another WBRG1+ZS3L gateway
 * uses PB13 for reset). */
#define GW_BOARD_ZB_RESET PA_28
#define GW_BOARD_ZB_BOOT PB_4
#define GW_BOARD_ZB_RESET_LOW_MS 100u
#define GW_BOARD_ZB_BAUD 115200

/* K1 button (active low, internal pull-up) and D1/D8 LEDs. */
#define GW_BOARD_BUTTON PB_23
#define GW_BOARD_LED_RED PA_25
#define GW_BOARD_LED_BLUE PB_22

/* Confirm from the first full flash dump before trusting the
 * 8 MiB flash map / guarded write plan. */
#define GW_BOARD_FLASH_MB 8u

#endif /* GW_BOARD_FL_S211_V11_H */
