/*
 * TYZB1 provisioning manager: executes gw_prov_fsm.c decisions with the
 * Realtek SDK (gw_prov_sdk.c), serves the setup page on <AP IP>:80 and owns
 * the credential record (two guarded sectors at 0x260000/0x261000).
 *
 * Tasks: "gw_prov" (manager, the only Wi-Fi/credential-flash actor) and
 * "gw_http" (alive only while the setup AP is up). Button and LED run in the
 * FreeRTOS timer task (gw_led.c). The LAN OTA (gw_ota.c) has its own tasks and
 * writes only the inactive image slot through the SDK. No SSID or password is
 * ever printed.
 */
#include "gw_prov.h"

#include <FreeRTOS.h>
#include <task.h>
#include <queue.h>
#include <semphr.h>
#include <platform/platform_stdlib.h>

#include <lwip/sockets.h>
#include <lwip/netif.h>
#include <lwip_netconf.h>
#include <wlan_fast_connect/example_wlan_fast_connect.h>

#include "gw_boot.h"
#include "gw_led.h"
#include "gw_mdns.h"
#include "gw_ota.h"
#include "gw_prov_config.h"
#include "gw_prov_fsm.h"
#include "gw_prov_http.h"
#include "gw_prov_record.h"
#include "gw_prov_save.h"
#include "gw_prov_sdk.h"
#include "gw_secure.h"
#include "socket_tcp_trx/gateway_diag.h"

extern struct netif xnetif[NET_IF_NUM];

#define MANAGER_STACK_WORDS 1280
#define HTTP_STACK_WORDS 1024
#define MANAGER_PRIORITY (tskIDLE_PRIORITY + 2)
#define HTTP_PRIORITY (tskIDLE_PRIORITY + 1)
#define QUEUE_LENGTH 16
#define LOOP_MAX_WAIT_MS 200u
/* Review S7: the AP's station count is re-read this often while it is up. */
#define STATION_POLL_MS 5000u
#define HTTP_STOP_WAIT_MS 7000u
#define SAVE_ACK_WAIT_MS 2000u
#define TRIAL_SETTLE_MS 750u
#define REBOOT_SETTLE_MS 500u
#define FOLLOWUP_MAX 4
#define CHUNK_SIZE 256u
/* STA channel and RSSI are re-read this often while the STA is up (GET /wifi). */
#define WIFI_SAMPLE_MS 5000u
#define TEST_REPLY_MAX 128u

struct prov_msg {
    uint8_t ev;
    uint32_t arg;
    uint32_t at;
};

struct followups {
    unsigned count;
    uint8_t ev[FOLLOWUP_MAX];
    uint32_t arg[FOLLOWUP_MAX];
};

static QueueHandle_t s_queue;
static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_save_done;
/* Protected by s_lock. One save slot owns its candidate through join/commit. */
static uint8_t s_save_accepted;
static struct gw_prov_save_slot s_save_slot;

/* Guarded by s_lock (the manager writes, the HTTP task reads snapshots). */
static struct gw_prov_fsm s_fsm;
static struct gw_scan_entry s_networks[GW_HTTP_MAX_NETWORKS];
static size_t s_network_count;
static uint32_t s_generation;
static uint8_t s_trial_ssid[32];
static size_t s_trial_ssid_len;

static volatile uint32_t s_sta_ip;
static volatile int s_ap_up;
static volatile int s_wifi_initialized;
static volatile int s_http_run;
static volatile int s_http_alive;
static uint32_t s_boot_ms;
static uint32_t s_last_now;
static uint32_t s_wake_ms = LOOP_MAX_WAIT_MS;
static uint32_t s_station_poll_ms;
static char s_ap_ssid[33];
static size_t s_ap_ssid_len;
static struct gw_scan_entry s_scan_buffer[GW_HTTP_MAX_NETWORKS];
static int s_ap_start_error;

/* Wi-Fi test hooks (tyzb1-v1.0). The reply fields are guarded by s_lock;
 * the sequence number lets a late verdict of a timed-out request be ignored. */
static SemaphoreHandle_t s_test_done;
static uint32_t s_test_seq, s_test_reply_seq;
static int s_test_code;
static char s_test_reply[TEST_REPLY_MAX];

/* GET /wifi: sampled by the manager only (all Wi-Fi calls stay in this
 * task), read under s_lock. */
struct wifi_sample {
    int16_t channel, rssi;
    uint8_t rssi_valid;
    uint32_t at;
};
static struct wifi_sample s_wifi;
static int16_t s_stations = -1;
static uint32_t s_wifi_sample_ms;

/* STA receive watch after a STA <-> STA+AP switch (tyzb1-v1.0,
 * gw_prov_fsm.h). Manager task only. */
static struct gw_prov_rxwatch s_rxwatch;
static const char *s_rxwatch_after = "";

static void lock(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGive(s_lock);
}

/* Caller holds s_lock. */
static void release_trial_locked(uint32_t id)
{
    if (gw_prov_save_release(&s_save_slot, id)) {
        gw_secure_zero(s_trial_ssid, sizeof(s_trial_ssid));
        s_trial_ssid_len = 0;
    }
}

/* ------------------------------------------------------------ public API */

uint32_t gw_prov_sta_ip(void)
{
    return s_sta_ip;
}

int gw_prov_ap_active(void)
{
    return s_ap_up;
}

int gw_prov_post(uint8_t event, uint32_t arg)
{
    struct prov_msg m;

    if (!s_queue)
        return -1;
    m.ev = event;
    m.arg = arg;
    m.at = gw_now_ms();
    return xQueueSend(s_queue, &m, 0) == pdTRUE ? 0 : -1;
}

int gw_prov_init_done(void)
{
    /* Same netif bring-up as the stock fast-connect callback, without reading
     * FAST_RECONNECT_DATA and without joining: the manager decides. */
    netif_set_up(&xnetif[0]);
    s_wifi_initialized = 1;
    return 0;
}

void gw_prov_install_hooks(void)
{
    p_wlan_init_done_callback = gw_prov_init_done;
    /* NULL makes restore_wifi_info_to_flash() and the LwIP_DHCP() fast-DHCP
     * writer no-ops: nothing is ever written to 0x105000. */
    p_write_reconnect_ptr = NULL;
}

/* ------------------------------------------------------------ text */

/* Bounded one-line text without snprintf (the SDK's is a stub). */
struct text {
    char *p;
    size_t cap, len;
};

static void text_s(struct text *t, const char *s)
{
    size_t n = strlen(s);

    if (t->len >= t->cap)
        return;
    if (n > t->cap - 1 - t->len)
        n = t->cap - 1 - t->len;
    memcpy(t->p + t->len, s, n);
    t->len += n;
    t->p[t->len] = '\0';
}

/* Copies s into out (capacity cap, NUL-terminated, truncated). */
static void copy_line(char *out, size_t cap, const char *s)
{
    struct text t;

    if (!out || !cap)
        return;
    t.p = out;
    t.cap = cap;
    t.len = 0;
    out[0] = '\0';
    text_s(&t, s);
}

static void text_d(struct text *t, int value)
{
    char digits[12];
    unsigned v = value < 0 ? 0u - (unsigned)value : (unsigned)value;
    size_t n = sizeof(digits) - 1;

    digits[n] = '\0';
    do {
        digits[--n] = (char)('0' + v % 10u);
        v /= 10u;
    } while (v && n > 1);
    if (value < 0)
        digits[--n] = '-';
    text_s(t, digits + n);
}

/* ------------------------------------------------------------ Wi-Fi sample */

static void sample_wifi(void)
{
    struct wifi_sample w;
    int rssi = 0;

    memset(&w, 0, sizeof(w));
    if (s_sta_ip && gw_sdk_sta_link_ok()) {
        w.channel = (int16_t)gw_sdk_sta_channel();
        if (gw_sdk_sta_rssi(&rssi) == 0) {
            w.rssi = (int16_t)rssi;
            w.rssi_valid = 1;
        }
    }
    w.at = gw_now_ms();
    s_wifi_sample_ms = w.at;
    lock();
    s_wifi = w;
    unlock();
}

static void report_joined(void)
{
    struct wifi_sample w;

    sample_wifi();
    lock();
    w = s_wifi;
    unlock();
    gateway_diag_event(GW_DIAG_STA_JOINED, (unsigned long)w.channel);
    printf("gw_prov: STA on channel %d (%s), RSSI %d dBm\n", (int)w.channel,
           gw_prov_band_name(w.channel), w.rssi_valid ? (int)w.rssi : 0);
    gw_sdk_log_radio_caps();
}

/* ------------------------------------------------------------ actions */

static void push(struct followups *f, uint8_t ev, uint32_t arg)
{
    if (f->count < FOLLOWUP_MAX) {
        f->ev[f->count] = ev;
        f->arg[f->count] = arg;
        ++f->count;
    }
}

static void http_task(void *arg);

/* Arms the receive watch after a mode switch, when the STA is online. */
static void rxwatch_arm(const char *after)
{
    if (!s_sta_ip)
        return;
    s_rxwatch_after = after;
    gw_prov_rxwatch_arm(&s_rxwatch, gw_now_ms(), gw_sdk_sta_rx_frames());
    gw_sdk_sta_probe_gateway();
}

static void ap_stop(void)
{
    uint32_t start = gw_now_ms();

    s_ap_up = 0;
    s_http_run = 0;
    while (s_http_alive && gw_now_ms() - start < HTTP_STOP_WAIT_MS)
        vTaskDelay(pdMS_TO_TICKS(50));
    if (s_http_alive)
        printf("gw_prov: HTTP task still stopping\n");
    gw_sdk_ap_stop();
    lock();
    s_stations = -1;
    unlock();
    gateway_diag_event(GW_DIAG_AP_CLOSE, 0);
    printf("gw_prov: setup AP stopped\n");
    rxwatch_arm("AP close");
}

/* 0, or why the AP did not start: -1..-6 from gw_sdk_ap_start() (-6: STA on
 * a DFS channel), -10 previous HTTP task alive, -11 low heap, -12 HTTP task. */
static int ap_start_inner(void)
{
    uint32_t heap = gw_sdk_free_heap();
    int e;

    if (s_http_alive) {
        printf("gw_prov: previous HTTP task still running\n");
        return -10;
    }
    if (heap < AP_MIN_FREE_HEAP) {
        printf("gw_prov: free heap %d below AP minimum\n", (int)heap);
        return -11;
    }
    if ((e = gw_sdk_ap_start(s_ap_ssid, s_ap_ssid_len)) != 0)
        return e < 0 ? e : -1;
    lock();
    s_network_count = 0;
    ++s_generation;
    unlock();
    s_http_run = 1;
    s_http_alive = 1;
    if (xTaskCreate(http_task, "gw_http", HTTP_STACK_WORDS, NULL, HTTP_PRIORITY, NULL) != pdPASS) {
        s_http_alive = 0;
        s_http_run = 0;
        gw_sdk_ap_stop();
        printf("gw_prov: HTTP task create failed\n");
        return -12;
    }
    s_ap_up = 1;
    printf("gw_prov: free heap %d after AP start\n", (int)gw_sdk_free_heap());
    return 0;
}

static int ap_start(void)
{
    int e = ap_start_inner();

    s_ap_start_error = e;
    if (e != 0) {
        gateway_diag_event(GW_DIAG_AP_FAIL, (unsigned long)-e);
        return -1;
    }
    sample_wifi();
    lock();
    s_stations = 0;
    unlock();
    s_station_poll_ms = gw_now_ms();
    gateway_diag_event(GW_DIAG_AP_OPEN, (unsigned long)gw_sdk_ap_channel());
    gateway_diag_event(GW_DIAG_STA_CHANNEL, (unsigned long)s_wifi.channel);
    rxwatch_arm("AP open");
    return 0;
}

static void join_saved(struct followups *f)
{
    struct gw_prov_record rec;
    uint32_t reason, ip = 0;
    int result, hint;

    s_sta_ip = 0;
    result = gw_prov_record_load(&gw_prov_flash_ops, &rec);
    if (result != GW_PROV_RECORD_OK) {
        gw_secure_zero(&rec, sizeof(rec));
        push(f, GWE_JOIN_FAIL, result == GW_PROV_RECORD_CAPACITY ?
             GW_STORE_ERR_CAPACITY : GW_STORE_ERR_IO);
        return;
    }
    /* Channel hint only for the first boot attempt; later ones scan fully. */
    hint = s_fsm.state == GWP_STA_JOIN && s_fsm.boot_attempts <= 1;
    reason = gw_sdk_join(&rec, hint, &ip, NULL);
    gw_secure_zero(&rec, sizeof(rec));
    if (reason) {
        push(f, GWE_JOIN_FAIL, reason);
    } else {
        s_sta_ip = ip;
        report_joined();
        push(f, GWE_JOIN_OK, 0);
    }
}

static void join_trial(struct followups *f)
{
    struct gw_prov_record rec;
    uint32_t id;
    uint32_t reason, ip = 0;
    uint8_t channel = 0;

    lock();
    id = s_save_slot.active_id;
    if (!gw_prov_save_copy(&s_save_slot, id, &rec)) {
        unlock();
        push(f, GWE_JOIN_FAIL, GW_STORE_ERR_IO);
        return;
    }
    unlock();
    s_sta_ip = 0;
    /* Let the 303 to /wait reach the phone before the radio may change channel. */
    vTaskDelay(pdMS_TO_TICKS(TRIAL_SETTLE_MS));
    gw_sdk_disconnect();
    reason = gw_sdk_join(&rec, 0, &ip, &channel);
    gw_secure_zero(&rec, sizeof(rec));
    if (reason) {
        push(f, GWE_JOIN_FAIL, reason);
    } else {
        lock();
        if (!gw_prov_save_set_channel(&s_save_slot, id, channel))
            reason = GW_STORE_ERR_IO;
        unlock();
        if (reason)
            push(f, GWE_JOIN_FAIL, reason);
        else {
            s_sta_ip = ip;
            report_joined();
            push(f, GWE_JOIN_OK, 0);
        }
    }
}

static void commit(struct followups *f)
{
    struct gw_prov_record rec;
    uint32_t id;
    int result;

    lock();
    id = s_save_slot.active_id;
    if (!gw_prov_save_copy(&s_save_slot, id, &rec)) {
        unlock();
        push(f, GWE_COMMIT_FAIL, GW_STORE_ERR_IO);
        return;
    }
    unlock();
    result = gw_prov_record_save(&gw_prov_flash_ops, &rec);
    gw_secure_zero(&rec, sizeof(rec));
    printf("gw_prov: credential commit result %d\n", result);
    if (result == GW_PROV_RECORD_OK)
        push(f, GWE_COMMIT_OK, 0);
    else
        push(f, GWE_COMMIT_FAIL, result == GW_PROV_RECORD_CAPACITY ?
             GW_STORE_ERR_CAPACITY : GW_STORE_ERR_IO);
}

static void execute(const struct gw_prov_actions *out, struct followups *f)
{
    int result;

    gw_led_set_pattern(out->led_pattern);
    s_wake_ms = out->wake_in_ms;
    if (out->stop_ap && s_ap_up)
        ap_stop();
    if (out->start_ap && ap_start() != 0)
        push(f, GWE_AP_FAIL, 0);
    if (out->scan && s_ap_up)
        (void)gw_sdk_scan_start();
    if (out->join_saved)
        join_saved(f);
    if (out->join_trial)
        join_trial(f);
    if (out->commit)
        commit(f);
    if (out->erase) {
        result = gw_prov_record_erase(&gw_prov_flash_ops);
        printf("gw_prov: forget Wi-Fi, erase result %d\n", result);
    }
    if (out->reboot) {
        printf("gw_prov: rebooting\n");
        vTaskDelay(pdMS_TO_TICKS(REBOOT_SETTLE_MS));
        gw_sdk_reboot();
    }
}

/* ------------------------------------------------------------ test hooks */

static int is_test_event(uint8_t ev)
{
    return ev == GWE_TEST_AP_OPEN || ev == GWE_TEST_AP_CLOSE || ev == GWE_TEST_DROP;
}

static void test_reply(uint32_t seq, int code, const char *text)
{
    lock();
    s_test_reply_seq = seq;
    s_test_code = code;
    copy_line(s_test_reply, sizeof(s_test_reply), text);
    unlock();
    xSemaphoreGive(s_test_done);
}

static void dispatch(uint8_t ev, uint32_t arg, uint32_t at);
static void force_link_lost(void);

/* The verdict of a test event, after its actions and their followups ran.
 * A drop test replies first, then disconnects the STA after
 * GW_PROV_TEST_DROP_DELAY_MS and feeds the same GWE_LINK_LOST as
 * supervise() does for a real loss; the FSM then rejoins the saved network
 * with the STA_RETRY backoff (2 s, 5 s, 10 s, ...). */
static void test_finish(uint8_t ev, uint32_t seq, const struct gw_prov_actions *out)
{
    char buf[TEST_REPLY_MAX];
    struct text t = { buf, sizeof(buf), 0 };
    int state, code = 1;

    buf[0] = '\0';
    lock();
    state = s_fsm.state;
    unlock();
    if (ev == GWE_TEST_AP_OPEN && out->start_ap && s_ap_up) {
        code = 0;
        text_s(&t, "setup AP open on channel ");
        text_d(&t, gw_sdk_ap_channel());
        text_s(&t, " (");
        text_s(&t, gw_prov_band_name(gw_sdk_ap_channel()));
        text_s(&t, "), STA channel ");
        text_d(&t, s_wifi.channel);
        text_s(&t, " (");
        text_s(&t, gw_prov_band_name(s_wifi.channel));
        text_s(&t, ")\n");
    } else if (ev == GWE_TEST_AP_OPEN && out->start_ap) {
        code = -1;
        text_s(&t, s_ap_start_error == -6 ? "setup AP refused: STA on a DFS channel (error " :
                                            "setup AP did not start (error ");
        text_d(&t, s_ap_start_error);
        text_s(&t, ")\n");
    } else if (ev == GWE_TEST_AP_CLOSE && out->stop_ap) {
        code = 0;
        text_s(&t, "setup AP closed\n");
    } else if (ev == GWE_TEST_DROP && out->drop_sta) {
        code = 0;
        text_s(&t, "dropping the STA link in ");
        text_d(&t, (int)GW_PROV_TEST_DROP_DELAY_MS);
        text_s(&t, " ms; rejoin with the stored credentials after 2 s, 5 s, 10 s, ...\n");
    } else {
        text_s(&t, ev == GWE_TEST_AP_OPEN ? "refused: setup AP already open or busy, state " :
                   ev == GWE_TEST_AP_CLOSE ? "refused: no button or fallback AP to close, state " :
                   "refused: only while online without the setup portal in use, state ");
        text_s(&t, gw_prov_state_name(state));
        text_s(&t, "\n");
    }
    test_reply(seq, code, buf);
    if (ev != GWE_TEST_DROP || !out->drop_sta)
        return;
    vTaskDelay(pdMS_TO_TICKS(GW_PROV_TEST_DROP_DELAY_MS));
    gateway_diag_event(GW_DIAG_WIFI_DROP_TEST, 0);
    printf("gw_prov: drop test: disconnecting the STA (simulated link loss)\n");
    force_link_lost();
}

/* Disconnects the STA and feeds the same GWE_LINK_LOST as supervise() does
 * for a loss the driver reports; the FSM then rejoins the saved network
 * with the STA_RETRY backoff. */
static void force_link_lost(void)
{
    gw_sdk_disconnect();
    s_sta_ip = 0;
    gateway_diag_event(GW_DIAG_STA_LINK_LOST, 0);
    printf("gw_prov: STA link lost\n");
    dispatch(GWE_LINK_LOST, 0, gw_now_ms());
}

/* One step of the receive watch, from the manager loop (every <= 200 ms).
 * A scan moves the radio off the STA channel: those periods do not count. */
static void rxwatch_poll(void)
{
    uint32_t now = gw_now_ms();
    int was_active = s_rxwatch.active;
    int after_s = (int)((now - s_rxwatch.armed_ms) / 1000u);

    switch (gw_prov_rxwatch_step(&s_rxwatch, now, gw_sdk_sta_rx_frames(),
                                 !s_sta_ip || gw_sdk_scan_busy())) {
    case GW_RXW_PROBE:
        gw_sdk_sta_probe_gateway();
        break;
    case GW_RXW_LOST:
        gateway_diag_event(GW_DIAG_STA_RX_STALL, (unsigned long)after_s);
        printf("gw_prov: STA received nothing for %d ARP probes of the gateway, %d s after "
               "the %s; rejoining\n", (int)GW_PROV_RXWATCH_SILENT, after_s, s_rxwatch_after);
        force_link_lost();
        break;
    default:
        if (was_active && !s_rxwatch.active)
            printf("gw_prov: STA still receiving %d s after the %s\n", after_s,
                   s_rxwatch_after);
        break;
    }
}

static void dispatch(uint8_t ev, uint32_t arg, uint32_t at)
{
    struct followups f;
    struct gw_prov_actions out;
    unsigned i;

    /* The FSM clock must never run backwards (queued events keep post time). */
    if (at - s_last_now >= 0x80000000u)
        at = s_last_now;
    s_last_now = at;

    if (ev == GWE_BUTTON_OTA) {
        /* Not an FSM transition: the update runs in its own task (gw_ota.c),
         * only while the STA is connected and no other OTA runs. */
        gw_ota_button();
        return;
    }

    lock();
    if (ev == GWE_SAVE && !gw_prov_save_matches(&s_save_slot, arg)) {
        unlock();
        return;
    }
    gw_prov_fsm_event(&s_fsm, (enum gw_prov_event)ev, arg, at, &out);
    /* tyzb1-v1.0: name what closed the setup AP and log button presses (event numbers
     * are enum gw_prov_event: 2 short press, 17 AP start failure, 22 POST /ap/close; a TICK (0)
     * means a timer: idle timeout or fallback close). */
    if (out.stop_ap)
        printf("gw_prov: AP stop on event %d arg %d\n", (int)ev, (int)arg);
    else if (ev >= GWE_BUTTON_SHORT && ev <= GWE_BUTTON_FORGET)
        printf("gw_prov: button event %d\n", (int)ev);
    if (ev == GWE_SAVE) {
        s_save_accepted = out.join_trial;
        if (!out.join_trial)
            release_trial_locked(arg);
        xSemaphoreGive(s_save_done);
    }
    unlock();

    f.count = 0;
    execute(&out, &f);
    for (i = 0; i < f.count; ++i)
        dispatch(f.ev[i], f.arg[i], gw_now_ms());
    if (ev == GWE_SAVE) {
        lock();
        release_trial_locked(arg);
        unlock();
    }
    if (is_test_event(ev))
        test_finish(ev, arg, &out);
}

static void supervise(void)
{
    size_t count = 0;
    uint32_t ip = s_sta_ip;

    if (gw_sdk_scan_poll(s_scan_buffer, GW_HTTP_MAX_NETWORKS, &count)) {
        lock();
        memcpy(s_networks, s_scan_buffer, count * sizeof(s_networks[0]));
        s_network_count = count;
        ++s_generation;
        unlock();
        printf("gw_prov: scan found %d networks\n", (int)count);
    }
    if (ip) {
        uint32_t now_ip = gw_sdk_sta_netif_ip();

        if (!gw_sdk_sta_link_ok() || now_ip == 0) {
            s_sta_ip = 0;
            gateway_diag_event(GW_DIAG_STA_LINK_LOST, 0);
            printf("gw_prov: STA link lost\n");
            dispatch(GWE_LINK_LOST, 0, gw_now_ms());
        } else if (now_ip != ip) {
            /* DHCP renewal moved the address: the bridge rebinds on its own. */
            s_sta_ip = now_ip;
        }
    }
}

static void manager_task(void *arg)
{
    struct gw_prov_record rec;
    struct prov_msg m;
    int result;

    (void)arg;
    gw_sdk_wifi_wait_up();
    gw_sdk_autoreconnect_off();
    gw_sdk_register_events();
    s_ap_ssid_len = gw_sdk_ap_ssid(s_ap_ssid);

    result = gw_prov_record_load(&gw_prov_flash_ops, &rec);
    gw_secure_zero(&rec, sizeof(rec));
    printf("gw_prov: " GW_BOARD_ID " " GW_PROV_FW_VERSION ", stored Wi-Fi %s (%d)\n",
           result == GW_PROV_RECORD_OK ? "present" : "absent", result);
    lock();
    gw_prov_fsm_init(&s_fsm, result == GW_PROV_RECORD_OK, s_boot_ms);
    unlock();
    s_last_now = s_boot_ms;
    if (result == GW_PROV_RECORD_CAPACITY || result == GW_PROV_RECORD_IO)
        dispatch(GWE_STORE_FAIL, result == GW_PROV_RECORD_CAPACITY ?
                 GW_STORE_ERR_CAPACITY : GW_STORE_ERR_IO, s_boot_ms);

    for (;;) {
        uint32_t wait = s_wake_ms < LOOP_MAX_WAIT_MS ? s_wake_ms : LOOP_MAX_WAIT_MS;

        if (xQueueReceive(s_queue, &m, pdMS_TO_TICKS(wait)) == pdTRUE)
            dispatch(m.ev, m.arg, m.at);
        else
            dispatch(GWE_TICK, 0, gw_now_ms());
        supervise();
        rxwatch_poll();
        if (s_ap_up && gw_now_ms() - s_station_poll_ms >= STATION_POLL_MS) {
            int stations = gw_sdk_ap_station_count();

            s_station_poll_ms = gw_now_ms();
            lock();
            s_stations = (int16_t)(stations < 0 ? -1 : stations > 255 ? 255 : stations);
            unlock();
            if (stations >= 0)
                dispatch(GWE_AP_STATIONS, (uint32_t)stations, s_station_poll_ms);
        }
        if (s_sta_ip && gw_now_ms() - s_wifi_sample_ms >= WIFI_SAMPLE_MS)
            sample_wifi();
    }
}

void gw_prov_start(void)
{
    s_boot_ms = gw_now_ms();
    s_lock = xSemaphoreCreateMutex();
    s_save_done = xSemaphoreCreateBinary();
    s_test_done = xSemaphoreCreateBinary();
    s_queue = xQueueCreate(QUEUE_LENGTH, sizeof(struct prov_msg));
    if (!s_lock || !s_save_done || !s_test_done || !s_queue) {
        printf("gw_prov: RTOS object allocation failed\n");
        return;
    }
    gw_led_init();
    if (xTaskCreate(manager_task, "gw_prov", MANAGER_STACK_WORDS, NULL,
                    MANAGER_PRIORITY, NULL) != pdPASS)
        printf("gw_prov: manager task create failed\n");
    /* Boot confirmation, rollback and watchdog first: OTA requests are
     * refused until it has decided this boot (tyzb1-v1.0). */
    gw_boot_begin();
    /* LAN OTA listener on <STA IP>:GW_OTA_LISTEN_PORT. */
    gw_ota_start();
    /* Zeroconf for Home Assistant ZHA (_zigbee-coordinator._tcp, :80). */
    gw_mdns_start();
}

/* ------------------------------------------------------------ test API */

int gw_prov_test(enum gw_prov_test test, char *reply, size_t cap)
{
    static const uint8_t events[] = { GWE_TEST_AP_OPEN, GWE_TEST_AP_CLOSE, GWE_TEST_DROP };
    uint32_t seq;
    int code = -1;

    if (!reply || cap < 2 || (unsigned)test >= sizeof(events) || !s_queue || !s_test_done)
        return -1;
    reply[0] = '\0';
    lock();
    seq = ++s_test_seq;
    if (seq == 0)
        seq = ++s_test_seq;
    unlock();
    (void)xSemaphoreTake(s_test_done, 0);
    if (gw_prov_post(events[test], seq) != 0) {
        copy_line(reply, cap, "error: manager queue full\n");
        return -1;
    }
    (void)xSemaphoreTake(s_test_done, pdMS_TO_TICKS(GW_PROV_TEST_WAIT_MS));
    lock();
    if (s_test_reply_seq == seq) {
        copy_line(reply, cap, s_test_reply);
        code = s_test_code;
    }
    unlock();
    if (code == -1 && !reply[0])
        copy_line(reply, cap, "error: no verdict from the manager (busy joining?)\n");
    return code;
}

int gw_prov_wifi_text(char *out, size_t cap)
{
    struct gw_wifi_view v;
    uint32_t now = gw_now_ms();

    memset(&v, 0, sizeof(v));
    v.sta_up = s_sta_ip != 0;
    v.ap_up = s_ap_up != 0;
    v.ap_channel = (int16_t)gw_sdk_ap_channel();
    lock();
    v.sta_channel = v.sta_up ? s_wifi.channel : 0;
    v.rssi = s_wifi.rssi;
    v.rssi_valid = v.sta_up && s_wifi.rssi_valid;
    v.sample_age_ms = now - s_wifi.at;
    v.stations = v.ap_up ? s_stations : -1;
    v.state = (uint8_t)s_fsm.state;
    v.ap_reason = (uint8_t)s_fsm.ap_reason;
    v.online = s_fsm.online;
    v.join_in_flight = s_fsm.join_in_flight;
    v.retry_step = s_fsm.retry_step;
    v.next_join_ms = gw_prov_fsm_next_join_ms(&s_fsm, now);
    unlock();
    return gw_prov_wifi_format(out, cap, &v);
}

/* ------------------------------------------------------------ HTTP */

struct http_ctx {
    char request[GW_HTTP_MAX_REQUEST];
    char chunk[CHUNK_SIZE];
    size_t chunk_len;
    int fd;
    int failed;
    struct gw_view view;
    struct gw_scan_entry networks[GW_HTTP_MAX_NETWORKS];
    uint8_t trial_ssid[32];
};

static int send_all(int fd, const char *p, size_t n)
{
    while (n) {
        int sent = send(fd, p, n, 0);

        if (sent <= 0)
            return -1;
        p += sent;
        n -= (size_t)sent;
    }
    return 0;
}

static int flush_chunk(struct http_ctx *c)
{
    if (!c->failed && c->chunk_len && send_all(c->fd, c->chunk, c->chunk_len) != 0)
        c->failed = 1;
    c->chunk_len = 0;
    return c->failed ? -1 : 0;
}

static int emit_chunk(void *ctx, const char *p, size_t n)
{
    struct http_ctx *c = ctx;

    while (n && !c->failed) {
        size_t room = sizeof(c->chunk) - c->chunk_len;
        size_t take = n < room ? n : room;

        memcpy(c->chunk + c->chunk_len, p, take);
        c->chunk_len += take;
        p += take;
        n -= take;
        if (c->chunk_len == sizeof(c->chunk))
            (void)flush_chunk(c);
    }
    return c->failed ? -1 : 0;
}

static void put_text(struct http_ctx *c, const char *s)
{
    (void)emit_chunk(c, s, strlen(s));
}

static void put_number(struct http_ctx *c, uint32_t value)
{
    char digits[10];
    size_t pos = sizeof(digits);

    do {
        digits[--pos] = (char)('0' + value % 10u);
        value /= 10u;
    } while (value);
    (void)emit_chunk(c, digits + pos, sizeof(digits) - pos);
}

static void put_head(struct http_ctx *c, const char *status, const char *type,
                     uint32_t length, const char *location)
{
    put_text(c, "HTTP/1.1 ");
    put_text(c, status);
    put_text(c, "\r\nCache-Control: no-store\r\nConnection: close\r\n");
    if (location) {
        put_text(c, "Location: ");
        put_text(c, location);
        put_text(c, "\r\n");
    }
    if (type) {
        put_text(c, "Content-Type: ");
        put_text(c, type);
        put_text(c, "\r\n");
    }
    put_text(c, "Content-Length: ");
    put_number(c, length);
    put_text(c, "\r\n\r\n");
}

static void redirect(struct http_ctx *c, const char *status, const char *location)
{
    put_head(c, status, NULL, 0, location);
    (void)flush_chunk(c);
}

static void snapshot(struct http_ctx *c)
{
    uint32_t now = gw_now_ms();

    lock();
    memset(&c->view, 0, sizeof(c->view));
    c->view.state = s_fsm.state;
    c->view.reason = s_fsm.last_error;
    c->view.ip_be = s_sta_ip;
    c->view.lock_seconds = gw_prov_fsm_lock_seconds(&s_fsm, now);
    c->view.close_seconds = gw_prov_fsm_commit_seconds(&s_fsm, now);
    c->view.generation = s_generation;
    memcpy(c->networks, s_networks, s_network_count * sizeof(s_networks[0]));
    c->view.networks = c->networks;
    c->view.network_count = s_network_count;
    memcpy(c->trial_ssid, s_trial_ssid, s_trial_ssid_len);
    c->view.trial_ssid = c->trial_ssid;
    c->view.trial_ssid_len = s_trial_ssid_len;
    unlock();
}

typedef int (*page_fn)(gw_emit_fn emit, void *ctx, const struct gw_view *v);

static void page(struct http_ctx *c, const char *status, page_fn render)
{
    int length = render(NULL, NULL, &c->view);

    if (length < 0) {
        put_head(c, "500 Internal Server Error", NULL, 0, NULL);
    } else {
        put_head(c, status, "text/html; charset=utf-8", (uint32_t)length, NULL);
        (void)render(emit_chunk, c, &c->view);
    }
    (void)flush_chunk(c);
}

static void status_json(struct http_ctx *c)
{
    char json[GW_HTTP_MAX_STATUS + 1];
    int length = gw_render_status_json(json, sizeof(json), &c->view);

    if (length < 0)
        length = 0;
    put_head(c, "200 OK", "application/json", (uint32_t)length, NULL);
    (void)emit_chunk(c, json, (size_t)length);
    (void)flush_chunk(c);
}

static int field(const struct gw_http_req *req, const char *key, uint8_t *out, size_t cap)
{
    if (req->form == GW_HTTP_FORM_URLENCODED)
        return gw_form_field(req->body, req->body_len, key, out, cap);
    if (req->form == GW_HTTP_FORM_MULTIPART)
        return gw_multipart_field(req, key, out, cap);
    return -1;
}

static int parse_decimal(const uint8_t *p, int n, uint32_t *value)
{
    uint32_t v = 0;
    int i;

    if (n <= 0 || n > 9)
        return -1;
    for (i = 0; i < n; ++i) {
        if (p[i] < '0' || p[i] > '9')
            return -1;
        v = v * 10u + (uint32_t)(p[i] - '0');
    }
    *value = v;
    return 0;
}

static int span_is(const uint8_t *p, int n, const char *s)
{
    size_t len = strlen(s);

    return n >= 0 && (size_t)n == len && memcmp(p, s, len) == 0;
}

static int is_hex_digit(uint8_t c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

/* Same acceptance rules as gw_prov_record.c, checked before any join. */
static int passphrase_ok(uint8_t security, const uint8_t *pass, int n)
{
    int i;

    if (security == GW_SEC_OPEN)
        return n == 0;
    if (n < 8 || n > 64 || (n == 64 && security == GW_SEC_WPA3_SAE))
        return 0;
    for (i = 0; i < n; ++i) {
        if (n == 64 ? !is_hex_digit(pass[i]) : (pass[i] < ' ' || pass[i] > '~'))
            return 0;
    }
    return 1;
}

/* Returns 1 if the manager accepted the trial join. */
static int handle_save(struct http_ctx *c, const struct gw_http_req *req)
{
    struct gw_prov_record rec;
    uint8_t choice[8], gen[10], sec[8];
    int n_choice, n_gen, n_pass, n_ssid, n_sec, accepted = 0;
    uint32_t index = 0, generation = 0, id;

    memset(&rec, 0, sizeof(rec));
    n_choice = field(req, "n", choice, sizeof(choice));
    n_pass = field(req, "pass", rec.pass, sizeof(rec.pass));
    if (n_choice <= 0 || n_pass < 0)
        goto done;
    rec.pass_len = (uint8_t)n_pass;

    if (span_is(choice, n_choice, "manual")) {
        n_ssid = field(req, "ssid", rec.ssid, sizeof(rec.ssid));
        n_sec = field(req, "sec", sec, sizeof(sec));
        if (n_ssid <= 0 || n_sec < 0)
            goto done;
        rec.ssid_len = (uint8_t)n_ssid;
        rec.flags = GW_PROV_FLAG_MANUAL;
        if (span_is(sec, n_sec, "Open"))
            rec.security = GW_SEC_OPEN;
        else if (span_is(sec, n_sec, "WPA3"))
            rec.security = GW_SEC_WPA3_SAE;
        else if (span_is(sec, n_sec, "WPA2"))
            rec.security = GW_SEC_WPA2_AES;
        else if (n_sec == 0 || span_is(sec, n_sec, "Auto"))
            rec.security = rec.pass_len ? GW_SEC_WPA2_AES : GW_SEC_OPEN;
        else
            goto done;
    } else {
        n_gen = field(req, "g", gen, sizeof(gen));
        if (parse_decimal(choice, n_choice, &index) != 0 ||
            parse_decimal(gen, n_gen, &generation) != 0 ||
            generation != c->view.generation || index >= c->view.network_count)
            goto done;
        memcpy(rec.ssid, c->networks[index].ssid, c->networks[index].ssid_len);
        rec.ssid_len = c->networks[index].ssid_len;
        rec.security = c->networks[index].security;
        rec.channel_hint = c->networks[index].channel;
        if (rec.security == GW_SEC_OPEN) {
            /* A password typed for an open network is ignored. */
            gw_secure_zero(rec.pass, sizeof(rec.pass));
            rec.pass_len = 0;
        }
    }
    if (!rec.ssid_len || !passphrase_ok(rec.security, rec.pass, rec.pass_len))
        goto done;

    lock();
    if (!gw_prov_save_claim(&s_save_slot, &rec, &id)) {
        unlock();
        goto done;
    }
    s_save_accepted = 0;
    (void)xSemaphoreTake(s_save_done, 0);
    memcpy(s_trial_ssid, rec.ssid, rec.ssid_len);
    s_trial_ssid_len = rec.ssid_len;
    unlock();
    if (gw_prov_post(GWE_SAVE, id) == 0)
        (void)xSemaphoreTake(s_save_done, pdMS_TO_TICKS(SAVE_ACK_WAIT_MS));
    lock();
    accepted = s_save_accepted;
    if (!accepted)
        release_trial_locked(id); /* stale queued events no longer match */
    unlock();
    printf("gw_prov: save request (SSID length %d) %s\n", (int)rec.ssid_len,
           accepted ? "accepted" : "rejected");
done:
    gw_secure_zero(&rec, sizeof(rec));
    gw_secure_zero(choice, sizeof(choice));
    gw_secure_zero(sec, sizeof(sec));
    return accepted;
}

static void handle_client(struct http_ctx *c)
{
    struct timeval timeout = { GW_HTTP_RECV_MS / 1000u, (GW_HTTP_RECV_MS % 1000u) * 1000u };
    struct gw_http_req req;
    uint32_t started = gw_now_ms();
    size_t len = 0;
    int parsed = 1;

    c->chunk_len = 0;
    c->failed = 0;
    (void)setsockopt(c->fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    while (parsed == 1 && len < sizeof(c->request) &&
           !gw_http_deadline_expired(started, gw_now_ms())) {
        int n = recv(c->fd, c->request + len, sizeof(c->request) - len, 0);

        if (n <= 0)
            break;
        len += (size_t)n;
        parsed = gw_http_parse(c->request, len, &req);
    }
    (void)gw_prov_post(GWE_HTTP_ACTIVITY, 0);
    if (parsed != 0) {
        if (parsed < 0)
            put_head(c, "400 Bad Request", NULL, 0, NULL);
        else
            put_head(c, "408 Request Timeout", NULL, 0, NULL);
        (void)flush_chunk(c);
        goto done;
    }

    snapshot(c);
    switch (req.route) {
    case GW_HTTP_MAIN:
        page(c, "200 OK", gw_render_main);
        break;
    case GW_HTTP_WAIT:
        page(c, "200 OK", gw_render_wait);
        break;
    case GW_HTTP_STATUS:
        status_json(c);
        break;
    case GW_HTTP_SAVE:
        if (handle_save(c, &req)) {
            redirect(c, "303 See Other", "/wait");
        } else {
            snapshot(c);
            if (!c->view.reason && !c->view.lock_seconds)
                c->view.reason = GW_JOIN_ERR_INTERNAL;
            page(c, "400 Bad Request", gw_render_wait);
        }
        break;
    case GW_HTTP_SCAN:
        (void)gw_prov_post(GWE_RESCAN, 0);
        redirect(c, "303 See Other", "/");
        break;
    case GW_HTTP_FINISH:
        redirect(c, "303 See Other", "/wait");
        (void)gw_prov_post(GWE_FINISH, 0);
        break;
    case GW_HTTP_REDIRECT:
    default:
        redirect(c, "302 Found", "http://" GW_PROV_AP_HOST "/");
        break;
    }
done:
    gw_secure_zero(c->request, sizeof(c->request));
    gw_secure_zero(c->chunk, sizeof(c->chunk));
}

static void http_task(void *arg)
{
    struct http_ctx *c = pvPortMalloc(sizeof(*c));
    struct sockaddr_in address;
    int server = -1, listening = 0;

    (void)arg;
    if (!c)
        goto out;
    memset(c, 0, sizeof(*c));
    server = socket(AF_INET, SOCK_STREAM, 0);
    if (server < 0)
        goto out;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_port = htons(80);
    /* Bind the AP address only: the Zigbee bridge owns <STA IP>:80. */
    address.sin_addr.s_addr = gw_sdk_ap_ip();
    if (address.sin_addr.s_addr == 0 ||
        bind(server, (struct sockaddr *)&address, sizeof(address)) != 0 ||
        listen(server, 2) != 0) {
        goto out;
    }
    listening = 1;
    while (s_http_run) {
        struct timeval wait = { 0, 200000 };
        fd_set readable;

        FD_ZERO(&readable);
        FD_SET(server, &readable);
        if (select(server + 1, &readable, NULL, NULL, &wait) <= 0)
            continue;
        c->fd = accept(server, NULL, NULL);
        if (c->fd < 0)
            continue;
        handle_client(c);
        close(c->fd);
        c->fd = -1;
    }
out:
    if (!listening) {
        printf("gw_prov: HTTP listener failed\n");
        /* An AP without its page is useless: let the FSM close it (error LED). */
        (void)gw_prov_post(GWE_AP_FAIL, 0);
    }
    if (server >= 0)
        close(server);
    if (c) {
        gw_secure_zero(c, sizeof(*c));
        vPortFree(c);
    }
    s_http_alive = 0;
    vTaskDelete(NULL);
}
