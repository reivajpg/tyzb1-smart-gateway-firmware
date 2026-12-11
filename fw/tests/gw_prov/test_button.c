#include "gw_prov_button.h"
#include "gw_prov_config.h"

#include <assert.h>
#include <stdio.h>

static unsigned checks;
#define CHECK(x) do { assert(x); ++checks; } while (0)

static struct gw_prov_button b;

/* Boot with the button up and finish the window: BOOT_DONE exactly at 5000. */
static void boot_idle(uint32_t t0)
{
    uint32_t t;

    gw_prov_button_init(&b, t0, 0);
    for (t = 0; t < BOOT_BUTTON_WINDOW_MS; t += 50)
        CHECK(gw_prov_button_sample(&b, t0 + t, 0) == GWE_TICK);
    CHECK(gw_prov_button_sample(&b, t0 + BOOT_BUTTON_WINDOW_MS - 1, 0) == GWE_TICK);
    CHECK(gw_prov_button_sample(&b, t0 + BOOT_BUTTON_WINDOW_MS, 0) == GWE_BOOT_DONE);
    CHECK(gw_prov_button_sample(&b, t0 + BOOT_BUTTON_WINDOW_MS + 1, 0) == GWE_TICK);
}

/* Press at start, keep it down with 50 ms samples, release after held ms. */
static enum gw_prov_event press(uint32_t start, uint32_t held)
{
    uint32_t t;

    uint32_t step = held > 100000u ? held / 64u : 50u;

    CHECK(gw_prov_button_sample(&b, start, 1) == GWE_TICK);
    for (t = step; t < held && t >= step; t += step)
        CHECK(gw_prov_button_sample(&b, start + t, 1) == GWE_TICK);
    return gw_prov_button_sample(&b, start + held, 0);
}

static void classify_edges(void)
{
    static const struct { uint32_t held; enum gw_prov_event event; } edges[] = {
        { 0, GWE_TICK }, { GW_PROV_SHORT_MIN_MS - 1, GWE_TICK },
        { GW_PROV_SHORT_MIN_MS, GWE_BUTTON_SHORT }, { GW_PROV_SHORT_MAX_MS, GWE_BUTTON_SHORT },
        { GW_PROV_SHORT_MAX_MS + 1, GWE_TICK }, { 3999, GWE_TICK },
        { 4000, GWE_BUTTON_OTA }, { 4001, GWE_BUTTON_OTA }, { 5000, GWE_BUTTON_OTA },
        { 5999, GWE_BUTTON_OTA }, { 6000, GWE_BUTTON_OTA }, { 6001, GWE_TICK },
        { 8000, GWE_TICK },
        { GW_PROV_FORGET_HOLD_MS - 1, GWE_TICK }, { GW_PROV_FORGET_HOLD_MS, GWE_BUTTON_FORGET },
        { 60000, GWE_BUTTON_FORGET }, { UINT32_MAX, GWE_BUTTON_FORGET }
    };
    size_t i;

    /* release inside 4-6 s (inclusive) starts the OTA. */
    CHECK(GW_PROV_FORGET_HOLD_MS == 10000u);
    CHECK(GW_PROV_OTA_MIN_MS == 4000u && GW_PROV_OTA_MAX_MS == 6000u);
    for (i = 0; i < sizeof(edges) / sizeof(edges[0]); ++i) {
        CHECK(gw_prov_button_classify(edges[i].held) == edges[i].event);
        boot_idle(1000);
        CHECK(press(20000, edges[i].held) == edges[i].event);
    }
}

static void running_presses(void)
{
    boot_idle(0);
    /* Pending (LED feedback) follows the release class while held. */
    CHECK(gw_prov_button_pending(&b, 10000) == GWE_TICK);
    CHECK(gw_prov_button_sample(&b, 10000, 1) == GWE_TICK);
    CHECK(gw_prov_button_pending(&b, 10000 + GW_PROV_SHORT_MIN_MS) == GWE_BUTTON_SHORT);
    CHECK(gw_prov_button_pending(&b, 13999) == GWE_TICK);
    CHECK(gw_prov_button_pending(&b, 14000) == GWE_BUTTON_OTA);
    CHECK(gw_prov_button_pending(&b, 15000) == GWE_BUTTON_OTA);
    CHECK(gw_prov_button_pending(&b, 16000) == GWE_BUTTON_OTA);
    CHECK(gw_prov_button_pending(&b, 16001) == GWE_TICK);
    CHECK(gw_prov_button_pending(&b, 10000 + GW_PROV_FORGET_HOLD_MS) == GWE_BUTTON_FORGET);
    CHECK(gw_prov_button_pending(NULL, 0) == GWE_TICK);
    /* A held button never fires before release. */
    CHECK(gw_prov_button_sample(&b, 10000 + GW_PROV_FORGET_HOLD_MS, 1) == GWE_TICK);
    CHECK(gw_prov_button_sample(&b, 10000 + GW_PROV_FORGET_HOLD_MS + 50, 0) == GWE_BUTTON_FORGET);
    CHECK(gw_prov_button_sample(&b, 10000 + GW_PROV_FORGET_HOLD_MS + 100, 0) == GWE_TICK);

    /* Bounce shorter than 60 ms is ignored; consecutive presses are independent. */
    CHECK(gw_prov_button_sample(&b, 40000, 1) == GWE_TICK);
    CHECK(gw_prov_button_sample(&b, 40020, 0) == GWE_TICK);
    CHECK(press(40100, 300) == GWE_BUTTON_SHORT);
    CHECK(press(41000, 4500) == GWE_BUTTON_OTA);
    CHECK(press(47000, 3000) == GWE_TICK);
    CHECK(press(50000, 1500) == GWE_TICK);
    CHECK(press(52000, 7000) == GWE_TICK);  /* between OTA and forget */
    /* A held OTA-class press only fires on release, exactly once. */
    CHECK(gw_prov_button_sample(&b, 70000, 1) == GWE_TICK);
    CHECK(gw_prov_button_sample(&b, 74500, 1) == GWE_TICK);
    CHECK(gw_prov_button_sample(&b, 74550, 0) == GWE_BUTTON_OTA);
    CHECK(gw_prov_button_sample(&b, 74600, 0) == GWE_TICK);
    /* Any non-zero level counts as down. */
    CHECK(gw_prov_button_sample(&b, 60000, 7) == GWE_TICK);
    CHECK(gw_prov_button_sample(&b, 60100, 0) == GWE_BUTTON_SHORT);
}

static void boot_window(void)
{
    uint32_t t;

    /* Held from power-up: forced AP exactly at 3000 ms, not at 2999. */
    gw_prov_button_init(&b, 0, 1);
    CHECK(gw_prov_button_sample(&b, FORCE_AP_HOLD_MS - 1, 1) == GWE_TICK);
    CHECK(gw_prov_button_pending(&b, FORCE_AP_HOLD_MS - 1) == GWE_TICK);
    CHECK(gw_prov_button_sample(&b, FORCE_AP_HOLD_MS, 1) == GWE_BUTTON_HOLD_BOOT3);
    CHECK(gw_prov_button_sample(&b, FORCE_AP_HOLD_MS + 50, 1) == GWE_TICK);
    /* Releasing the boot-time hold does nothing (press is consumed). */
    CHECK(gw_prov_button_pending(&b, 4500) == GWE_TICK);
    CHECK(gw_prov_button_sample(&b, 4500, 0) == GWE_TICK);
    for (t = 4550; t < 9000; t += 50)
        CHECK(gw_prov_button_sample(&b, t, 0) == GWE_TICK);  /* no late BOOT_DONE */
    CHECK(press(20000, 200) == GWE_BUTTON_SHORT);

    /* Held from power-up for 10 s: forget still works (emergency disabled). */
#if !GW_PROV_EMERGENCY_ENABLED
    gw_prov_button_init(&b, 0, 1);
    CHECK(gw_prov_button_sample(&b, FORCE_AP_HOLD_MS, 1) == GWE_BUTTON_HOLD_BOOT3);
    for (t = FORCE_AP_HOLD_MS + 50; t <= 12000; t += 50)
        CHECK(gw_prov_button_sample(&b, t, 1) == GWE_TICK);
    CHECK(gw_prov_button_pending(&b, 12000) == GWE_BUTTON_FORGET);
    CHECK(gw_prov_button_sample(&b, 12050, 0) == GWE_BUTTON_FORGET);
#endif
    gw_prov_button_init(&b, 0, 1);
    CHECK(gw_prov_button_sample(&b, FORCE_AP_HOLD_MS, 1) == GWE_BUTTON_HOLD_BOOT3);
    CHECK(gw_prov_button_sample(&b, GW_PROV_FORGET_HOLD_MS - 1, 0) == GWE_TICK);

    /* Press starting at 2000 reaches 3 s exactly at the window end. */
    gw_prov_button_init(&b, 0, 0);
    CHECK(gw_prov_button_sample(&b, 2000, 1) == GWE_TICK);
    CHECK(gw_prov_button_sample(&b, BOOT_BUTTON_WINDOW_MS, 1) == GWE_BUTTON_HOLD_BOOT3);
    /* Press starting at 2001 is too late: BOOT_DONE, and the press is consumed. */
    gw_prov_button_init(&b, 0, 0);
    CHECK(gw_prov_button_sample(&b, 2001, 1) == GWE_TICK);
    CHECK(gw_prov_button_sample(&b, BOOT_BUTTON_WINDOW_MS, 1) == GWE_BOOT_DONE);
    CHECK(gw_prov_button_sample(&b, BOOT_BUTTON_WINDOW_MS + 1, 1) == GWE_TICK);
    CHECK(gw_prov_button_pending(&b, 2001 + 4500) == GWE_TICK);
    CHECK(gw_prov_button_sample(&b, 2001 + 4500, 0) == GWE_TICK);         /* OTA class */
    /* Held from power-up into the OTA window: consumed, no OTA. */
    gw_prov_button_init(&b, 0, 1);
    CHECK(gw_prov_button_sample(&b, FORCE_AP_HOLD_MS, 1) == GWE_BUTTON_HOLD_BOOT3);
    CHECK(gw_prov_button_pending(&b, 5000) == GWE_TICK);
    CHECK(gw_prov_button_sample(&b, 5000, 0) == GWE_TICK);
    gw_prov_button_init(&b, 0, 0);
    CHECK(gw_prov_button_sample(&b, 4000, 1) == GWE_TICK);
    CHECK(gw_prov_button_sample(&b, BOOT_BUTTON_WINDOW_MS, 1) == GWE_BOOT_DONE);
    CHECK(gw_prov_button_sample(&b, 4000 + 300, 1) == GWE_TICK);
    CHECK(gw_prov_button_sample(&b, 5400, 0) == GWE_TICK);                /* short class */
    gw_prov_button_init(&b, 0, 0);
    CHECK(gw_prov_button_sample(&b, 2001, 1) == GWE_TICK);
    CHECK(gw_prov_button_sample(&b, BOOT_BUTTON_WINDOW_MS, 1) == GWE_BOOT_DONE);
    CHECK(gw_prov_button_sample(&b, 2001 + GW_PROV_FORGET_HOLD_MS, 0) == GWE_BUTTON_FORGET);

    /* A short press inside the window is ignored and BOOT_DONE still follows. */
    gw_prov_button_init(&b, 0, 0);
    CHECK(gw_prov_button_sample(&b, 1000, 1) == GWE_TICK);
    CHECK(gw_prov_button_sample(&b, 1300, 0) == GWE_TICK);
    CHECK(gw_prov_button_sample(&b, BOOT_BUTTON_WINDOW_MS, 0) == GWE_BOOT_DONE);

    /* Stuck-down button and a late first sample: the window still resolves. */
    gw_prov_button_init(&b, 0, 1);
    CHECK(gw_prov_button_sample(&b, 6000, 1) == GWE_BOOT_DONE);
    CHECK(gw_prov_button_sample(&b, 7000, 0) == GWE_TICK);  /* consumed */

    /* The boot window survives a clock wrap. */
    gw_prov_button_init(&b, UINT32_MAX - 1000u, 0);
    CHECK(gw_prov_button_sample(&b, UINT32_MAX, 0) == GWE_TICK);
    CHECK(gw_prov_button_sample(&b, BOOT_BUTTON_WINDOW_MS - 1002u, 0) == GWE_TICK);
    CHECK(gw_prov_button_sample(&b, BOOT_BUTTON_WINDOW_MS - 1001u, 0) == GWE_BOOT_DONE);
    CHECK(press(UINT32_MAX - 100u, 400) == GWE_BUTTON_SHORT);
}

static void emergency(void)
{
    uint32_t t;
    int seen = 0;

    gw_prov_button_init(&b, 0, 1);
    for (t = 50; t <= 15000; t += 50) {
        enum gw_prov_event e = gw_prov_button_sample(&b, t, 1);

        if (e == GWE_BUTTON_HOLD_BOOT10) {
            CHECK(GW_PROV_EMERGENCY_ENABLED && t == GW_PROV_BOOT_EMERGENCY_HOLD_MS);
            seen = 1;
        } else {
            CHECK(e == GWE_TICK || (e == GWE_BUTTON_HOLD_BOOT3 && t == FORCE_AP_HOLD_MS));
        }
    }
    CHECK(seen == (GW_PROV_EMERGENCY_ENABLED != 0));
    /* With the emergency AP the 15 s release must not also forget. */
    CHECK(gw_prov_button_sample(&b, 15050, 0) ==
          (GW_PROV_EMERGENCY_ENABLED ? GWE_TICK : GWE_BUTTON_FORGET));
}

int main(void)
{
    classify_edges();
    running_presses();
    boot_window();
    emergency();
    printf("button: 4 groups, %u checks (emergency %s)\n", checks,
           GW_PROV_EMERGENCY_ENABLED ? "enabled variant" : "disabled");
    return 0;
}
