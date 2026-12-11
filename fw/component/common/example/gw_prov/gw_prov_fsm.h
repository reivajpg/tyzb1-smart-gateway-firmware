#ifndef GW_PROV_FSM_H
#define GW_PROV_FSM_H

#include <stddef.h>
#include <stdint.h>

enum gw_prov_state {
    GWP_BOOT, GWP_STA_JOIN, GWP_ONLINE, GWP_STA_RETRY, GWP_AP_SETUP,
    GWP_AP_FALLBACK, GWP_TRIAL_JOIN, GWP_COMMIT_WAIT, GWP_REBOOT
};

enum gw_prov_event {
    GWE_TICK, GWE_BOOT_DONE, GWE_BUTTON_SHORT, GWE_BUTTON_HOLD_BOOT3,
    GWE_BUTTON_HOLD_BOOT10, GWE_BUTTON_FORGET, GWE_JOIN_OK, GWE_JOIN_FAIL,
    GWE_LINK_LOST, GWE_AP_ASSOC, GWE_AP_DISASSOC, GWE_HTTP_ACTIVITY,
    GWE_SAVE, GWE_FINISH, GWE_RESCAN,
    GWE_COMMIT_OK, GWE_COMMIT_FAIL, GWE_AP_FAIL, GWE_STORE_FAIL,
    /* 4-6 s hold: executed by the manager glue (gw_ota.c), a no-op here. */
    GWE_BUTTON_OTA,
    /* arg = stations associated to the setup AP, polled by the glue
     * (review S7: a lost ASSOC/DISASSOC event must not freeze the AP). */
    GWE_AP_STATIONS,
    /* Hardware test hooks on the STA listener (tyzb1-v1.0, no auth):
     * POST /ap/open and /ap/close run the short-press path (handle_short)
     * only when it would open, respectively close, the AP; POST
     * /wifi/drop-test asks for drop_sta (a simulated STA link loss). */
    GWE_TEST_AP_OPEN,
    GWE_TEST_AP_CLOSE,
    GWE_TEST_DROP,
    GWE_EVENT_COUNT
};

enum gw_led_pattern {
    GW_LED_BOOT, GW_LED_STA_JOIN, GW_LED_ONLINE, GW_LED_AP_SETUP,
    GW_LED_AP_FALLBACK, GW_LED_AP_ONLINE, GW_LED_TRIAL, GW_LED_JOIN_FAILED,
    GW_LED_COMMIT, GW_LED_ERROR,
    GW_LED_OTA /* override while an OTA runs (gw_led_ota_active) */
};

enum gw_prov_ap_reason {
    GW_AP_NONE, GW_AP_NOCREDS, GW_AP_FORCED, GW_AP_BUTTON, GW_AP_FALLBACK
};

#define GW_PROV_NO_WAKE UINT32_MAX

struct gw_prov_actions {
    uint8_t start_ap, stop_ap, open_ap, join_saved, join_trial;
    uint8_t commit, erase, scan, reboot, led_pattern;
    /* GWE_TEST_DROP accepted: disconnect the STA, then feed GWE_LINK_LOST. */
    uint8_t drop_sta;
    uint32_t wake_in_ms;
};

/* Manager owns this state. All timestamps come from the same uint32_t clock. */
struct gw_prov_fsm {
    enum gw_prov_state state;
    enum gw_prov_state before_trial;
    enum gw_prov_ap_reason ap_reason;
    uint32_t boot_at, offline_at, join_at, idle_at, quiet_at, close_at;
    uint32_t emergency_at, commit_at, save_at, lock_at, fail_led_at;
    uint32_t last_error;
    uint8_t have_record, online, ap_active, associations, join_in_flight;
    uint8_t commit_pending, boot_forced, emergency, emergency_used;
    uint8_t failures, boot_attempts, retry_step, quiet, save_gap, locked;
    uint8_t fail_led, error_led, store_error, toggle_pending, restore_online, restoring_saved;
};

/*
 * BOOT_DONE means the button decoder has resolved the boot window.
 * JOIN_OK means STA association and DHCP succeeded; JOIN_FAIL arg is a numeric
 * reason. Feed COMMIT_OK/FAIL back after executing commit. AP_FAIL and
 * STORE_FAIL report adapter failures. ASSOC/DISASSOC are per-station events;
 * AP_STATIONS (polled) overrides the count they maintain.
 * SAVE is a validated submission; join_trial is its acceptance.
 * A combined stop_ap/start_ap restarts the AP; execute stop first.
 * Without a record every setup AP is NOCREDS: it never times out, a short
 * press does not close it, and if it fails to start it is retried every
 * FALLBACK_RETRY_MS. AP_FAIL during TRIAL_JOIN/COMMIT_WAIT only sets the
 * error LED; the trial or commit runs to its end.
 */
void gw_prov_fsm_init(struct gw_prov_fsm *f, int have_record, uint32_t now_ms);
void gw_prov_fsm_event(struct gw_prov_fsm *f, enum gw_prov_event ev, uint32_t arg,
                       uint32_t now_ms, struct gw_prov_actions *out);
/* Setup AP channel in the single-channel concurrent mode (review S9): the
 * STA's channel while it is linked (2.4 GHz 1-13, or 5 GHz 36-48, the
 * channels without radar detection), channel 1 when it is not linked;
 * -1 (refuse the AP) for a linked STA on any other channel. */
int gw_prov_ap_channel(int sta_linked, int sta_channel);
/* View helpers: whole seconds left (rounded up), 0 when not applicable. */
uint32_t gw_prov_fsm_lock_seconds(const struct gw_prov_fsm *f, uint32_t now_ms);
uint32_t gw_prov_fsm_commit_seconds(const struct gw_prov_fsm *f, uint32_t now_ms);
/* Milliseconds until the next scheduled join of the saved network (0 when
 * due), or GW_PROV_NO_WAKE when none is scheduled (online, join in flight,
 * a phone or recent portal use suspends it, no record). */
uint32_t gw_prov_fsm_next_join_ms(const struct gw_prov_fsm *f, uint32_t now_ms);

/* Names for logs and GET /wifi. */
const char *gw_prov_state_name(int state);
const char *gw_prov_ap_reason_name(int reason);
/* "2.4GHz" for channels 1-14, "5GHz" for 32-177, "none" otherwise. */
const char *gw_prov_band_name(int channel);

/* GET /wifi (tyzb1-v1.0). Only numbers and fixed words: never an SSID,
 * BSSID, MAC address or passphrase. */
struct gw_wifi_view {
    uint8_t sta_up;        /* STA linked with a DHCP address */
    int16_t sta_channel;   /* 0 unknown */
    int16_t rssi;          /* dBm; rssi_valid 0 = unknown */
    uint8_t rssi_valid;
    uint32_t sample_age_ms;/* age of channel/RSSI sample */
    uint8_t ap_up;
    int16_t ap_channel;    /* 0 when the AP is down */
    int16_t stations;      /* -1 unknown */
    uint8_t state;         /* enum gw_prov_state */
    uint8_t ap_reason;     /* enum gw_prov_ap_reason */
    uint8_t online, join_in_flight, retry_step;
    uint32_t next_join_ms; /* GW_PROV_NO_WAKE: none */
};
/* "sta=up channel=6 band=2.4GHz rssi=-52 sample_age_ms=1200 ap=up ap_reason=button
 * ap_channel=6 stations=0 state=ap_setup online=1 join=idle next_join_ms=none
 * retry_step=0\n"; returns the length or -1. */
int gw_prov_wifi_format(char *out, size_t cap, const struct gw_wifi_view *v);

/* STA receive watch (tyzb1-v1.0). Opening or closing the setup AP
 * switches the radio between STA and STA+AP (concurrent) mode. On hardware
 * the STA then received nothing from its access point until the closed
 * driver gave up about 25 s later ("no beacon for a long time", reason
 * 65535), in both directions. After every such switch with the STA online
 * the manager arms this watch and sends an ARP request to the gateway; each
 * GW_PROV_RXWATCH_PERIOD_MS it steps the watch with the count of frames the
 * STA interface received. A working link answers within the period
 * (GW_RXW_PROBE: send the next request); GW_PROV_RXWATCH_SILENT silent
 * periods in a row (GW_RXW_LOST, the watch ends) mean the link is dead and
 * the manager drops and rejoins it at once. A paused period (a scan runs or
 * the STA is not linked) never counts as silent. The watch ends
 * GW_PROV_RXWATCH_WINDOW_MS after it was armed. */
enum gw_rxw_verdict { GW_RXW_IDLE, GW_RXW_WAIT, GW_RXW_PROBE, GW_RXW_LOST };
struct gw_prov_rxwatch {
    uint32_t armed_ms;  /* when the mode switch finished */
    uint32_t period_ms; /* start of the current period */
    uint32_t rx;        /* receive counter at period_ms */
    uint8_t active;
    uint8_t silent;     /* silent periods in a row */
};
void gw_prov_rxwatch_arm(struct gw_prov_rxwatch *w, uint32_t now_ms, uint32_t rx);
enum gw_rxw_verdict gw_prov_rxwatch_step(struct gw_prov_rxwatch *w, uint32_t now_ms,
                                         uint32_t rx, int paused);

#endif
