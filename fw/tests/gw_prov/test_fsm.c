#include "gw_prov_fsm.h"
#include "gw_prov_config.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static unsigned checks;
#define CHECK(x) do { assert(x); ++checks; } while (0)

static struct gw_prov_fsm f;
static struct gw_prov_actions a;
static uint32_t now;
static const uint32_t backoff[] = { RETRY_BACKOFF_MS };
static unsigned visited[GWP_REBOOT + 1];

static int any(void)
{
    return a.start_ap || a.stop_ap || a.open_ap || a.join_saved || a.join_trial ||
           a.commit || a.erase || a.scan || a.reboot || a.drop_sta;
}

static int is_sta_state(enum gw_prov_state s)
{
    return s == GWP_ONLINE || s == GWP_STA_JOIN || s == GWP_STA_RETRY;
}

static void invariants(void)
{
    CHECK((unsigned)f.state <= GWP_REBOOT);
    CHECK(a.led_pattern <= GW_LED_ERROR);
    CHECK(!(a.join_saved && a.join_trial));
    CHECK(!a.open_ap || a.start_ap);
    CHECK(GW_PROV_EMERGENCY_ENABLED || (!a.open_ap && !f.emergency));
    if (is_sta_state(f.state) || f.state == GWP_BOOT)
        CHECK(!f.ap_active);
    if (f.state == GWP_AP_FALLBACK || f.state == GWP_TRIAL_JOIN)
        CHECK(f.ap_active);
    /* Only an expiring emergency open AP may close while waiting to reboot. */
    if (f.state == GWP_COMMIT_WAIT)
        CHECK(f.ap_active || GW_PROV_EMERGENCY_ENABLED);
    if (f.state == GWP_AP_SETUP && !f.ap_active)
        CHECK(!f.have_record);
    if (f.ap_active)
        CHECK(f.ap_reason != GW_AP_NONE);
    if (a.join_saved || a.join_trial)
        CHECK(f.join_in_flight);
    if (a.start_ap)
        CHECK(f.ap_active && a.scan);
    if (f.state == GWP_ONLINE)
        CHECK(f.online && !f.join_in_flight);
    if (a.reboot)
        CHECK(f.state == GWP_REBOOT);
    /* A drop test only from a working link that a rejoin recovers. */
    if (a.drop_sta)
        CHECK(f.online && f.have_record && !f.join_in_flight && !f.commit_pending &&
              (f.state == GWP_ONLINE ||
               (f.state == GWP_AP_SETUP && f.ap_active && f.ap_reason == GW_AP_BUTTON)) &&
              !a.start_ap && !a.stop_ap && !a.join_saved && !a.join_trial && !a.commit &&
              !a.erase && !a.reboot);
    ++visited[f.state];
}

static void ev(enum gw_prov_event e, uint32_t arg)
{
    int in_flight = f.join_in_flight;
    enum gw_prov_state before = f.state;

    gw_prov_fsm_event(&f, e, arg, now, &a);
    invariants();
    /* No Wi-Fi action may be emitted while a join is in flight. */
    if (in_flight && e != GWE_JOIN_OK && e != GWE_JOIN_FAIL &&
        e != GWE_BUTTON_FORGET && e != GWE_AP_FAIL)
        CHECK(!a.join_saved && !a.join_trial && !a.start_ap && !a.stop_ap &&
              !a.scan && !a.commit && !a.drop_sta);
    if (before == GWP_REBOOT)
        CHECK(!any() && f.state == GWP_REBOOT);
}

static void at(uint32_t t)
{
    now = t;
    ev(GWE_TICK, 0);
}

static void quiet_at_line(uint32_t t, int line)
{
    at(t);
    if (any())
        fprintf(stderr, "unexpected action at line %d\n", line);
    CHECK(!any());
}
#define quiet_at(t) quiet_at_line((t), __LINE__)

static void reset(int have_record, uint32_t t)
{
    gw_prov_fsm_init(&f, have_record, t);
    now = t;
}

/* Boot with a record and get online at t0 + 5 s. */
static void go_online(uint32_t t0)
{
    reset(1, t0);
    now = t0 + BOOT_BUTTON_WINDOW_MS;
    ev(GWE_BOOT_DONE, 0);
    CHECK(f.state == GWP_STA_JOIN && a.join_saved && f.boot_attempts == 1);
    ev(GWE_JOIN_OK, 0);
    CHECK(f.state == GWP_ONLINE && !any() && a.led_pattern == GW_LED_ONLINE);
    CHECK(a.wake_in_ms == GW_PROV_NO_WAKE);
}

/* Boot with a record whose network is gone; returns when the fallback AP starts. */
static uint32_t enter_fallback(void)
{
    unsigned attempt;
    uint32_t t = BOOT_BUTTON_WINDOW_MS;

    reset(1, 0);
    now = t;
    ev(GWE_BOOT_DONE, 0);
    for (attempt = 1;; ++attempt) {
        CHECK(a.join_saved && f.boot_attempts == attempt && f.state == GWP_STA_JOIN);
        t += 20000;
        now = t;
        ev(GWE_JOIN_FAIL, 1);
        if (attempt == BOOT_JOIN_ATTEMPTS)
            break;
        CHECK(!a.join_saved && !a.start_ap);
        CHECK(a.wake_in_ms == GW_PROV_LED_FAIL_MS);
        CHECK(a.led_pattern == GW_LED_JOIN_FAILED);
        quiet_at(t + GW_PROV_LED_FAIL_MS - 1);
        CHECK(a.led_pattern == GW_LED_JOIN_FAILED);
        quiet_at(t + GW_PROV_LED_FAIL_MS);
        CHECK(a.led_pattern == GW_LED_STA_JOIN);
        CHECK(a.wake_in_ms == BOOT_JOIN_GAP_MS - GW_PROV_LED_FAIL_MS);
        quiet_at(t + BOOT_JOIN_GAP_MS - 1);
        t += BOOT_JOIN_GAP_MS;
        at(t);
    }
    CHECK(a.start_ap && a.scan && !a.open_ap && !a.join_saved);
    CHECK(f.state == GWP_AP_FALLBACK && f.ap_reason == GW_AP_FALLBACK);
    CHECK(f.boot_attempts == BOOT_JOIN_ATTEMPTS && a.wake_in_ms == 0);
    return t;
}

static void boot_paths(void)
{
    unsigned i;

    /* No record: setup AP after the boot window, never times out. */
    reset(0, 0);
    quiet_at(100);
    CHECK(f.state == GWP_BOOT && a.led_pattern == GW_LED_BOOT);
    now = BOOT_BUTTON_WINDOW_MS;
    ev(GWE_BOOT_DONE, 0);
    CHECK(a.start_ap && a.scan && !a.open_ap && a.wake_in_ms == 0);
    CHECK(f.state == GWP_AP_SETUP && f.ap_reason == GW_AP_NOCREDS);
    quiet_at(now);
    CHECK(a.wake_in_ms == GW_PROV_NO_WAKE && a.led_pattern == GW_LED_AP_SETUP);
    quiet_at(BOOT_BUTTON_WINDOW_MS + AP_IDLE_TIMEOUT_MS);
    quiet_at(BOOT_BUTTON_WINDOW_MS + 10u * AP_IDLE_TIMEOUT_MS);
    CHECK(f.ap_active);
    ev(GWE_BUTTON_SHORT, 0);          /* "short press opens the AP": already open */
    CHECK(!any() && f.ap_active);
    ev(GWE_BOOT_DONE, 0);
    CHECK(!any());
    ev(GWE_RESCAN, 0);
    CHECK(a.scan && !a.start_ap && !a.stop_ap);
    ev(GWE_FINISH, 0);
    CHECK(!any());

    /* Record present: three boot attempts 3 s apart, then the fallback AP. */
    enter_fallback();

    /* Second attempt succeeds. */
    reset(1, 0);
    now = BOOT_BUTTON_WINDOW_MS;
    ev(GWE_BOOT_DONE, 0);
    for (i = 0; i < 4; ++i) {          /* events during a join emit nothing */
        ev(GWE_BOOT_DONE, 0);
        ev(GWE_RESCAN, 0);
        ev(GWE_SAVE, 0);
        ev(GWE_LINK_LOST, 0);
    }
    now = 10000;
    ev(GWE_JOIN_FAIL, 2);
    CHECK(f.last_error == 2 && f.state == GWP_STA_JOIN);
    at(10000 + BOOT_JOIN_GAP_MS);
    CHECK(a.join_saved && f.boot_attempts == 2);
    ev(GWE_JOIN_OK, 0);
    CHECK(f.state == GWP_ONLINE && f.last_error == 0 && !any());
    ev(GWE_JOIN_OK, 0);               /* stale */
    ev(GWE_JOIN_FAIL, 3);
    CHECK(f.state == GWP_ONLINE && f.last_error == 0 && !any());
}

static void forced_boot(void)
{
    /* Boot window edges: 2999 too short, 3000..5000 accepted, 5001 too late. */
    reset(1, 0);
    now = FORCE_AP_HOLD_MS - 1;
    ev(GWE_BUTTON_HOLD_BOOT3, 0);
    CHECK(!any() && f.state == GWP_BOOT);
    now = FORCE_AP_HOLD_MS;
    ev(GWE_BUTTON_HOLD_BOOT3, 0);
    CHECK(a.start_ap && f.state == GWP_AP_SETUP && f.ap_reason == GW_AP_FORCED);
    reset(1, 0);
    now = BOOT_BUTTON_WINDOW_MS;
    ev(GWE_BUTTON_HOLD_BOOT3, 0);
    CHECK(a.start_ap && f.ap_reason == GW_AP_FORCED);
    reset(1, 0);
    now = BOOT_BUTTON_WINDOW_MS + 1;
    ev(GWE_BUTTON_HOLD_BOOT3, 0);
    CHECK(!any() && f.state == GWP_BOOT);

    /* FORCED idle timeout 10 min, then the normal boot join. */
    reset(1, 0);
    now = FORCE_AP_HOLD_MS;
    ev(GWE_BUTTON_HOLD_BOOT3, 0);
    quiet_at(FORCE_AP_HOLD_MS + AP_IDLE_TIMEOUT_MS - 1);
    CHECK(a.wake_in_ms == 1);
    at(FORCE_AP_HOLD_MS + AP_IDLE_TIMEOUT_MS);
    CHECK(a.stop_ap && !a.start_ap && f.state == GWP_STA_JOIN && a.wake_in_ms == 0);
    at(now);
    CHECK(a.join_saved && f.boot_attempts == 1);

    /* Short press closes FORCED (record present) and joins. */
    reset(1, 0);
    now = FORCE_AP_HOLD_MS;
    ev(GWE_BUTTON_HOLD_BOOT3, 0);
    now = 20000;
    ev(GWE_BUTTON_SHORT, 0);
    CHECK(a.stop_ap && f.state == GWP_STA_JOIN);

    /* FORCED without a record is a NOCREDS AP: it must not time out. */
    reset(0, 0);
    now = FORCE_AP_HOLD_MS;
    ev(GWE_BUTTON_HOLD_BOOT3, 0);
    CHECK(a.start_ap && f.ap_reason == GW_AP_NOCREDS);
    quiet_at(FORCE_AP_HOLD_MS + AP_IDLE_TIMEOUT_MS);
    quiet_at(FORCE_AP_HOLD_MS + 3u * AP_IDLE_TIMEOUT_MS);
    CHECK(f.ap_active);

    /* Emergency open AP is disabled by the default configuration. */
    reset(1, 0);
    now = GW_PROV_BOOT_EMERGENCY_HOLD_MS;
    ev(GWE_BUTTON_HOLD_BOOT10, 0);
    CHECK(GW_PROV_EMERGENCY_ENABLED || (!any() && f.state == GWP_BOOT));
}

static void retry_and_offline_ap(void)
{
    const uint32_t lost = 100000;
    uint32_t t = lost;
    size_t i = 0;

    CHECK(sizeof(backoff) / sizeof(backoff[0]) == 6 && backoff[0] == 2000 &&
          backoff[5] == 60000);
    go_online(0);
    now = lost;
    ev(GWE_LINK_LOST, 0);
    CHECK(f.state == GWP_STA_RETRY && !any() && a.wake_in_ms == backoff[0]);
    CHECK(a.led_pattern == GW_LED_STA_JOIN);
    /* 2, 5, 10, 20, 30, 60, 60, 60 s ... (cumulative 247 s), then the AP at 300 s. */
    for (;;) {
        uint32_t delay = backoff[i < 5 ? i : 5];

        if (t + delay - lost >= OFFLINE_AP_DELAY_MS)
            break;
        quiet_at(t + delay - 1);
        t += delay;
        at(t);
        CHECK(a.join_saved && !a.start_ap);
        ev(GWE_JOIN_FAIL, 1);
        CHECK(!a.join_saved && f.state == GWP_STA_RETRY);
        ++i;
    }
    CHECK(i == 8 && t - lost == 247000u);
    quiet_at(lost + OFFLINE_AP_DELAY_MS - 1);
    CHECK(f.state == GWP_STA_RETRY);
    at(lost + OFFLINE_AP_DELAY_MS);
    CHECK(a.start_ap && f.state == GWP_AP_FALLBACK && !a.join_saved);

    /* Rejoin during retry resets the backoff. */
    go_online(0);
    now = lost;
    ev(GWE_LINK_LOST, 0);
    at(lost + backoff[0]);
    CHECK(a.join_saved);
    ev(GWE_JOIN_FAIL, 1);
    at(lost + backoff[0] + backoff[1]);
    CHECK(a.join_saved);
    ev(GWE_JOIN_FAIL, 1);
    CHECK(f.retry_step == 3);
    at(lost + backoff[0] + backoff[1] + backoff[2]);
    ev(GWE_JOIN_OK, 0);
    CHECK(f.state == GWP_ONLINE && !any());
    now = lost + 50000;
    ev(GWE_LINK_LOST, 0);
    CHECK(a.wake_in_ms == backoff[0]);
    ev(GWE_LINK_LOST, 0);              /* duplicate */
    CHECK(f.offline_at == lost + 50000);

    /* A join in flight at the 300 s mark delays the AP until it ends. */
    go_online(0);
    now = lost;
    ev(GWE_LINK_LOST, 0);
    now = lost + OFFLINE_AP_DELAY_MS - 1;
    f.join_at = now;                   /* next attempt starts 1 ms before */
    ev(GWE_TICK, 0);
    CHECK(a.join_saved);
    quiet_at(lost + OFFLINE_AP_DELAY_MS);
    quiet_at(lost + OFFLINE_AP_DELAY_MS + 15000);
    ev(GWE_JOIN_FAIL, 1);
    CHECK(a.start_ap && f.state == GWP_AP_FALLBACK);
    go_online(0);
    now = lost;
    ev(GWE_LINK_LOST, 0);
    now = lost + OFFLINE_AP_DELAY_MS - 1;
    f.join_at = now;
    ev(GWE_TICK, 0);
    now += 15000;
    ev(GWE_JOIN_OK, 0);
    CHECK(f.state == GWP_ONLINE && !a.start_ap);
}

static void fallback(void)
{
    uint32_t t = enter_fallback(), u;
    int stops = 0;

    at(t);
    CHECK(!any() && a.wake_in_ms == GW_PROV_LED_FAIL_MS);
    quiet_at(t + GW_PROV_LED_FAIL_MS);
    CHECK(a.wake_in_ms == FALLBACK_RETRY_MS - GW_PROV_LED_FAIL_MS);
    CHECK(a.led_pattern == GW_LED_AP_FALLBACK);
    quiet_at(t + FALLBACK_RETRY_MS - 1);
    at(t + FALLBACK_RETRY_MS);
    CHECK(a.join_saved && f.boot_attempts == BOOT_JOIN_ATTEMPTS);
    now = t + 65000;
    ev(GWE_JOIN_FAIL, 1);
    CHECK(f.state == GWP_AP_FALLBACK && !any());
    quiet_at(t + 65000 + FALLBACK_RETRY_MS - 1);
    at(t + 65000 + FALLBACK_RETRY_MS);
    CHECK(a.join_saved);
    ev(GWE_JOIN_FAIL, 1);
    u = now;
    /* A phone on the AP suspends background joins. */
    now = u + 5000;
    ev(GWE_AP_ASSOC, 0);
    CHECK(!any());
    quiet_at(u + FALLBACK_RETRY_MS);
    quiet_at(u + 5u * FALLBACK_RETRY_MS);
    now = u + 5u * FALLBACK_RETRY_MS + 1;
    ev(GWE_AP_DISASSOC, 0);
    CHECK(a.join_saved);              /* overdue: joins right away */
    ev(GWE_JOIN_FAIL, 1);
    u = now;
    /* HTTP activity suspends them for AP_CLIENT_QUIET_MS. */
    now = u + 1000;
    ev(GWE_HTTP_ACTIVITY, 0);
    quiet_at(u + FALLBACK_RETRY_MS);
    quiet_at(u + 1000 + AP_CLIENT_QUIET_MS - 1);
    at(u + 1000 + AP_CLIENT_QUIET_MS);
    CHECK(a.join_saved);
    /* Success keeps the AP for AP_CLOSE_GRACE_MS, then closes it. */
    ev(GWE_JOIN_OK, 0);
    u = now;
    CHECK(f.online && f.state == GWP_AP_FALLBACK && a.led_pattern == GW_LED_AP_ONLINE);
    CHECK(a.wake_in_ms == AP_CLOSE_GRACE_MS);
    quiet_at(u + AP_CLOSE_GRACE_MS - 1);
    at(u + AP_CLOSE_GRACE_MS);
    CHECK(a.stop_ap && f.state == GWP_ONLINE && !f.ap_active);

    /* With a phone associated the AP stays until it leaves. */
    t = enter_fallback();
    now = t + 1;
    ev(GWE_AP_ASSOC, 0);
    ev(GWE_AP_ASSOC, 0);
    now = t + 2;
    f.join_at = now;
    ev(GWE_TICK, 0);
    CHECK(!a.join_saved);
    ev(GWE_AP_DISASSOC, 0);
    CHECK(!a.join_saved && f.associations == 1);
    ev(GWE_AP_DISASSOC, 0);
    CHECK(a.join_saved);
    ev(GWE_JOIN_OK, 0);
    ev(GWE_AP_ASSOC, 0);
    quiet_at(now + 10u * AP_CLOSE_GRACE_MS);
    ev(GWE_AP_DISASSOC, 0);
    CHECK(a.stop_ap && f.state == GWP_ONLINE);
    ev(GWE_AP_DISASSOC, 0);            /* AP gone: ignored */
    CHECK(!any() && f.associations == 0);

    /* Link lost during the grace: AP stays, background joins resume. */
    t = enter_fallback();
    at(t + FALLBACK_RETRY_MS);
    ev(GWE_JOIN_OK, 0);
    now += 10000;
    ev(GWE_LINK_LOST, 0);
    CHECK(!f.online && f.state == GWP_AP_FALLBACK && a.wake_in_ms == FALLBACK_RETRY_MS);
    quiet_at(now + AP_CLOSE_GRACE_MS);

    /* The fallback AP never idle-times out, whatever the joins do. */
    t = enter_fallback();
    for (u = t; u < t + 4u * AP_IDLE_TIMEOUT_MS; u += 1000) {
        at(u);
        stops += a.stop_ap;
        if (a.join_saved)
            ev(GWE_JOIN_FAIL, 1);
    }
    CHECK(stops == 0 && f.state == GWP_AP_FALLBACK);

    /* Short press closes the fallback AP; it returns after another 300 s. */
    now += 1;
    ev(GWE_BUTTON_SHORT, 0);
    t = now;
    CHECK(a.stop_ap && f.state == GWP_STA_RETRY && f.offline_at == t);
    for (u = t + 1000; u < t + OFFLINE_AP_DELAY_MS; u += 1000) {
        at(u);
        CHECK(!a.start_ap);
        if (a.join_saved)
            ev(GWE_JOIN_FAIL, 1);
    }
    at(t + OFFLINE_AP_DELAY_MS);
    CHECK(a.start_ap && f.state == GWP_AP_FALLBACK);
}

static void button_ap(void)
{
    uint32_t s;

    go_online(0);
    now = 10000;
    ev(GWE_BUTTON_SHORT, 0);
    CHECK(a.start_ap && a.scan && !a.stop_ap && !a.open_ap);
    CHECK(f.state == GWP_AP_SETUP && f.ap_reason == GW_AP_BUTTON && f.online);
    CHECK(a.led_pattern == GW_LED_AP_ONLINE);
    ev(GWE_BUTTON_SHORT, 0);
    CHECK(a.stop_ap && f.state == GWP_ONLINE);

    /* Idle timeout exactly at 600 s. */
    s = 20000;
    now = s;
    ev(GWE_BUTTON_SHORT, 0);
    quiet_at(s + AP_IDLE_TIMEOUT_MS - 1);
    at(s + AP_IDLE_TIMEOUT_MS);
    CHECK(a.stop_ap && f.state == GWP_ONLINE);
    /* HTTP activity restarts the idle timer. */
    s = 1000000;
    now = s;
    ev(GWE_BUTTON_SHORT, 0);
    now = s + 300000;
    ev(GWE_HTTP_ACTIVITY, 0);
    quiet_at(s + 300000 + AP_IDLE_TIMEOUT_MS - 1);
    at(s + 300000 + AP_IDLE_TIMEOUT_MS);
    CHECK(a.stop_ap);
    /* An associated phone prevents the timeout; leaving restarts it. */
    s = 3000000;
    now = s;
    ev(GWE_BUTTON_SHORT, 0);
    ev(GWE_AP_ASSOC, 0);
    quiet_at(s + 5u * AP_IDLE_TIMEOUT_MS);
    now = s + 5u * AP_IDLE_TIMEOUT_MS + 7;
    ev(GWE_AP_DISASSOC, 0);
    quiet_at(now + AP_IDLE_TIMEOUT_MS - 1);
    at(now + 1);
    CHECK(a.stop_ap);

    /* Review S8: link lost while the button AP is up: rejoin with the
     * STA_RETRY backoff (2 s, 5 s, ...) while the AP stays open. */
    s = 9000000;
    now = s;
    ev(GWE_BUTTON_SHORT, 0);
    now = s + 1000;
    ev(GWE_LINK_LOST, 0);
    CHECK(!any() && f.state == GWP_AP_SETUP && a.led_pattern == GW_LED_AP_SETUP);
    CHECK(a.wake_in_ms == 2000u);
    quiet_at(s + 1000 + 1999);
    at(s + 1000 + 2000);
    CHECK(a.join_saved && !a.stop_ap && f.state == GWP_AP_SETUP && f.ap_active);
    now = s + 4000;
    ev(GWE_JOIN_FAIL, 3);
    CHECK(!any() && f.state == GWP_AP_SETUP);
    at(s + 4000 + 5000);
    CHECK(a.join_saved);
    now = s + 10000;
    ev(GWE_JOIN_OK, 0);
    /* Back online within seconds; the AP stays open for the user. */
    CHECK(f.online && f.state == GWP_AP_SETUP && f.ap_active && !any());
    CHECK(a.led_pattern == GW_LED_AP_ONLINE);

    /* A phone on the AP (or recent portal use) suspends the rejoins; the
     * fallback still follows after 300 s offline. */
    s = 12000000;
    go_online(s);
    now = s + 10000;
    ev(GWE_BUTTON_SHORT, 0);
    ev(GWE_AP_ASSOC, 0);
    now = s + 11000;
    ev(GWE_LINK_LOST, 0);
    quiet_at(s + 11000 + OFFLINE_AP_DELAY_MS - 1);
    CHECK(f.state == GWP_AP_SETUP);
    at(s + 11000 + OFFLINE_AP_DELAY_MS);
    CHECK(!a.start_ap && f.state == GWP_AP_FALLBACK && f.ap_reason == GW_AP_FALLBACK);

    /* Button AP closed by idle while offline goes to STA_RETRY. */
    go_online(0);
    now = 10000;
    ev(GWE_BUTTON_SHORT, 0);
    now = 10000 + AP_IDLE_TIMEOUT_MS - 100;
    ev(GWE_LINK_LOST, 0);
    at(10000 + AP_IDLE_TIMEOUT_MS);
    CHECK(a.stop_ap && f.state == GWP_STA_RETRY);
}

static void open_setup(void)
{
    reset(0, 0);
    now = BOOT_BUTTON_WINDOW_MS;
    ev(GWE_BOOT_DONE, 0);
    at(now);
}

/* GWE_BUTTON_OTA is run by the manager glue: no FSM action or state change. */
static void button_ota(void)
{
    struct gw_prov_fsm before;

    go_online(0);
    now = 60000;
    memcpy(&before, &f, sizeof(f));
    ev(GWE_BUTTON_OTA, 0);
    CHECK(!any() && f.state == GWP_ONLINE && a.led_pattern == GW_LED_ONLINE);
    CHECK(memcmp(&before, &f, sizeof(f)) == 0);
    open_setup();
    memcpy(&before, &f, sizeof(f));
    ev(GWE_BUTTON_OTA, 0);
    CHECK(!any() && f.state == GWP_AP_SETUP && memcmp(&before, &f, sizeof(f)) == 0);
    reset(1, 0);
    now = 100;
    ev(GWE_BUTTON_OTA, 0);
    CHECK(!any() && f.state == GWP_BOOT);
}

static void save_commit(void)
{
    static const enum gw_prov_event all[] = {
        GWE_TICK, GWE_BOOT_DONE, GWE_BUTTON_SHORT, GWE_BUTTON_HOLD_BOOT3,
        GWE_BUTTON_HOLD_BOOT10, GWE_BUTTON_FORGET, GWE_JOIN_OK, GWE_JOIN_FAIL,
        GWE_LINK_LOST, GWE_AP_ASSOC, GWE_AP_DISASSOC, GWE_HTTP_ACTIVITY, GWE_SAVE,
        GWE_FINISH, GWE_RESCAN, GWE_COMMIT_OK, GWE_COMMIT_FAIL, GWE_AP_FAIL,
        GWE_STORE_FAIL, GWE_BUTTON_OTA, GWE_AP_STATIONS
    };
    uint32_t t;
    size_t i;
    unsigned n;

    open_setup();
    now = 10000;
    ev(GWE_SAVE, 0);
    CHECK(a.join_trial && f.state == GWP_TRIAL_JOIN && a.led_pattern == GW_LED_TRIAL);
    ev(GWE_SAVE, 0);
    ev(GWE_RESCAN, 0);
    ev(GWE_BUTTON_SHORT, 0);
    ev(GWE_FINISH, 0);
    ev(GWE_HTTP_ACTIVITY, 0);
    CHECK(!any() && f.state == GWP_TRIAL_JOIN);
    now = 30000;
    ev(GWE_JOIN_OK, 0);
    CHECK(a.commit && f.state == GWP_TRIAL_JOIN && f.commit_pending);
    quiet_at(30050);
    ev(GWE_LINK_LOST, 0);
    ev(GWE_FINISH, 0);
    CHECK(!any() && f.commit_pending);
    now = 30100;
    ev(GWE_COMMIT_OK, 0);
    CHECK(f.state == GWP_COMMIT_WAIT && f.have_record && a.led_pattern == GW_LED_COMMIT);
    CHECK(a.wake_in_ms == COMMIT_SHOW_MS && !any());
    CHECK(gw_prov_fsm_commit_seconds(&f, now) == 45);
    CHECK(gw_prov_fsm_commit_seconds(&f, now + 999) == 45);
    CHECK(gw_prov_fsm_commit_seconds(&f, now + 1000) == 44);
    CHECK(gw_prov_fsm_commit_seconds(&f, now + COMMIT_SHOW_MS - 1) == 1);
    CHECK(gw_prov_fsm_commit_seconds(&f, now + COMMIT_SHOW_MS) == 0);
    CHECK(gw_prov_fsm_commit_seconds(NULL, now) == 0);
    quiet_at(30100 + COMMIT_SHOW_MS - 1);
    at(30100 + COMMIT_SHOW_MS);
    CHECK(a.reboot && !a.erase && f.state == GWP_REBOOT);
    /* After REBOOT nothing else is emitted (ev() asserts it). */
    for (i = 0; i < sizeof(all) / sizeof(all[0]); ++i)
        ev(all[i], 1);
    CHECK(f.state == GWP_REBOOT);

    /* Finish reboots at once; finish elsewhere does nothing. */
    open_setup();
    ev(GWE_FINISH, 0);
    CHECK(!any());
    ev(GWE_SAVE, 0);
    ev(GWE_JOIN_OK, 0);
    ev(GWE_COMMIT_OK, 0);
    ev(GWE_FINISH, 0);
    CHECK(a.reboot);

    /* Failed trial: reason kept, LED, 10 s between saves. */
    open_setup();
    now = 10000;
    ev(GWE_SAVE, 0);
    now = 12000;
    ev(GWE_JOIN_FAIL, 3);
    CHECK(f.state == GWP_AP_SETUP && f.last_error == 3 && f.failures == 1);
    CHECK(a.led_pattern == GW_LED_JOIN_FAILED && !any());
    quiet_at(12000 + GW_PROV_LED_FAIL_MS - 1);
    CHECK(a.led_pattern == GW_LED_JOIN_FAILED);
    quiet_at(12000 + GW_PROV_LED_FAIL_MS);
    CHECK(a.led_pattern == GW_LED_AP_SETUP);
    now = 10000 + SAVE_MIN_GAP_MS - 1;
    ev(GWE_SAVE, 0);
    CHECK(!a.join_trial);
    now = 10000 + SAVE_MIN_GAP_MS;
    ev(GWE_SAVE, 0);
    CHECK(a.join_trial && f.last_error == 0);
    ev(GWE_JOIN_FAIL, 1);
    CHECK(f.failures == 2 && !f.locked);

    /* Lockout after 5 consecutive failures, for exactly 60 s. */
    for (n = 3, t = now; n <= SAVE_LOCKOUT_FAILURES; ++n) {
        t += SAVE_MIN_GAP_MS;
        now = t;
        ev(GWE_SAVE, 0);
        CHECK(a.join_trial);
        ev(GWE_JOIN_FAIL, 3);
        CHECK(f.failures == n && f.locked == (n == SAVE_LOCKOUT_FAILURES));
    }
    CHECK(gw_prov_fsm_lock_seconds(&f, t) == 60 && gw_prov_fsm_lock_seconds(&f, t + 59001) == 1);
    now = t + SAVE_LOCKOUT_MS - 1;
    ev(GWE_SAVE, 0);
    CHECK(!a.join_trial && f.locked);
    now = t + SAVE_LOCKOUT_MS;
    ev(GWE_SAVE, 0);
    CHECK(a.join_trial && f.failures == 0 && !f.locked);
    CHECK(gw_prov_fsm_lock_seconds(&f, now) == 0 && gw_prov_fsm_lock_seconds(NULL, 0) == 0);
    ev(GWE_JOIN_OK, 0);
    ev(GWE_COMMIT_FAIL, 9);
    CHECK(f.state == GWP_AP_SETUP && f.store_error && a.led_pattern == GW_LED_ERROR);
    CHECK(f.failures == 1 && f.last_error == 9 && !f.online);

    /* Saves only from the AP states, and never during a join. */
    go_online(0);
    ev(GWE_SAVE, 0);
    CHECK(!any());
    open_setup();
    CHECK(!f.have_record);
    t = enter_fallback();
    at(t + FALLBACK_RETRY_MS);
    CHECK(a.join_saved);
    ev(GWE_SAVE, 0);
    CHECK(!a.join_trial);
    ev(GWE_JOIN_FAIL, 1);
    ev(GWE_SAVE, 0);
    CHECK(a.join_trial && f.before_trial == GWP_AP_FALLBACK);
    now += 20000;
    ev(GWE_JOIN_FAIL, 3);
    CHECK(f.state == GWP_AP_FALLBACK && a.wake_in_ms == GW_PROV_LED_FAIL_MS);
    quiet_at(now + FALLBACK_RETRY_MS - 1);
    at(now + 1);
    CHECK(a.join_saved);

    /* Trial from the button AP while online restores the old network. */
    go_online(0);
    now = 10000;
    ev(GWE_BUTTON_SHORT, 0);
    ev(GWE_SAVE, 0);
    CHECK(a.join_trial && !f.online);
    now = 40000;
    ev(GWE_JOIN_FAIL, 3);
    CHECK(a.join_saved && f.state == GWP_AP_SETUP);
    now = 45000;
    ev(GWE_JOIN_OK, 0);
    CHECK(f.online && f.last_error == 3 && f.state == GWP_AP_SETUP);
    quiet_at(46000);
    CHECK(a.led_pattern == GW_LED_AP_ONLINE);
    /* A failed restore leaves the AP up and offline. */
    now = 60000;
    ev(GWE_SAVE, 0);
    now = 70000;
    ev(GWE_JOIN_FAIL, 2);
    CHECK(a.join_saved);
    ev(GWE_JOIN_FAIL, 1);
    CHECK(!f.online && f.state == GWP_AP_SETUP && f.last_error == 2);
}

static void forget_apfail(void)
{
    int scenario;

    for (scenario = 0; scenario < 8; ++scenario) {
        switch (scenario) {
        case 0: reset(1, 0); break;
        case 1: reset(1, 0); now = 5000; ev(GWE_BOOT_DONE, 0); break;       /* joining */
        case 2: go_online(0); break;
        case 3: go_online(0); ev(GWE_LINK_LOST, 0); break;
        case 4: open_setup(); break;
        case 5: enter_fallback(); break;
        case 6: open_setup(); ev(GWE_SAVE, 0); break;                       /* trial */
        default: open_setup(); ev(GWE_SAVE, 0); ev(GWE_JOIN_OK, 0); ev(GWE_COMMIT_OK, 0); break;
        }
        ev(GWE_BUTTON_FORGET, 0);
        CHECK(a.erase && a.reboot && f.state == GWP_REBOOT);
    }

    /* AP start failures. */
    go_online(0);
    now = 10000;
    ev(GWE_BUTTON_SHORT, 0);
    ev(GWE_AP_FAIL, 0);
    CHECK(a.stop_ap && f.state == GWP_ONLINE && a.led_pattern == GW_LED_ERROR);
    ev(GWE_AP_FAIL, 0);
    CHECK(!any());
    ev(GWE_BUTTON_SHORT, 0);
    CHECK(a.start_ap && a.led_pattern == GW_LED_AP_ONLINE);

    open_setup();
    now = 9000;
    ev(GWE_AP_FAIL, 0);
    CHECK(a.stop_ap && f.state == GWP_AP_SETUP && !f.ap_active && a.led_pattern == GW_LED_ERROR);
    quiet_at(9000);
    CHECK(a.wake_in_ms == FALLBACK_RETRY_MS);
    quiet_at(9000 + FALLBACK_RETRY_MS - 1);
    at(9000 + FALLBACK_RETRY_MS);
    CHECK(a.start_ap && f.ap_reason == GW_AP_NOCREDS && a.led_pattern == GW_LED_AP_SETUP);
    now += 10;
    ev(GWE_AP_FAIL, 0);
    ev(GWE_SAVE, 0);                  /* no AP: refused */
    CHECK(!a.join_trial);
    ev(GWE_BUTTON_SHORT, 0);          /* button retries at once */
    CHECK(a.start_ap);

    enter_fallback();
    now += 10;
    ev(GWE_AP_FAIL, 0);
    CHECK(a.stop_ap && f.state == GWP_STA_RETRY && f.offline_at == now);
    CHECK(f.join_at == now + FALLBACK_RETRY_MS);

    reset(1, 0);
    now = FORCE_AP_HOLD_MS;
    ev(GWE_BUTTON_HOLD_BOOT3, 0);
    ev(GWE_AP_FAIL, 0);
    CHECK(a.stop_ap && f.state == GWP_STA_JOIN);
    at(now);
    CHECK(a.join_saved);

    /* AP failure during a trial or commit does not abort it. */
    open_setup();
    ev(GWE_SAVE, 0);
    ev(GWE_AP_FAIL, 0);
    CHECK(!any() && f.state == GWP_TRIAL_JOIN && a.led_pattern == GW_LED_ERROR);
    ev(GWE_JOIN_OK, 0);
    CHECK(a.commit);
    ev(GWE_AP_FAIL, 0);
    CHECK(!any() && f.commit_pending);
    ev(GWE_COMMIT_OK, 0);
    CHECK(f.state == GWP_COMMIT_WAIT && f.ap_active);
    ev(GWE_AP_FAIL, 0);
    CHECK(!any() && f.state == GWP_COMMIT_WAIT);
    at(now + COMMIT_SHOW_MS);
    CHECK(a.reboot);

    reset(1, 0);
    now += 100;
    ev(GWE_STORE_FAIL, 4);
    CHECK(f.store_error && f.last_error == 4 && !any() && a.led_pattern == GW_LED_ERROR);
}

static void toggle_pending(void)
{
    reset(1, 0);
    now = 5000;
    ev(GWE_BOOT_DONE, 0);
    ev(GWE_BUTTON_SHORT, 0);
    CHECK(!any() && f.toggle_pending);
    now = 9000;
    ev(GWE_JOIN_OK, 0);
    CHECK(f.online && a.start_ap && f.ap_reason == GW_AP_BUTTON && !f.toggle_pending);

    reset(1, 0);
    now = 5000;
    ev(GWE_BOOT_DONE, 0);
    ev(GWE_BUTTON_SHORT, 0);
    ev(GWE_BUTTON_SHORT, 0);
    ev(GWE_JOIN_OK, 0);
    CHECK(!any() && f.state == GWP_ONLINE);
}

static void clock_wrap(void)
{
    const uint32_t base = UINT32_MAX - 7000u;

    go_online(base);
    now = UINT32_MAX - 1000u;
    ev(GWE_LINK_LOST, 0);
    quiet_at(UINT32_MAX - 1000u + backoff[0] - 1);   /* wraps to 998 */
    at(UINT32_MAX - 1000u + backoff[0]);
    CHECK(a.join_saved && now == 999u);
    ev(GWE_JOIN_FAIL, 1);
    f.join_at = now + 400000u;                       /* keep joins out of the way */
    quiet_at(UINT32_MAX - 1000u + OFFLINE_AP_DELAY_MS - 1);
    at(UINT32_MAX - 1000u + OFFLINE_AP_DELAY_MS);
    CHECK(a.start_ap && f.state == GWP_AP_FALLBACK);
}

static uint32_t rnd(uint32_t *s)
{
    *s ^= *s << 13;
    *s ^= *s >> 17;
    *s ^= *s << 5;
    return *s;
}

/* Random event storm: invariants and the in-flight rule hold everywhere. */
/* Review S7: the polled station count repairs a count frozen by a lost or
 * duplicated ASSOC/DISASSOC event. */
static void station_poll(void)
{
    uint32_t t = enter_fallback();

    now = t + 1;
    ev(GWE_AP_ASSOC, 0);
    ev(GWE_AP_ASSOC, 0);            /* duplicate: count 2, one phone */
    ev(GWE_AP_DISASSOC, 0);
    CHECK(f.associations == 1);
    now = t + 2;
    f.join_at = now;
    ev(GWE_TICK, 0);
    CHECK(!a.join_saved);           /* frozen: no rejoin while "associated" */
    quiet_at(t + 10u * FALLBACK_RETRY_MS);
    now = t + 10u * FALLBACK_RETRY_MS + 1;
    ev(GWE_AP_STATIONS, 0);         /* the poll says nobody is there */
    CHECK(f.associations == 0 && a.join_saved && f.state == GWP_AP_FALLBACK);
    ev(GWE_JOIN_FAIL, 1);
    /* The poll also counts a phone whose ASSOC event was lost. */
    now += 1000;
    ev(GWE_AP_STATIONS, 1);
    CHECK(f.associations == 1);
    f.join_at = now;
    ev(GWE_TICK, 0);
    CHECK(!a.join_saved);
    ev(GWE_AP_STATIONS, 300);
    CHECK(f.associations == UINT8_MAX);
    ev(GWE_AP_STATIONS, 0);
    CHECK(a.join_saved);
    /* Without an AP the poll changes nothing. */
    go_online(0);
    ev(GWE_AP_STATIONS, 3);
    CHECK(f.associations == 0 && !any() && f.state == GWP_ONLINE);
    /* Button AP: a stale count no longer suspends the idle timeout. */
    go_online(0);
    now = 20000;
    ev(GWE_BUTTON_SHORT, 0);
    ev(GWE_AP_ASSOC, 0);
    quiet_at(20000 + 3u * AP_IDLE_TIMEOUT_MS);
    now = 20000 + 3u * AP_IDLE_TIMEOUT_MS + 1;
    ev(GWE_AP_STATIONS, 0);
    CHECK(a.stop_ap && f.state == GWP_ONLINE);
}

/* Review S9: the setup AP follows the STA channel or is refused. */
static void ap_channel(void)
{
    int c;

    CHECK(gw_prov_ap_channel(0, 0) == 1);
    CHECK(gw_prov_ap_channel(0, 44) == 1);
    CHECK(gw_prov_ap_channel(0, 120) == 1);
    for (c = 1; c <= 13; ++c)
        CHECK(gw_prov_ap_channel(1, c) == c);
    CHECK(gw_prov_ap_channel(1, 14) == -1);
    CHECK(gw_prov_ap_channel(1, 0) == -1);
    CHECK(gw_prov_ap_channel(1, -1) == -1);
    for (c = 36; c <= 48; c += 4)
        CHECK(gw_prov_ap_channel(1, c) == c);
    CHECK(gw_prov_ap_channel(1, 38) == -1);
    CHECK(gw_prov_ap_channel(1, 52) == -1);   /* DFS */
    CHECK(gw_prov_ap_channel(1, 100) == -1);  /* DFS */
    CHECK(gw_prov_ap_channel(1, 149) == -1);
    CHECK(gw_prov_ap_channel(1, 165) == -1);
}


/* tyzb1-v1.0 test hooks. POST /ap/open and /ap/close run exactly the
 * short-press path when it would open or close the AP: same state, same
 * actions as GWE_BUTTON_SHORT. Otherwise (join in flight, already in the
 * wanted AP state, NOCREDS AP) nothing at all, not even a deferred toggle. */
static void same_as_short_press(enum gw_prov_event test)
{
    struct gw_prov_fsm by_test = f, by_button = f;
    struct gw_prov_actions a_test, a_button;

    gw_prov_fsm_event(&by_test, test, 0, now, &a_test);
    gw_prov_fsm_event(&by_button, GWE_BUTTON_SHORT, 0, now, &a_button);
    CHECK(memcmp(&by_test, &by_button, sizeof(by_test)) == 0);
    CHECK(memcmp(&a_test, &a_button, sizeof(a_test)) == 0);
}

static void test_ap_hooks(void)
{
    uint32_t t;

    /* Online: open = short press (button AP, LED, scan), close likewise. */
    go_online(0);
    now = 10000;
    same_as_short_press(GWE_TEST_AP_OPEN);
    ev(GWE_TEST_AP_OPEN, 0);
    CHECK(a.start_ap && a.scan && !a.open_ap && f.state == GWP_AP_SETUP);
    CHECK(f.ap_reason == GW_AP_BUTTON && f.online && a.led_pattern == GW_LED_AP_ONLINE);
    /* Repeated open: the AP stays as it is (a short press would close it). */
    now = 11000;
    ev(GWE_TEST_AP_OPEN, 0);
    CHECK(!any() && f.state == GWP_AP_SETUP && f.ap_active);
    same_as_short_press(GWE_TEST_AP_CLOSE);
    ev(GWE_TEST_AP_CLOSE, 0);
    CHECK(a.stop_ap && f.state == GWP_ONLINE && !f.ap_active);
    ev(GWE_TEST_AP_CLOSE, 0);
    CHECK(!any() && f.state == GWP_ONLINE);
    /* The idle timeout applies as after a press. */
    now = 20000;
    ev(GWE_TEST_AP_OPEN, 0);
    quiet_at(20000 + AP_IDLE_TIMEOUT_MS - 1);
    at(20000 + AP_IDLE_TIMEOUT_MS);
    CHECK(a.stop_ap && f.state == GWP_ONLINE);

    /* Join in flight: refused, and unlike a press no toggle is queued. */
    reset(1, 0);
    now = BOOT_BUTTON_WINDOW_MS;
    ev(GWE_BOOT_DONE, 0);
    CHECK(f.join_in_flight);
    ev(GWE_TEST_AP_OPEN, 0);
    CHECK(!any() && !f.toggle_pending && !f.ap_active);
    ev(GWE_TEST_AP_CLOSE, 0);
    CHECK(!any() && !f.toggle_pending);
    ev(GWE_JOIN_OK, 0);
    CHECK(f.state == GWP_ONLINE && !any());

    /* Before the boot decision: nothing. */
    reset(1, 0);
    ev(GWE_TEST_AP_OPEN, 0);
    CHECK(!any() && f.state == GWP_BOOT);

    /* No credentials: the open AP is the only way in, never closed. */
    open_setup();
    CHECK(f.ap_active && f.ap_reason == GW_AP_NOCREDS);
    ev(GWE_TEST_AP_CLOSE, 0);
    CHECK(!any() && f.ap_active);
    ev(GWE_TEST_AP_OPEN, 0);
    CHECK(!any() && f.ap_active);

    /* Fallback AP: close = short press (offline timer restarts). */
    t = enter_fallback();
    now = t + 1000;
    same_as_short_press(GWE_TEST_AP_CLOSE);
    ev(GWE_TEST_AP_CLOSE, 0);
    CHECK(a.stop_ap && !f.ap_active && f.state == GWP_STA_RETRY && f.offline_at == t + 1000);
    /* Offline in STA_RETRY: open gives the button AP (review S8 path). */
    now = t + 2000;
    same_as_short_press(GWE_TEST_AP_OPEN);
    ev(GWE_TEST_AP_OPEN, 0);
    CHECK(a.start_ap && f.state == GWP_AP_SETUP && f.ap_reason == GW_AP_BUTTON && !f.online);
}

/* POST /wifi/drop-test: simulated link loss, then the ordinary recovery. */
static void drop_test(void)
{
    uint32_t s, t;

    /* Online without the AP: drop -> STA_RETRY -> rejoin after 2 s. */
    go_online(0);
    now = 30000;
    ev(GWE_TEST_DROP, 0);
    CHECK(a.drop_sta && f.state == GWP_ONLINE && f.online);
    CHECK(gw_prov_fsm_next_join_ms(&f, now) == GW_PROV_NO_WAKE);
    /* The glue disconnects GW_PROV_TEST_DROP_DELAY_MS later and feeds the
     * same event as a real loss. */
    now = 30000 + GW_PROV_TEST_DROP_DELAY_MS;
    ev(GWE_LINK_LOST, 0);
    CHECK(f.state == GWP_STA_RETRY && !f.online && a.wake_in_ms == backoff[0]);
    CHECK(gw_prov_fsm_next_join_ms(&f, now) == backoff[0]);
    CHECK(gw_prov_fsm_next_join_ms(&f, now + 500) == backoff[0] - 500);
    t = now + backoff[0];
    quiet_at(t - 1);
    at(t);
    CHECK(a.join_saved && f.join_in_flight);
    CHECK(gw_prov_fsm_next_join_ms(&f, now) == GW_PROV_NO_WAKE);
    ev(GWE_JOIN_OK, 0);
    CHECK(f.state == GWP_ONLINE && f.online && !any());

    /* Button AP open, STA dropped: the AP stays up, rejoins follow the
     * backoff 2 s, 5 s, 10 s until one succeeds. */
    s = 100000;
    go_online(s);
    now = s + 1000;
    ev(GWE_TEST_AP_OPEN, 0);
    CHECK(a.start_ap && f.ap_reason == GW_AP_BUTTON);
    now = s + 2000;
    ev(GWE_TEST_DROP, 0);
    CHECK(a.drop_sta && !a.stop_ap && f.state == GWP_AP_SETUP);
    now = s + 3000;
    ev(GWE_LINK_LOST, 0);
    CHECK(!any() && f.state == GWP_AP_SETUP && f.ap_active && !f.online);
    CHECK(a.wake_in_ms == backoff[0] && gw_prov_fsm_next_join_ms(&f, now) == backoff[0]);
    t = s + 3000 + backoff[0];
    quiet_at(t - 1);
    at(t);
    CHECK(a.join_saved && !a.stop_ap && f.ap_active);
    now = t + 3000;
    ev(GWE_JOIN_FAIL, 3);
    CHECK(f.state == GWP_AP_SETUP && f.ap_active);
    CHECK(gw_prov_fsm_next_join_ms(&f, now) == backoff[1]);
    t = now + backoff[1];
    quiet_at(t - 1);
    at(t);
    CHECK(a.join_saved);
    now = t + 3000;
    ev(GWE_JOIN_FAIL, 3);
    CHECK(gw_prov_fsm_next_join_ms(&f, now) == backoff[2]);
    t = now + backoff[2];
    at(t);
    CHECK(a.join_saved);
    now = t + 4000;
    ev(GWE_JOIN_OK, 0);
    CHECK(f.online && f.state == GWP_AP_SETUP && f.ap_active && !any());
    CHECK(gw_prov_fsm_next_join_ms(&f, now) == GW_PROV_NO_WAKE);
    /* A second drop works the same way. */
    ev(GWE_TEST_DROP, 0);
    CHECK(a.drop_sta);
    /* A timer due in the same call wins: the idle close happens, the drop
     * is refused (no disconnect mixed with an AP stop). */
    s = 200000;
    go_online(s);
    now = s + 1000;
    ev(GWE_TEST_AP_OPEN, 0);
    now = s + 1000 + AP_IDLE_TIMEOUT_MS;
    ev(GWE_TEST_DROP, 0);
    CHECK(a.stop_ap && !a.drop_sta && f.state == GWP_ONLINE);

    /* A phone on the AP suspends the rejoins (the user is in the portal):
     * no join is scheduled; it resumes when the phone leaves. */
    s = 400000;
    go_online(s);
    now = s + 1000;
    ev(GWE_TEST_AP_OPEN, 0);
    ev(GWE_AP_ASSOC, 0);
    ev(GWE_TEST_DROP, 0);
    CHECK(a.drop_sta);
    now = s + 2000;
    ev(GWE_LINK_LOST, 0);
    CHECK(gw_prov_fsm_next_join_ms(&f, now) == GW_PROV_NO_WAKE);
    quiet_at(s + 60000);
    now = s + 61000;
    ev(GWE_AP_DISASSOC, 0);
    CHECK(gw_prov_fsm_next_join_ms(&f, now) == 0 || a.join_saved);

    /* Refused: offline, join in flight, fallback AP, no-credentials AP,
     * button AP while offline, before boot, during a trial. */
    t = enter_fallback();
    now = t + 1;
    ev(GWE_TEST_DROP, 0);
    CHECK(!any());
    reset(1, 0);
    ev(GWE_TEST_DROP, 0);
    CHECK(!any());
    now = BOOT_BUTTON_WINDOW_MS;
    ev(GWE_BOOT_DONE, 0);
    ev(GWE_TEST_DROP, 0);
    CHECK(!a.drop_sta && f.join_in_flight);
    open_setup();
    ev(GWE_TEST_DROP, 0);
    CHECK(!any());
    go_online(0);
    now = 1000;
    ev(GWE_LINK_LOST, 0);
    CHECK(f.state == GWP_STA_RETRY);
    ev(GWE_TEST_DROP, 0);
    CHECK(!any());
    now = 1500;
    ev(GWE_TEST_AP_OPEN, 0);
    CHECK(f.state == GWP_AP_SETUP && !f.online);
    ev(GWE_TEST_DROP, 0);
    CHECK(!any());
    /* No record (online is impossible without one, but the guard holds). */
    go_online(0);
    f.have_record = 0;
    ev(GWE_TEST_DROP, 0);
    CHECK(!a.drop_sta);
    go_online(0);
    f.commit_pending = 1;
    ev(GWE_TEST_DROP, 0);
    CHECK(!a.drop_sta);
}

/* GET /wifi text and helpers; setup AP channel with the STA on 2.4 and
 * 5 GHz (the AP shares the STA radio channel). */
static void wifi_view(void)
{
    struct gw_wifi_view v;
    char out[256];
    int n;

    CHECK(strcmp(gw_prov_band_name(1), "2.4GHz") == 0);
    CHECK(strcmp(gw_prov_band_name(13), "2.4GHz") == 0);
    CHECK(strcmp(gw_prov_band_name(14), "2.4GHz") == 0);
    CHECK(strcmp(gw_prov_band_name(36), "5GHz") == 0);
    CHECK(strcmp(gw_prov_band_name(165), "5GHz") == 0);
    CHECK(strcmp(gw_prov_band_name(0), "none") == 0);
    CHECK(strcmp(gw_prov_band_name(15), "none") == 0);
    CHECK(strcmp(gw_prov_band_name(-1), "none") == 0);
    CHECK(strcmp(gw_prov_band_name(178), "none") == 0);
    CHECK(strcmp(gw_prov_state_name(GWP_BOOT), "boot") == 0);
    CHECK(strcmp(gw_prov_state_name(GWP_ONLINE), "online") == 0);
    CHECK(strcmp(gw_prov_state_name(GWP_AP_SETUP), "ap_setup") == 0);
    CHECK(strcmp(gw_prov_state_name(GWP_REBOOT), "reboot") == 0);
    CHECK(strcmp(gw_prov_state_name(GWP_REBOOT + 1), "unknown") == 0);
    CHECK(strcmp(gw_prov_state_name(-1), "unknown") == 0);
    CHECK(strcmp(gw_prov_ap_reason_name(GW_AP_NONE), "none") == 0);
    CHECK(strcmp(gw_prov_ap_reason_name(GW_AP_BUTTON), "button") == 0);
    CHECK(strcmp(gw_prov_ap_reason_name(GW_AP_FALLBACK), "fallback") == 0);
    CHECK(strcmp(gw_prov_ap_reason_name(GW_AP_FALLBACK + 1), "unknown") == 0);

    /* STA on 2.4 GHz channel 6: the button AP opens on 6. */
    CHECK(gw_prov_ap_channel(1, 6) == 6);
    memset(&v, 0, sizeof(v));
    v.sta_up = 1;
    v.sta_channel = 6;
    v.rssi = -61;
    v.rssi_valid = 1;
    v.sample_age_ms = 1200;
    v.ap_up = 1;
    v.ap_channel = (int16_t)gw_prov_ap_channel(1, 6);
    v.stations = 0;
    v.state = GWP_AP_SETUP;
    v.ap_reason = GW_AP_BUTTON;
    v.online = 1;
    v.next_join_ms = GW_PROV_NO_WAKE;
    n = gw_prov_wifi_format(out, sizeof(out), &v);
    CHECK(n > 0 && (size_t)n == strlen(out));
    CHECK(strcmp(out, "sta=up channel=6 band=2.4GHz rssi=-61 sample_age_ms=1200 ap=up"
                      " ap_reason=button ap_channel=6 stations=0 state=ap_setup online=1"
                      " join=idle next_join_ms=none retry_step=0\n") == 0);
    /* STA on 5 GHz channel 36: the AP follows to 36. */
    CHECK(gw_prov_ap_channel(1, 36) == 36);
    v.sta_channel = 36;
    v.ap_channel = (int16_t)gw_prov_ap_channel(1, 36);
    n = gw_prov_wifi_format(out, sizeof(out), &v);
    CHECK(n > 0 && strstr(out, "channel=36 band=5GHz") && strstr(out, "ap_channel=36 "));
    /* Drop test with the AP open on 6: the STA is down, the AP stays. */
    v.sta_up = 0;
    v.sta_channel = 0;
    v.rssi_valid = 0;
    v.ap_channel = 6;
    v.online = 0;
    v.next_join_ms = 2000;
    v.retry_step = 1;
    n = gw_prov_wifi_format(out, sizeof(out), &v);
    CHECK(n > 0);
    CHECK(strcmp(out, "sta=down channel=0 band=none rssi=unknown sample_age_ms=1200 ap=up"
                      " ap_reason=button ap_channel=6 stations=0 state=ap_setup online=0"
                      " join=idle next_join_ms=2000 retry_step=1\n") == 0);
    /* STA on a 5 GHz DFS channel: refused (-1), the AP stays down. */
    CHECK(gw_prov_ap_channel(1, 100) == -1);
    /* Link dropped, rejoin scheduled in 2 s, RSSI unknown, AP down. */
    memset(&v, 0, sizeof(v));
    v.rssi = -40;           /* stale value, must not be shown */
    v.ap_channel = 0;
    v.stations = -1;
    v.state = GWP_STA_RETRY;
    v.retry_step = 1;
    v.next_join_ms = 2000;
    n = gw_prov_wifi_format(out, sizeof(out), &v);
    CHECK(n > 0);
    CHECK(strcmp(out, "sta=down channel=0 band=none rssi=unknown sample_age_ms=0 ap=down"
                      " ap_reason=none ap_channel=0 stations=-1 state=sta_retry online=0"
                      " join=idle next_join_ms=2000 retry_step=1\n") == 0);
    v.join_in_flight = 1;
    v.next_join_ms = GW_PROV_NO_WAKE;
    CHECK(gw_prov_wifi_format(out, sizeof(out), &v) > 0 && strstr(out, " join=in_flight next_join_ms=none "));
    /* Nothing secret or identifying: no passphrase, SSID, BSSID or MAC. */
    CHECK(!strstr(out, "ssid") && !strstr(out, "bssid") && !strstr(out, "mac") &&
          !strstr(out, "pass") && !strchr(out, ':'));
    /* Worst case fits the glue's 256-byte buffer; short buffers fail. */
    memset(&v, 0xFF, sizeof(v));
    v.rssi = -32768;
    v.sta_channel = -32768;
    v.ap_channel = -32768;
    v.stations = -32768;
    v.state = 200;
    v.ap_reason = 200;
    n = gw_prov_wifi_format(out, sizeof(out), &v);
    CHECK(n > 0 && n < 256);
    CHECK(gw_prov_wifi_format(out, (size_t)n, &v) == -1);
    CHECK(gw_prov_wifi_format(out, (size_t)n + 1, &v) == n);
    CHECK(gw_prov_wifi_format(NULL, sizeof(out), &v) == -1);
    CHECK(gw_prov_wifi_format(out, sizeof(out), NULL) == -1);
    CHECK(gw_prov_wifi_format(out, 0, &v) == -1);

    /* next_join_ms guards. */
    CHECK(gw_prov_fsm_next_join_ms(NULL, 0) == GW_PROV_NO_WAKE);
    go_online(0);
    CHECK(gw_prov_fsm_next_join_ms(&f, now) == GW_PROV_NO_WAKE);
    {
        uint32_t t = enter_fallback();

        /* Fallback AP right after the third failure: rejoin scheduled. */
        CHECK(gw_prov_fsm_next_join_ms(&f, t) != GW_PROV_NO_WAKE);
        CHECK(gw_prov_fsm_next_join_ms(&f, t) <= FALLBACK_RETRY_MS);
        now = t + 1;
        ev(GWE_AP_ASSOC, 0);
        CHECK(gw_prov_fsm_next_join_ms(&f, now) == GW_PROV_NO_WAKE);
    }
    open_setup();
    CHECK(gw_prov_fsm_next_join_ms(&f, now) == GW_PROV_NO_WAKE);
}

static unsigned storm(void)
{
    uint32_t seed = 0x2f6e2b1u;
    unsigned i, resets = 0, drops = 0;

    reset(1, 0);
    for (i = 0; i < 300000; ++i) {
        uint32_t r = rnd(&seed);
        enum gw_prov_event e = (enum gw_prov_event)(r % GWE_EVENT_COUNT);

        if (f.state == GWP_REBOOT || (e == GWE_BUTTON_FORGET && (r >> 8) % 8)) {
            if (f.state == GWP_REBOOT) {
                reset((int)((r >> 5) & 1), now);
                ++resets;
            }
            continue;
        }
        if (f.join_in_flight && (r >> 12) % 4 == 0)
            e = (r >> 14) & 1 ? GWE_JOIN_OK : GWE_JOIN_FAIL;
        if (f.commit_pending && (r >> 12) % 3 == 0)
            e = (r >> 16) % 5 ? GWE_COMMIT_OK : GWE_COMMIT_FAIL;
        if ((r >> 20) % 4 == 0 && a.wake_in_ms != GW_PROV_NO_WAKE)
            now += a.wake_in_ms;
        else
            now += (r >> 18) % 70000u;
        ev(e, (r >> 24) % 7);
        if (a.drop_sta) {
            /* What the glue does after a drop-test verdict. */
            ++drops;
            now += GW_PROV_TEST_DROP_DELAY_MS;
            ev(GWE_LINK_LOST, 0);
        }
    }
    CHECK(drops > 0);
    return resets;
}

/* tyzb1-v1.0: STA receive watch after a STA <-> STA+AP mode switch. */
static void rx_watch(void)
{
    const uint32_t period = GW_PROV_RXWATCH_PERIOD_MS;
    struct gw_prov_rxwatch w;
    uint32_t t0, t, rx, i, probes;

    memset(&w, 0, sizeof(w));
    CHECK(gw_prov_rxwatch_step(&w, 5000u, 7u, 0) == GW_RXW_IDLE);

    /* A dead link: LOST after exactly GW_PROV_RXWATCH_SILENT silent periods. */
    for (t0 = 1000u; t0 != 0xfffff000u; t0 = 0xfffff000u) {
        gw_prov_rxwatch_arm(&w, t0, 100u);
        CHECK(w.active && w.silent == 0);
        CHECK(gw_prov_rxwatch_step(&w, t0 + period - 1u, 100u, 0) == GW_RXW_WAIT);
        for (i = 1; i < GW_PROV_RXWATCH_SILENT; ++i) {
            CHECK(gw_prov_rxwatch_step(&w, t0 + i * period, 100u, 0) == GW_RXW_PROBE);
            CHECK(w.silent == i);
        }
        CHECK(gw_prov_rxwatch_step(&w, t0 + i * period, 100u, 0) == GW_RXW_LOST);
        CHECK(!w.active);
        CHECK(gw_prov_rxwatch_step(&w, t0 + (i + 1u) * period, 100u, 0) == GW_RXW_IDLE);
    }

    /* Any received frame restarts the silent count. */
    gw_prov_rxwatch_arm(&w, 0u, 5u);
    for (i = 1; i < GW_PROV_RXWATCH_SILENT; ++i)
        CHECK(gw_prov_rxwatch_step(&w, i * period, 5u, 0) == GW_RXW_PROBE);
    CHECK(gw_prov_rxwatch_step(&w, i * period, 6u, 0) == GW_RXW_PROBE);
    CHECK(w.silent == 0);
    for (t = i + 1u; t < i + GW_PROV_RXWATCH_SILENT; ++t)
        CHECK(gw_prov_rxwatch_step(&w, t * period, 6u, 0) == GW_RXW_PROBE);
    CHECK(gw_prov_rxwatch_step(&w, t * period, 6u, 0) == GW_RXW_LOST);

    /* A paused period (scan or STA down) neither counts nor probes. */
    gw_prov_rxwatch_arm(&w, 0u, 9u);
    for (i = 1; i < GW_PROV_RXWATCH_SILENT; ++i)
        CHECK(gw_prov_rxwatch_step(&w, i * period, 9u, 0) == GW_RXW_PROBE);
    CHECK(gw_prov_rxwatch_step(&w, i * period, 9u, 1) == GW_RXW_WAIT);
    CHECK(w.silent == 0 && w.active);
    for (t = i + 1u; t < i + GW_PROV_RXWATCH_SILENT; ++t)
        CHECK(gw_prov_rxwatch_step(&w, t * period, 9u, 0) == GW_RXW_PROBE);
    CHECK(gw_prov_rxwatch_step(&w, t * period, 9u, 0) == GW_RXW_LOST);

    /* A working link: one probe per period, polled every 200 ms, until the
     * window ends; then idle. */
    gw_prov_rxwatch_arm(&w, 50u, 0u);
    probes = 0;
    rx = 0;
    for (t = 50u; t < 50u + GW_PROV_RXWATCH_WINDOW_MS + 2u * period; t += 200u) {
        enum gw_rxw_verdict v = gw_prov_rxwatch_step(&w, t, ++rx, 0);

        CHECK(v != GW_RXW_LOST);
        probes += v == GW_RXW_PROBE;
        if (t - 50u >= GW_PROV_RXWATCH_WINDOW_MS + period)
            CHECK(v == GW_RXW_IDLE && !w.active);
    }
    CHECK(probes + 1u >= GW_PROV_RXWATCH_WINDOW_MS / period - 1u);
    CHECK(probes < GW_PROV_RXWATCH_WINDOW_MS / period);

    /* Silence reaching the limit as the window closes still reports LOST. */
    t0 = GW_PROV_RXWATCH_WINDOW_MS - GW_PROV_RXWATCH_SILENT * period;
    gw_prov_rxwatch_arm(&w, 0u, 1u);
    for (t = period; t <= t0; t += period)
        CHECK(gw_prov_rxwatch_step(&w, t, t, 0) == GW_RXW_PROBE);
    for (i = 1; i < GW_PROV_RXWATCH_SILENT; ++i)
        CHECK(gw_prov_rxwatch_step(&w, t0 + i * period, t0, 0) == GW_RXW_PROBE);
    CHECK(gw_prov_rxwatch_step(&w, GW_PROV_RXWATCH_WINDOW_MS, t0, 0) == GW_RXW_LOST);

    /* Re-arming restarts the window and the count. */
    gw_prov_rxwatch_arm(&w, 0u, 3u);
    CHECK(gw_prov_rxwatch_step(&w, period, 3u, 0) == GW_RXW_PROBE);
    gw_prov_rxwatch_arm(&w, 10u * period, 3u);
    CHECK(w.silent == 0 && w.armed_ms == 10u * period);
    CHECK(gw_prov_rxwatch_step(&w, 10u * period + period / 2u, 3u, 0) == GW_RXW_WAIT);
}

int main(void)
{
    unsigned resets, s, missing = 0;

    boot_paths();
    forced_boot();
    retry_and_offline_ap();
    fallback();
    button_ap();
    button_ota();
    save_commit();
    forget_apfail();
    toggle_pending();
    clock_wrap();
    station_poll();
    ap_channel();
    test_ap_hooks();
    drop_test();
    wifi_view();
    rx_watch();
    resets = storm();
    for (s = 0; s <= GWP_REBOOT; ++s)
        missing += visited[s] == 0;
    CHECK(missing == 0);
    printf("fsm: 17 groups, %u checks, 300000 random events (%u reboots), all 9 states\n",
           checks, resets);
    return 0;
}
