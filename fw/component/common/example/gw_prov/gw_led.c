#include "gw_led.h"
#include "gw_prov_fsm.h"

#define LED_RED 1u
#define LED_BLUE 2u

static int blink(uint32_t now_ms, uint32_t period_ms, uint32_t on_ms)
{
    return now_ms % period_ms < on_ms;
}

static unsigned online_blue(int bridge_active, uint32_t now_ms)
{
    /* Solid with a Zigbee client; otherwise a 100 ms flash every 3 s. */
    return bridge_active || blink(now_ms, 3000u, 100u) ? LED_BLUE : 0u;
}

unsigned gw_led_render(uint8_t pattern, int bridge_active, uint32_t now_ms,
                       uint32_t since_ms)
{
    unsigned slow = blink(now_ms, 1000u, 500u);

    switch (pattern) {
    case GW_LED_BOOT:
        return LED_RED;
    case GW_LED_STA_JOIN:
        return slow ? LED_BLUE : 0u;
    case GW_LED_ONLINE:
        return online_blue(bridge_active, now_ms);
    case GW_LED_AP_SETUP:
        /* Red and blue alternate at 1 Hz. */
        return slow ? LED_RED : LED_BLUE;
    case GW_LED_AP_FALLBACK:
        return (slow ? LED_RED : 0u) | (slow ? LED_BLUE : 0u);
    case GW_LED_AP_ONLINE:
        return (slow ? LED_RED : 0u) | online_blue(bridge_active, now_ms);
    case GW_LED_TRIAL:
        return blink(now_ms, 250u, 125u) ? LED_BLUE : 0u;
    case GW_LED_JOIN_FAILED:
        /* Three fast red flashes from the moment the failure is shown. */
        return since_ms < 750u && blink(since_ms, 250u, 125u) ? LED_RED : 0u;
    case GW_LED_COMMIT:
        return LED_BLUE;
    case GW_LED_ERROR:
        return blink(now_ms, 250u, 125u) ? LED_RED : 0u;
    case GW_LED_OTA:
        /* Red and blue alternate at 4 Hz while an OTA runs (or would start). */
        return blink(now_ms, 250u, 125u) ? LED_RED : LED_BLUE;
    default:
        return LED_RED;
    }
}

#ifndef GW_LED_HOST_TEST

#include <FreeRTOS.h>
#include <task.h>
#include <timers.h>
#include <platform/platform_stdlib.h>

#include "gpio_api.h"

#include "gw_prov.h"
#include "gw_prov_button.h"
#include "gw_prov_config.h"
#include "gw_prov_sdk.h"

static gpio_t s_red;
static gpio_t s_blue;
static gpio_t s_button;
static TimerHandle_t s_timer;
static struct gw_prov_button s_decoder;
static volatile uint8_t s_pattern = GW_LED_BOOT;
static volatile uint8_t s_bridge_active;
static volatile uint8_t s_ota_active;
static uint8_t s_shown_pattern = GW_LED_BOOT;
static uint32_t s_pattern_since;
static int s_ready;

static void write_led(gpio_t *pin, int lit)
{
    /* The port data register is read-modify-written; PA25/PB22 share their ports with
     * the ZS3L reset/boot pins PA28/PB4 driven from another task (gw_zigbee.c). */
    taskENTER_CRITICAL();
    gpio_write(pin, lit ? GW_LED_ACTIVE_LEVEL : !GW_LED_ACTIVE_LEVEL);
    taskEXIT_CRITICAL();
}

static int button_down(void)
{
    return gpio_read(&s_button) == 0;
}

static void led_tick(TimerHandle_t timer)
{
    uint32_t now = gw_now_ms();
    uint8_t pattern = s_pattern;
    enum gw_prov_event ev;
    unsigned leds;

    (void)timer;
    if (s_ota_active)
        pattern = GW_LED_OTA;
    ev = gw_prov_button_sample(&s_decoder, now, button_down());
    if (ev != GWE_TICK)
        (void)gw_prov_post((uint8_t)ev, 0);

    if (pattern != s_shown_pattern) {
        s_shown_pattern = pattern;
        s_pattern_since = now;
    }
    leds = gw_led_render(pattern, s_bridge_active, now, now - s_pattern_since);

    /* Hold feedback: red and blue together means release will forget Wi-Fi;
     * fast red/blue alternation means release will start the OTA. */
    switch (gw_prov_button_pending(&s_decoder, now)) {
    case GWE_BUTTON_FORGET:
        leds = LED_RED | LED_BLUE;
        break;
    case GWE_BUTTON_OTA:
        leds = gw_led_render(GW_LED_OTA, 0, now, 0);
        break;
    default:
        break;
    }
    write_led(&s_red, (leds & LED_RED) != 0);
    write_led(&s_blue, (leds & LED_BLUE) != 0);
}

void gw_led_init(void)
{
    if (s_ready)
        return;
    gpio_init(&s_red, GW_BOARD_LED_RED);
    gpio_dir(&s_red, PIN_OUTPUT);
    gpio_mode(&s_red, PullNone);
    gpio_init(&s_blue, GW_BOARD_LED_BLUE);
    gpio_dir(&s_blue, PIN_OUTPUT);
    gpio_mode(&s_blue, PullNone);
    gpio_init(&s_button, GW_BOARD_BUTTON);
    gpio_dir(&s_button, PIN_INPUT);
    /* Stock enables low-level detection; the external pull is unknown, so add
     * the internal pull-up (harmless if an external one exists). */
    gpio_mode(&s_button, PullUp);
    write_led(&s_red, 1);
    write_led(&s_blue, 0);

    s_pattern_since = gw_now_ms();
    gw_prov_button_init(&s_decoder, s_pattern_since, button_down());
    s_timer = xTimerCreate("gw_led", pdMS_TO_TICKS(GW_LED_PERIOD_MS), pdTRUE, NULL, led_tick);
    if (s_timer && xTimerStart(s_timer, 0) == pdPASS)
        s_ready = 1;
    else
        printf("gw_led: timer start failed\n");
}

void gw_led_set_pattern(uint8_t pattern)
{
    s_pattern = pattern;
}

void gw_led_bridge_active(int on)
{
    s_bridge_active = (uint8_t)(on != 0);
}

void gw_led_ota_active(int on)
{
    s_ota_active = (uint8_t)(on != 0);
}

#endif
