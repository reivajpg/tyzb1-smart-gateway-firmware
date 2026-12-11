#ifndef GW_LED_H
#define GW_LED_H

/*
 * Sole owner of the red (PA25) and blue (PB22) LEDs and the user button
 * (PB23, active low). One 50 ms FreeRTOS software timer renders the current
 * pattern and samples the button through gw_prov_button.c; button events are
 * posted to the provisioning manager. Other code never writes these GPIOs.
 * LED polarity (high = lit) and the button pull are design assumptions that
 * are unverified on TYZB1.
 */

#include <stdint.h>

#ifndef GW_LED_PERIOD_MS
#define GW_LED_PERIOD_MS 50u
#endif
#ifndef GW_LED_ACTIVE_LEVEL
#define GW_LED_ACTIVE_LEVEL 1
#endif

/* Before or after the scheduler starts; creates and starts the timer. */
void gw_led_init(void);
/* enum gw_led_pattern from gw_prov_fsm.h. */
void gw_led_set_pattern(uint8_t pattern);
/* Zigbee client connected on the bridge (solid blue while online). */
void gw_led_bridge_active(int on);
/* OTA in progress: GW_LED_OTA overrides the manager's pattern. */
void gw_led_ota_active(int on);

/* Pure pattern renderer (exposed for host tests). bit0 = red, bit1 = blue.
 * since_ms is the time spent in the current pattern. */
unsigned gw_led_render(uint8_t pattern, int bridge_active, uint32_t now_ms,
                       uint32_t since_ms);

#endif
