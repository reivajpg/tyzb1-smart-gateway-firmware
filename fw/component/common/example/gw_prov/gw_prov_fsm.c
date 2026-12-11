#include "gw_prov_fsm.h"
#include "gw_prov_config.h"

#include <string.h>

static const uint32_t retry_backoff[] = { RETRY_BACKOFF_MS };

static int due(uint32_t now, uint32_t deadline)
{
    return now - deadline < 0x80000000u;
}

static void wake_at(struct gw_prov_actions *out, uint32_t now, uint32_t deadline)
{
    uint32_t delay = due(now, deadline) ? 0 : deadline - now;

    if (delay < out->wake_in_ms)
        out->wake_in_ms = delay;
}

static void join_saved(struct gw_prov_fsm *f, struct gw_prov_actions *out)
{
    f->join_in_flight = 1;
    out->join_saved = 1;
    if (f->state == GWP_STA_JOIN)
        ++f->boot_attempts;
}

static void schedule_retry(struct gw_prov_fsm *f, uint32_t now)
{
    f->join_at = now + retry_backoff[f->retry_step];
    if ((size_t)f->retry_step + 1 < sizeof(retry_backoff) / sizeof(retry_backoff[0]))
        ++f->retry_step;
}

static void retry_begin(struct gw_prov_fsm *f, uint32_t now)
{
    f->state = GWP_STA_RETRY;
    f->retry_step = 0;
    schedule_retry(f, now);
}

static void boot_join(struct gw_prov_fsm *f, uint32_t now)
{
    f->state = GWP_STA_JOIN;
    f->boot_attempts = 0;
    f->join_at = now;
}

static void stop_ap(struct gw_prov_fsm *f, struct gw_prov_actions *out)
{
    out->stop_ap = f->ap_active;
    f->ap_active = 0;
    f->ap_reason = GW_AP_NONE;
    f->associations = 0;
    f->quiet = 0;
    f->emergency = 0;
}

static void start_ap(struct gw_prov_fsm *f, enum gw_prov_ap_reason reason,
                     int open, uint32_t now, struct gw_prov_actions *out)
{
    if (f->ap_active)
        stop_ap(f, out);
    /* Without credentials the AP is the only way in: it must never time out. */
    if (!f->have_record && reason != GW_AP_FALLBACK)
        reason = GW_AP_NOCREDS;
    f->state = reason == GW_AP_FALLBACK ? GWP_AP_FALLBACK : GWP_AP_SETUP;
    f->ap_reason = reason;
    f->ap_active = 1;
    f->error_led = 0;
    f->emergency = (uint8_t)open;
    f->emergency_used = 0;
    f->emergency_at = now + EMERGENCY_OPEN_MS;
    f->idle_at = now + AP_IDLE_TIMEOUT_MS;
    f->join_at = now + FALLBACK_RETRY_MS;
    out->start_ap = 1;
    out->open_ap = (uint8_t)open;
    out->scan = 1;
}

static void close_ap(struct gw_prov_fsm *f, uint32_t now, struct gw_prov_actions *out)
{
    enum gw_prov_ap_reason reason = f->ap_reason;

    stop_ap(f, out);
    if (f->online) {
        f->state = GWP_ONLINE;
    } else if (!f->have_record) {
        /* Nothing to join: reopen the setup AP at once (see drive). */
        f->state = GWP_AP_SETUP;
        f->join_at = now;
    } else if (reason == GW_AP_FALLBACK || reason == GW_AP_BUTTON) {
        retry_begin(f, now);
    } else {
        boot_join(f, now);
    }
}

static void handle_short(struct gw_prov_fsm *f, uint32_t now,
                         struct gw_prov_actions *out)
{
    switch (f->state) {
    case GWP_ONLINE:
    case GWP_STA_JOIN:
    case GWP_STA_RETRY:
    case GWP_AP_SETUP:
    case GWP_AP_FALLBACK:
        if (f->join_in_flight) {
            f->toggle_pending = !f->toggle_pending;
        } else if (f->ap_active && f->ap_reason == GW_AP_NOCREDS) {
            /* "Short press opens the setup AP": it is already open. */
        } else if (f->ap_active) {
            if (f->ap_reason == GW_AP_FALLBACK || f->ap_reason == GW_AP_BUTTON)
                f->offline_at = now;
            close_ap(f, now, out);
        } else {
            start_ap(f, f->have_record ? GW_AP_BUTTON : GW_AP_NOCREDS, 0, now, out);
        }
        break;
    default:
        break;
    }
}

/* States in which handle_short() acts on the AP. */
static int short_press_state(const struct gw_prov_fsm *f)
{
    switch (f->state) {
    case GWP_ONLINE:
    case GWP_STA_JOIN:
    case GWP_STA_RETRY:
    case GWP_AP_SETUP:
    case GWP_AP_FALLBACK:
        return 1;
    default:
        return 0;
    }
}

/* Test hooks (tyzb1-v1.0): the short-press path, but only when it would
 * open (open = 1) or close (open = 0) the AP, and never deferred behind a
 * join in flight, so that a repeated request is harmless. handle_short()
 * itself keeps the no-credentials AP open. */
static void handle_test_ap(struct gw_prov_fsm *f, int open, uint32_t now,
                           struct gw_prov_actions *out)
{
    if (!short_press_state(f) || f->join_in_flight)
        return;
    if (open ? f->ap_active : !f->ap_active)
        return;
    handle_short(f, now, out);
}

/* A simulated link loss only where a real one is recovered by a rejoin of
 * the saved network: ONLINE (STA_RETRY backoff) and the button AP (review
 * S8). The glue disconnects the STA and feeds GWE_LINK_LOST. */
static int drop_allowed(const struct gw_prov_fsm *f)
{
    if (!f->online || f->join_in_flight || f->commit_pending || !f->have_record)
        return 0;
    return f->state == GWP_ONLINE ||
           (f->state == GWP_AP_SETUP && f->ap_active && f->ap_reason == GW_AP_BUTTON);
}

static void handle_test_drop(struct gw_prov_fsm *f, struct gw_prov_actions *out)
{
    if (drop_allowed(f))
        out->drop_sta = 1;
}

static void reboot(struct gw_prov_fsm *f, struct gw_prov_actions *out)
{
    f->state = GWP_REBOOT;
    out->reboot = 1;
}

static void trial_failed(struct gw_prov_fsm *f, uint32_t reason, uint32_t now)
{
    f->state = f->before_trial;
    f->commit_pending = 0;
    f->last_error = reason;
    if (f->failures < UINT8_MAX)
        ++f->failures;
    if (f->failures >= SAVE_LOCKOUT_FAILURES) {
        f->lock_at = now + SAVE_LOCKOUT_MS;
        f->locked = 1;
    }
    f->fail_led = 1;
    f->fail_led_at = now + GW_PROV_LED_FAIL_MS;
    f->join_at = now + FALLBACK_RETRY_MS;
}

static void handle_join(struct gw_prov_fsm *f, int ok, uint32_t arg, uint32_t now,
                        struct gw_prov_actions *out)
{
    if (!f->join_in_flight)
        return;

    f->join_in_flight = 0;
    f->online = (uint8_t)ok;
    if (!f->restoring_saved)
        f->last_error = ok ? 0 : arg;
    f->restoring_saved = 0;
    if (f->state == GWP_TRIAL_JOIN) {
        if (ok) {
            f->commit_pending = 1;
            out->commit = 1;
        } else {
            trial_failed(f, arg, now);
        }
    } else if (ok) {
        if (f->state == GWP_AP_FALLBACK)
            f->close_at = now + AP_CLOSE_GRACE_MS;
        else if (f->state != GWP_AP_SETUP)
            f->state = GWP_ONLINE;
    } else {
        f->fail_led = 1;
        f->fail_led_at = now + GW_PROV_LED_FAIL_MS;
        if (f->state == GWP_STA_JOIN) {
            if (f->boot_attempts >= BOOT_JOIN_ATTEMPTS)
                start_ap(f, GW_AP_FALLBACK, 0, now, out);
            else
                f->join_at = now + BOOT_JOIN_GAP_MS;
        } else if (f->state == GWP_STA_RETRY ||
                   (f->state == GWP_AP_SETUP && f->ap_reason == GW_AP_BUTTON)) {
            schedule_retry(f, now);
        } else if (f->state == GWP_AP_FALLBACK) {
            f->join_at = now + FALLBACK_RETRY_MS;
        }
    }
}

static void handle_link_lost(struct gw_prov_fsm *f, uint32_t now)
{
    if (!f->online || f->join_in_flight || f->commit_pending || f->state == GWP_REBOOT)
        return;

    f->online = 0;
    f->offline_at = now;
    if (f->state == GWP_ONLINE)
        retry_begin(f, now);
    else if (f->state == GWP_AP_FALLBACK)
        f->join_at = now + FALLBACK_RETRY_MS;
    else if (f->state == GWP_AP_SETUP && f->ap_reason == GW_AP_BUTTON) {
        /* Review S8: rejoin with the STA_RETRY backoff while the AP is open. */
        f->retry_step = 0;
        schedule_retry(f, now);
    }
}

static void ap_event(struct gw_prov_fsm *f, enum gw_prov_event ev, uint32_t now)
{
    if (!f->ap_active)
        return;

    if (ev == GWE_AP_ASSOC && f->associations < UINT8_MAX)
        ++f->associations;
    else if (ev == GWE_AP_DISASSOC && f->associations)
        --f->associations;
    if (ev == GWE_HTTP_ACTIVITY) {
        f->quiet_at = now + AP_CLIENT_QUIET_MS;
        f->quiet = 1;
    }
    f->idle_at = now + AP_IDLE_TIMEOUT_MS;
}

static void handle_save(struct gw_prov_fsm *f, uint32_t now,
                        struct gw_prov_actions *out)
{
    if (!f->ap_active || f->join_in_flight || f->save_gap || f->locked ||
        (f->emergency && (f->emergency_used || due(now, f->emergency_at))) ||
        (f->state != GWP_AP_SETUP && f->state != GWP_AP_FALLBACK))
        return;

    f->before_trial = f->state;
    f->restore_online = f->online;
    f->state = GWP_TRIAL_JOIN;
    f->online = 0;
    f->offline_at = now;
    f->join_in_flight = 1;
    f->save_gap = 1;
    f->save_at = now + SAVE_MIN_GAP_MS;
    f->emergency_used = f->emergency;
    f->last_error = 0;
    f->fail_led = 0;
    out->join_trial = 1;
}

static void handle_event(struct gw_prov_fsm *f, enum gw_prov_event ev, uint32_t arg,
                         uint32_t now, struct gw_prov_actions *out)
{
    switch (ev) {
    case GWE_BOOT_DONE:
        if (f->state == GWP_BOOT) {
            if (f->have_record)
                boot_join(f, now);
            else
                start_ap(f, GW_AP_NOCREDS, 0, now, out);
        }
        break;
    case GWE_BUTTON_HOLD_BOOT3:
        if (f->state == GWP_BOOT && now - f->boot_at >= FORCE_AP_HOLD_MS &&
            now - f->boot_at <= BOOT_BUTTON_WINDOW_MS) {
            f->boot_forced = 1;
            start_ap(f, GW_AP_FORCED, 0, now, out);
        }
        break;
    case GWE_BUTTON_HOLD_BOOT10:
        if (GW_PROV_EMERGENCY_ENABLED && !f->join_in_flight && !f->commit_pending &&
            (f->state == GWP_BOOT || (f->state == GWP_AP_SETUP && f->boot_forced)) &&
            now - f->boot_at >= GW_PROV_BOOT_EMERGENCY_HOLD_MS &&
            now - f->boot_at <= GW_PROV_BOOT_EMERGENCY_HOLD_MS + BOOT_BUTTON_WINDOW_MS) {
            f->boot_forced = 0;
            start_ap(f, GW_AP_FORCED, 1, now, out);
        }
        break;
    case GWE_BUTTON_SHORT:
        handle_short(f, now, out);
        break;
    case GWE_BUTTON_FORGET:
        out->erase = 1;
        reboot(f, out);
        break;
    case GWE_JOIN_OK:
    case GWE_JOIN_FAIL:
        handle_join(f, ev == GWE_JOIN_OK, arg, now, out);
        break;
    case GWE_LINK_LOST:
        handle_link_lost(f, now);
        break;
    case GWE_AP_ASSOC:
    case GWE_AP_DISASSOC:
    case GWE_HTTP_ACTIVITY:
        ap_event(f, ev, now);
        break;
    case GWE_SAVE:
        handle_save(f, now, out);
        break;
    case GWE_COMMIT_OK:
        if (f->commit_pending) {
            f->state = GWP_COMMIT_WAIT;
            f->have_record = 1;
            f->store_error = 0;
            f->commit_pending = 0;
            f->restore_online = 0;
            f->locked = 0;
            f->failures = 0;
            f->commit_at = now + COMMIT_SHOW_MS;
        }
        break;
    case GWE_COMMIT_FAIL:
        if (f->commit_pending) {
            f->online = 0;
            trial_failed(f, arg, now);
            f->store_error = 1;
        }
        break;
    case GWE_FINISH:
        if (f->state == GWP_COMMIT_WAIT)
            reboot(f, out);
        break;
    case GWE_RESCAN:
        if (f->ap_active && !f->join_in_flight &&
            (f->state == GWP_AP_SETUP || f->state == GWP_AP_FALLBACK))
            out->scan = 1;
        break;
    case GWE_AP_FAIL:
        if (f->state == GWP_TRIAL_JOIN || f->state == GWP_COMMIT_WAIT || f->commit_pending) {
            /* Let the trial/commit finish; its result decides (reboot or retry). */
            f->error_led = 1;
        } else if (f->ap_active) {
            close_ap(f, now, out);
            if (f->state == GWP_STA_RETRY) {
                f->offline_at = now;
                f->join_at = now + FALLBACK_RETRY_MS;
            } else if (!f->ap_active && f->state == GWP_AP_SETUP) {
                f->join_at = now + FALLBACK_RETRY_MS;  /* retry the AP itself */
            }
            f->error_led = 1;
        }
        break;
    case GWE_STORE_FAIL:
        f->store_error = 1;
        f->last_error = arg;
        break;
    case GWE_AP_STATIONS:
        if (f->ap_active)
            f->associations = (uint8_t)(arg < UINT8_MAX ? arg : UINT8_MAX);
        break;
    case GWE_TEST_AP_OPEN:
    case GWE_TEST_AP_CLOSE:
        handle_test_ap(f, ev == GWE_TEST_AP_OPEN, now, out);
        break;
    case GWE_TEST_DROP:
        handle_test_drop(f, out);
        break;
    case GWE_BUTTON_OTA: /* the manager glue starts the OTA; no FSM change */
    case GWE_TICK:
    case GWE_EVENT_COUNT:
        break;
    }
}

static void drive_ap_setup(struct gw_prov_fsm *f, uint32_t now,
                           struct gw_prov_actions *out)
{
    if (!f->ap_active) {
        /* No credentials and the AP is down (start failure): retry it. */
        if (due(now, f->join_at))
            start_ap(f, GW_AP_NOCREDS, 0, now, out);
        else
            wake_at(out, now, f->join_at);
        return;
    }
    if (f->ap_reason != GW_AP_NOCREDS && !f->associations) {
        if (due(now, f->idle_at)) {
            close_ap(f, now, out);
            return;
        }
        wake_at(out, now, f->idle_at);
    }
    if (f->ap_reason == GW_AP_BUTTON && f->have_record && !f->online) {
        if (due(now, f->offline_at + OFFLINE_AP_DELAY_MS)) {
            f->state = GWP_AP_FALLBACK;
            f->ap_reason = GW_AP_FALLBACK;
            f->join_at = now + FALLBACK_RETRY_MS;
            return;
        }
        wake_at(out, now, f->offline_at + OFFLINE_AP_DELAY_MS);
        /* Review S8: keep rejoining (STA_RETRY backoff) unless a phone is
         * using the AP, as in AP_FALLBACK. */
        if (!f->associations && !f->quiet) {
            if (due(now, f->join_at))
                join_saved(f, out);
            else
                wake_at(out, now, f->join_at);
        }
    }
}

static void drive_ap_fallback(struct gw_prov_fsm *f, uint32_t now,
                              struct gw_prov_actions *out)
{
    if (f->associations)
        return;
    if (f->online) {
        if (due(now, f->close_at))
            close_ap(f, now, out);
        else
            wake_at(out, now, f->close_at);
    } else if (!f->quiet) {
        if (due(now, f->join_at))
            join_saved(f, out);
        else
            wake_at(out, now, f->join_at);
    }
}

static void drive(struct gw_prov_fsm *f, uint32_t now, struct gw_prov_actions *out)
{
    if (f->state == GWP_REBOOT || f->join_in_flight || f->commit_pending)
        return;
    if (f->toggle_pending && !out->start_ap) {
        f->toggle_pending = 0;
        handle_short(f, now, out);
    }
    if (f->emergency) {
        if (due(now, f->emergency_at)) {
            if (f->state == GWP_COMMIT_WAIT)
                stop_ap(f, out);
            else
                close_ap(f, now, out);
        } else {
            wake_at(out, now, f->emergency_at);
        }
    }
    if (out->start_ap || out->stop_ap || out->scan) {
        /* Re-evaluate only after the manager has finished the requested action. */
        wake_at(out, now, now);
        return;
    }
    if (f->restore_online) {
        f->restore_online = 0;
        f->restoring_saved = 1;
        f->offline_at = now;
        join_saved(f, out);
        return;
    }
    switch (f->state) {
    case GWP_STA_JOIN:
        if (due(now, f->join_at))
            join_saved(f, out);
        else
            wake_at(out, now, f->join_at);
        break;
    case GWP_STA_RETRY:
        if (due(now, f->offline_at + OFFLINE_AP_DELAY_MS))
            start_ap(f, GW_AP_FALLBACK, 0, now, out);
        else if (due(now, f->join_at))
            join_saved(f, out);
        else {
            wake_at(out, now, f->join_at);
            wake_at(out, now, f->offline_at + OFFLINE_AP_DELAY_MS);
        }
        break;
    case GWP_AP_SETUP:
        drive_ap_setup(f, now, out);
        break;
    case GWP_AP_FALLBACK:
        drive_ap_fallback(f, now, out);
        break;
    case GWP_COMMIT_WAIT:
        if (due(now, f->commit_at))
            reboot(f, out);
        else
            wake_at(out, now, f->commit_at);
        break;
    default:
        break;
    }
    if (out->stop_ap || out->start_ap)
        wake_at(out, now, now);
}

static enum gw_led_pattern led_pattern(const struct gw_prov_fsm *f)
{
    if (f->error_led || f->store_error)
        return GW_LED_ERROR;
    if (f->fail_led)
        return GW_LED_JOIN_FAILED;
    switch (f->state) {
    case GWP_ONLINE:
        return GW_LED_ONLINE;
    case GWP_STA_JOIN:
    case GWP_STA_RETRY:
        return GW_LED_STA_JOIN;
    case GWP_AP_SETUP:
        return f->online ? GW_LED_AP_ONLINE : GW_LED_AP_SETUP;
    case GWP_AP_FALLBACK:
        return f->online ? GW_LED_AP_ONLINE : GW_LED_AP_FALLBACK;
    case GWP_TRIAL_JOIN:
        return GW_LED_TRIAL;
    case GWP_COMMIT_WAIT:
        return GW_LED_COMMIT;
    default:
        return GW_LED_BOOT;
    }
}

int gw_prov_ap_channel(int sta_linked, int sta_channel)
{
    if (!sta_linked)
        return 1;
    if (sta_channel >= 1 && sta_channel <= 13)
        return sta_channel;
    if (sta_channel >= 36 && sta_channel <= 48 && sta_channel % 4 == 0)
        return sta_channel;
    return -1;
}

static uint32_t seconds_until(uint32_t now, uint32_t deadline)
{
    return due(now, deadline) ? 0 : (deadline - now + 999u) / 1000u;
}

uint32_t gw_prov_fsm_lock_seconds(const struct gw_prov_fsm *f, uint32_t now_ms)
{
    return f && f->locked ? seconds_until(now_ms, f->lock_at) : 0;
}

uint32_t gw_prov_fsm_commit_seconds(const struct gw_prov_fsm *f, uint32_t now_ms)
{
    return f && f->state == GWP_COMMIT_WAIT ? seconds_until(now_ms, f->commit_at) : 0;
}

uint32_t gw_prov_fsm_next_join_ms(const struct gw_prov_fsm *f, uint32_t now_ms)
{
    int scheduled, suspended;

    if (!f || f->join_in_flight || f->online || !f->have_record || f->commit_pending)
        return GW_PROV_NO_WAKE;
    suspended = f->associations || (f->quiet && !due(now_ms, f->quiet_at));
    switch (f->state) {
    case GWP_STA_JOIN:
    case GWP_STA_RETRY:
        scheduled = 1;
        break;
    case GWP_AP_SETUP:
        scheduled = f->ap_active && f->ap_reason == GW_AP_BUTTON && !suspended;
        break;
    case GWP_AP_FALLBACK:
        scheduled = !suspended;
        break;
    default:
        scheduled = 0;
        break;
    }
    if (!scheduled)
        return GW_PROV_NO_WAKE;
    return due(now_ms, f->join_at) ? 0 : f->join_at - now_ms;
}

static const char *const k_state_names[GWP_REBOOT + 1] = {
    "boot", "sta_join", "online", "sta_retry", "ap_setup", "ap_fallback", "trial_join",
    "commit_wait", "reboot"
};

const char *gw_prov_state_name(int state)
{
    return state >= 0 && state <= GWP_REBOOT ? k_state_names[state] : "unknown";
}

const char *gw_prov_ap_reason_name(int reason)
{
    static const char *const names[GW_AP_FALLBACK + 1] = {
        "none", "nocreds", "forced", "button", "fallback"
    };

    return reason >= 0 && reason <= GW_AP_FALLBACK ? names[reason] : "unknown";
}

const char *gw_prov_band_name(int channel)
{
    if (channel >= 1 && channel <= 14)
        return "2.4GHz";
    if (channel >= 32 && channel <= 177)
        return "5GHz";
    return "none";
}

static size_t put_text(char *out, size_t cap, size_t len, const char *s)
{
    size_t n = strlen(s);

    if (len > cap || n > cap - len)
        return cap + 1;
    memcpy(out + len, s, n);
    return len + n;
}

static size_t put_int(char *out, size_t cap, size_t len, int32_t value)
{
    char digits[11];
    uint32_t v = value < 0 ? 0u - (uint32_t)value : (uint32_t)value;
    size_t n = 0;

    if (value < 0)
        len = put_text(out, cap, len, "-");
    do {
        digits[n++] = (char)('0' + v % 10u);
        v /= 10u;
    } while (v);
    while (n && len < cap)
        out[len++] = digits[--n];
    return n ? cap + 1 : len;
}

static size_t put_field(char *out, size_t cap, size_t len, const char *name, int32_t value)
{
    len = put_text(out, cap, len, name);
    return put_int(out, cap, len, value);
}

int gw_prov_wifi_format(char *out, size_t cap, const struct gw_wifi_view *v)
{
    size_t len = 0;

    if (!out || !v || cap == 0)
        return -1;
    len = put_text(out, cap, len, v->sta_up ? "sta=up" : "sta=down");
    len = put_field(out, cap, len, " channel=", v->sta_channel);
    len = put_text(out, cap, len, " band=");
    len = put_text(out, cap, len, gw_prov_band_name(v->sta_channel));
    if (v->rssi_valid)
        len = put_field(out, cap, len, " rssi=", v->rssi);
    else
        len = put_text(out, cap, len, " rssi=unknown");
    len = put_field(out, cap, len, " sample_age_ms=",
                    (int32_t)(v->sample_age_ms < 0x7FFFFFFFu ? v->sample_age_ms : 0x7FFFFFFFu));
    len = put_text(out, cap, len, v->ap_up ? " ap=up" : " ap=down");
    len = put_text(out, cap, len, " ap_reason=");
    len = put_text(out, cap, len, gw_prov_ap_reason_name(v->ap_reason));
    len = put_field(out, cap, len, " ap_channel=", v->ap_up ? v->ap_channel : 0);
    len = put_field(out, cap, len, " stations=", v->stations);
    len = put_text(out, cap, len, " state=");
    len = put_text(out, cap, len, gw_prov_state_name(v->state));
    len = put_field(out, cap, len, " online=", v->online != 0);
    len = put_text(out, cap, len, v->join_in_flight ? " join=in_flight" : " join=idle");
    if (v->next_join_ms == GW_PROV_NO_WAKE)
        len = put_text(out, cap, len, " next_join_ms=none");
    else
        len = put_field(out, cap, len, " next_join_ms=",
                        (int32_t)(v->next_join_ms < 0x7FFFFFFFu ? v->next_join_ms : 0x7FFFFFFFu));
    len = put_field(out, cap, len, " retry_step=", v->retry_step);
    len = put_text(out, cap, len, "\n");
    if (len >= cap)
        return -1;
    out[len] = '\0';
    return (int)len;
}

void gw_prov_fsm_init(struct gw_prov_fsm *f, int have_record, uint32_t now_ms)
{
    memset(f, 0, sizeof(*f));
    f->state = GWP_BOOT;
    f->have_record = have_record != 0;
    f->boot_at = now_ms;
    f->offline_at = now_ms;
}

void gw_prov_fsm_event(struct gw_prov_fsm *f, enum gw_prov_event ev, uint32_t arg,
                       uint32_t now_ms, struct gw_prov_actions *out)
{
    memset(out, 0, sizeof(*out));
    out->wake_in_ms = GW_PROV_NO_WAKE;
    if (f->quiet && due(now_ms, f->quiet_at))
        f->quiet = 0;
    if (f->locked && due(now_ms, f->lock_at)) {
        f->locked = 0;
        f->failures = 0;
    }
    if (f->save_gap && due(now_ms, f->save_at))
        f->save_gap = 0;
    if (f->fail_led && due(now_ms, f->fail_led_at))
        f->fail_led = 0;

    if (f->state != GWP_REBOOT || ev == GWE_STORE_FAIL)
        handle_event(f, ev, arg, now_ms, out);
    drive(f, now_ms, out);
    /* A timer due in the same call (idle AP close, ...) wins: the drop test
     * is refused rather than mixed with other Wi-Fi actions. */
    if (out->drop_sta && (!drop_allowed(f) || out->start_ap || out->stop_ap || out->open_ap ||
                          out->join_saved || out->join_trial || out->commit || out->erase ||
                          out->scan || out->reboot))
        out->drop_sta = 0;

    if (f->quiet)
        wake_at(out, now_ms, f->quiet_at);
    if (f->locked)
        wake_at(out, now_ms, f->lock_at);
    if (f->save_gap)
        wake_at(out, now_ms, f->save_at);
    if (f->fail_led)
        wake_at(out, now_ms, f->fail_led_at);
    out->led_pattern = (uint8_t)led_pattern(f);
}

/* ------------------------------------------------- STA receive watch */

void gw_prov_rxwatch_arm(struct gw_prov_rxwatch *w, uint32_t now_ms, uint32_t rx)
{
    w->armed_ms = now_ms;
    w->period_ms = now_ms;
    w->rx = rx;
    w->active = 1;
    w->silent = 0;
}

enum gw_rxw_verdict gw_prov_rxwatch_step(struct gw_prov_rxwatch *w, uint32_t now_ms,
                                         uint32_t rx, int paused)
{
    int heard;

    if (!w->active)
        return GW_RXW_IDLE;
    if (now_ms - w->period_ms < GW_PROV_RXWATCH_PERIOD_MS)
        return GW_RXW_WAIT;
    heard = rx != w->rx;
    w->period_ms = now_ms;
    w->rx = rx;
    if (paused || heard) {
        w->silent = 0;
    } else if (++w->silent >= GW_PROV_RXWATCH_SILENT) {
        w->active = 0;
        return GW_RXW_LOST;
    }
    if (now_ms - w->armed_ms >= GW_PROV_RXWATCH_WINDOW_MS) {
        w->active = 0;
        return GW_RXW_IDLE;
    }
    return paused ? GW_RXW_WAIT : GW_RXW_PROBE;
}
