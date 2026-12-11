/* Host tests for the role C pure helpers: flash guard and LED renderer. */
#include <stdio.h>
#include <stdlib.h>

#include "gw_prov_flash_guard.h"
#include "gw_led.h"
#include "gw_prov_fsm.h"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static void test_guard(void)
{
    uint32_t a;

    CHECK(gw_flash_guard_erase_ok(0x260000u));
    CHECK(gw_flash_guard_erase_ok(0x261000u));
    CHECK(!gw_flash_guard_erase_ok(0x262000u));
    CHECK(!gw_flash_guard_erase_ok(0x25f000u));
    CHECK(!gw_flash_guard_erase_ok(0x260001u));
    CHECK(!gw_flash_guard_erase_ok(0x260800u));
    CHECK(!gw_flash_guard_erase_ok(0x0u));
    CHECK(!gw_flash_guard_erase_ok(0x105000u));
    CHECK(!gw_flash_guard_erase_ok(0x106000u));
    CHECK(!gw_flash_guard_erase_ok(0x286000u));
    CHECK(!gw_flash_guard_erase_ok(0x7d7000u));
    CHECK(!gw_flash_guard_erase_ok(0x060000u));
    /* Every sector start in 8 MiB except the two record sectors is refused. */
    for (a = 0; a < 0x800000u; a += 0x1000u)
        CHECK(gw_flash_guard_erase_ok(a) == (a == 0x260000u || a == 0x261000u));

    CHECK(gw_flash_guard_span_ok(0x260000u, 120));
    CHECK(gw_flash_guard_span_ok(0x261000u, 120));
    CHECK(gw_flash_guard_span_ok(0x260000u, 0x1000u));
    CHECK(gw_flash_guard_span_ok(0x260f88u, 120));
    CHECK(gw_flash_guard_span_ok(0x260fffu, 1));
    CHECK(gw_flash_guard_span_ok(0x261fffu, 1));
    CHECK(!gw_flash_guard_span_ok(0x260f89u, 120));     /* crosses into 0x261000 */
    CHECK(!gw_flash_guard_span_ok(0x261f89u, 120));     /* crosses into 0x262000 */
    CHECK(!gw_flash_guard_span_ok(0x260000u, 0x1001u));
    CHECK(!gw_flash_guard_span_ok(0x260000u, 0x2000u)); /* both sectors at once */
    CHECK(!gw_flash_guard_span_ok(0x260000u, 0));
    CHECK(!gw_flash_guard_span_ok(0x25ffffu, 2));
    CHECK(!gw_flash_guard_span_ok(0x262000u, 1));
    CHECK(!gw_flash_guard_span_ok(0x105000u, 120));
    CHECK(!gw_flash_guard_span_ok(0xffffffffu, 2));      /* wrap-around */
    CHECK(!gw_flash_guard_span_ok(0x260001u, 0xffffffffu));
}

static unsigned at(uint8_t p, int bridge, uint32_t now, uint32_t since)
{
    return gw_led_render(p, bridge, now, since);
}

static void test_led(void)
{
    /* bit0 red, bit1 blue */
    CHECK(at(GW_LED_BOOT, 0, 0, 0) == 1u);
    CHECK(at(GW_LED_STA_JOIN, 0, 100, 0) == 2u && at(GW_LED_STA_JOIN, 0, 600, 0) == 0u);
    CHECK(at(GW_LED_ONLINE, 1, 1500, 0) == 2u);
    CHECK(at(GW_LED_ONLINE, 0, 50, 0) == 2u && at(GW_LED_ONLINE, 0, 150, 0) == 0u &&
          at(GW_LED_ONLINE, 0, 3050, 0) == 2u);
    CHECK(at(GW_LED_AP_SETUP, 0, 100, 0) == 1u && at(GW_LED_AP_SETUP, 0, 600, 0) == 2u);
    CHECK(at(GW_LED_AP_FALLBACK, 0, 100, 0) == 3u && at(GW_LED_AP_FALLBACK, 0, 600, 0) == 0u);
    CHECK(at(GW_LED_AP_ONLINE, 1, 100, 0) == 3u && at(GW_LED_AP_ONLINE, 1, 600, 0) == 2u);
    CHECK(at(GW_LED_TRIAL, 0, 0, 0) == 2u && at(GW_LED_TRIAL, 0, 130, 0) == 0u);
    CHECK(at(GW_LED_JOIN_FAILED, 0, 9999, 0) == 1u && at(GW_LED_JOIN_FAILED, 0, 9999, 130) == 0u &&
          at(GW_LED_JOIN_FAILED, 0, 9999, 500) == 1u && at(GW_LED_JOIN_FAILED, 0, 9999, 750) == 0u);
    CHECK(at(GW_LED_COMMIT, 0, 1234, 0) == 2u);
    CHECK(at(GW_LED_ERROR, 1, 0, 0) == 1u && at(GW_LED_ERROR, 1, 130, 0) == 0u);
    /* OTA: red and blue alternate at 4 Hz, whatever the bridge does. */
    CHECK(at(GW_LED_OTA, 0, 0, 0) == 1u && at(GW_LED_OTA, 0, 124, 0) == 1u &&
          at(GW_LED_OTA, 0, 125, 0) == 2u && at(GW_LED_OTA, 1, 250, 0) == 1u &&
          at(GW_LED_OTA, 1, 375, 9999) == 2u);
}

int main(void)
{
    test_guard();
    test_led();
    if (failures) {
        printf("%d failures\n", failures);
        return 1;
    }
    printf("glue host tests passed\n");
    return 0;
}
