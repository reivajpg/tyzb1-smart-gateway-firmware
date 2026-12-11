/*
 * Realtek AmebaD SDK adapter for the provisioning manager: guarded flash,
 * Wi-Fi STA/AP control, scan and link supervision. KM4 task context only.
 * Logs never contain an SSID or a password.
 */
#include "gw_prov_sdk.h"

#include <FreeRTOS.h>
#include <task.h>
#include <platform/platform_stdlib.h>

#include <wifi_conf.h>
#include <wifi_constants.h>
#include <lwip_netconf.h>
#include <lwip/netif.h>
#include <dhcp/dhcps.h>
#include <lwip/etharp.h>
#include <lwip/tcpip.h>
#include "flash_api.h"
#include "device_lock.h"
#include "rtl8721d_ota.h"

#include "gw_prov.h"
#include "gw_prov_config.h"
#include "gw_prov_flash_guard.h"
#include "gw_prov_fsm.h"
#include "gw_secure.h"

extern struct netif xnetif[NET_IF_NUM];
extern void dns_server_deinit(void);
/* fw/patches/0016: frames handed up on xnetif[0]. */
extern volatile u32_t gw_eth_rx_sta_frames;

#if GW_PROV_RECORD_A != GW_FLASH_GUARD_SECTOR_A || GW_PROV_RECORD_B != GW_FLASH_GUARD_SECTOR_B
#error "gw_prov_config.h record sectors differ from the flash guard (0x260000/0x261000)"
#endif

#define AP_READY_POLLS 40
#define AP_READY_POLL_MS 100
#define SCAN_TIMEOUT_MS 20000u
#define SCAN_STAGE_MAX 16u

uint32_t gw_now_ms(void)
{
    /* configTICK_RATE_HZ is 1000, so ticks are milliseconds and wrap as uint32_t. */
    return (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
}

/* ---------------------------------------------------------------- flash */

static flash_t s_flash;
static volatile uint32_t s_flash_refusals;

static int refuse(const char *op)
{
    ++s_flash_refusals;
    printf("gw_prov: flash %s refused by guard\n", op);
    return -1;
}

static int fl_read(uint32_t a, void *b, uint32_t n)
{
    int ok;

    if (!b || !gw_flash_guard_span_ok(a, n))
        return refuse("read");
    device_mutex_lock(RT_DEV_LOCK_FLASH);
    ok = flash_stream_read(&s_flash, a, n, (uint8_t *)b) == 1;
    device_mutex_unlock(RT_DEV_LOCK_FLASH);
    return ok ? 0 : -1;
}

static int fl_erase4k(uint32_t a)
{
    if (!gw_flash_guard_erase_ok(a))
        return refuse("erase");
    device_mutex_lock(RT_DEV_LOCK_FLASH);
    flash_erase_sector(&s_flash, a);
    device_mutex_unlock(RT_DEV_LOCK_FLASH);
    return 0;
}

static int fl_write(uint32_t a, const void *b, uint32_t n)
{
    int ok;

    if (!b || !gw_flash_guard_span_ok(a, n))
        return refuse("write");
    device_mutex_lock(RT_DEV_LOCK_FLASH);
    ok = flash_stream_write(&s_flash, a, n, (uint8_t *)b) == 1;
    device_mutex_unlock(RT_DEV_LOCK_FLASH);
    return ok ? 0 : -1;
}

static int fl_read_id(uint8_t jedec_id[3])
{
    int n;

    device_mutex_lock(RT_DEV_LOCK_FLASH);
    n = flash_read_id(&s_flash, jedec_id, 3);
    device_mutex_unlock(RT_DEV_LOCK_FLASH);
    return n == 3 ? 0 : -1;
}

const struct gw_prov_flash_ops gw_prov_flash_ops = {
    fl_read, fl_erase4k, fl_write, fl_read_id
};

uint32_t gw_prov_flash_refusals(void)
{
    return s_flash_refusals;
}

/* ---------------------------------------------------------------- Wi-Fi */

void gw_sdk_wifi_wait_up(void)
{
    while (!wifi_is_up(RTW_STA_INTERFACE))
        vTaskDelay(pdMS_TO_TICKS(100));
}

void gw_sdk_autoreconnect_off(void)
{
    /* The manager reconnects with its own unbounded backoff. */
    if (wifi_set_autoreconnect(RTW_AUTORECONNECT_DISABLE) < 0)
        printf("gw_prov: could not disable SDK auto-reconnect\n");
}

static void on_sta_assoc(char *buf, int len, int flags, void *user)
{
    (void)buf; (void)len; (void)flags; (void)user;
    (void)gw_prov_post(GWE_AP_ASSOC, 0);
}

static void on_sta_disassoc(char *buf, int len, int flags, void *user)
{
    (void)buf; (void)len; (void)flags; (void)user;
    (void)gw_prov_post(GWE_AP_DISASSOC, 0);
}

void gw_sdk_register_events(void)
{
    wifi_reg_event_handler(WIFI_EVENT_STA_ASSOC, on_sta_assoc, NULL);
    wifi_reg_event_handler(WIFI_EVENT_STA_DISASSOC, on_sta_disassoc, NULL);
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

size_t gw_sdk_ap_ssid(char *ssid)
{
    static const char digits[] = "01234567" "89ABCDEF";
    char mac[32];
    char tail[4] = { '0', '0', '0', '0' };
    size_t prefix = sizeof(GW_PROV_AP_SSID_PREFIX) - 1;
    size_t i, hex = 0;

    memset(mac, 0, sizeof(mac));
    /* Text form "xx:xx:xx:xx:xx:xx"; keep the last four hex digits. */
    if (wifi_get_mac_address(mac) >= 0) {
        for (i = 0; i < sizeof(mac) && mac[i]; ++i) {
            int v = hex_value(mac[i]);

            if (v < 0)
                continue;
            tail[0] = tail[1];
            tail[1] = tail[2];
            tail[2] = tail[3];
            tail[3] = digits[v];
            ++hex;
        }
    }
    if (hex < 4)
        printf("gw_prov: MAC unavailable, SSID tail 0000\n");
    memcpy(ssid, GW_PROV_AP_SSID_PREFIX, prefix);
    memcpy(ssid + prefix, tail, sizeof(tail));
    ssid[prefix + sizeof(tail)] = 0;
    return prefix + sizeof(tail);
}

/* Radio band capability, logged once after the first join (tyzb1-v1.0). The gateway's scan never
 * listed a 5 GHz network that a nearby phone saw: this tells whether the chip or its
 * factory channel plan is 2.4 GHz-only. Read-only driver queries. */
extern u8 rtw_get_band_type(void);
extern int rtw_chip_band_type_check(void);

void gw_sdk_log_radio_caps(void)
{
    static int logged;
    uint8_t plan = 0;
    int plan_ret;

    if (logged)
        return;
    logged = 1;
    plan_ret = wifi_get_channel_plan(&plan);
    printf("gw_prov: radio chip_2g_only=%d plan_band=%d band_type=%d channel_plan=0x%02x (ret %d)\n",
           rtw_chip_band_type_check(), (int)rtw_get_band_type(), (int)wifi_get_band_type(),
           (int)plan, plan_ret);
}

int gw_sdk_ap_station_count(void)
{
    /* rtw_maclist_t with room for more than AP_STA_NUM stations; only the
     * count is used, no address is printed or kept. */
    struct {
        unsigned int count;
        rtw_mac_t mac_list[16];
    } list;
    int n;

    memset(&list, 0, sizeof(list));
    list.count = 16;
    if (wifi_get_associated_client_list(&list, sizeof(list)) != RTW_SUCCESS)
        n = -1;
    else
        n = list.count <= 16u ? (int)list.count : -1;
    gw_secure_zero(&list, sizeof(list));
    return n;
}

int gw_sdk_sta_channel(void)
{
    /* wext_get_channel() stores one byte through the int pointer: start at
     * 0 and keep the low byte only. */
    int channel = 0;

    if (wifi_get_channel(&channel) != RTW_SUCCESS)
        return 0;
    return channel & 0xFF;
}

int gw_sdk_sta_rssi(int *rssi)
{
    int value = 0;

    if (!rssi || wifi_get_rssi(&value) != RTW_SUCCESS)
        return -1;
    *rssi = value;
    return 0;
}

static volatile int s_ap_channel;
static volatile int s_ap_error;

int gw_sdk_ap_channel(void)
{
    return s_ap_channel;
}

int gw_sdk_ap_last_error(void)
{
    return s_ap_error;
}

uint32_t gw_sdk_ap_ip(void)
{
    return ip_addr_get_ip4_u32(netif_ip_addr4(&xnetif[1]));
}

static int ap_start(const char *ssid_in, size_t ssid_len);

int gw_sdk_ap_start(const char *ssid_in, size_t ssid_len)
{
    int e = ap_start(ssid_in, ssid_len);

    s_ap_error = e;
    if (e != 0)
        s_ap_channel = 0;
    return e;
}

static int ap_start(const char *ssid_in, size_t ssid_len)
{
    char ssid[33];
    char pass[sizeof(GW_PROV_AP_PASSWORD)];
    unsigned char current[33];
    rtw_wifi_setting_t setting;
    int channel = 0, sta_channel = 0, linked, i, ready = 0;

    if (ssid_len == 0 || ssid_len > 32)
        return -1;
    memcpy(ssid, ssid_in, ssid_len);
    ssid[ssid_len] = 0;
    /* Review S9: one channel for both interfaces (no MCC). The AP follows a
     * linked STA, 5 GHz included; it is refused when the STA sits on a
     * channel where an AP may not start (DFS), instead of dragging the STA. */
    linked = gw_sdk_sta_link_ok();
    memset(&setting, 0, sizeof(setting));
    if (wifi_get_setting(WLAN0_NAME, &setting) == 0)
        channel = setting.channel;
    gw_secure_zero(&setting, sizeof(setting));
    if (linked) {
        sta_channel = gw_sdk_sta_channel();
        if (sta_channel)
            channel = sta_channel;
    }
    channel = gw_prov_ap_channel(linked, channel);
    if (channel < 0) {
        printf("gw_prov: setup AP refused, Wi-Fi client on a radar (DFS) channel %d (%s)\n",
               sta_channel, gw_prov_band_name(sta_channel));
        return -6;
    }

    if (wifi_set_mode(RTW_MODE_STA_AP) != 0) {
        printf("gw_prov: concurrent Wi-Fi mode failed\n");
        return -2;
    }
    memcpy(pass, GW_PROV_AP_PASSWORD, sizeof(pass));
    i = wifi_start_ap(ssid, RTW_SECURITY_WPA2_AES_PSK, pass, (int)ssid_len,
                      (int)sizeof(pass) - 1, channel);
    gw_secure_zero(pass, sizeof(pass));
    if (i != RTW_SUCCESS) {
        printf("gw_prov: AP start failed\n");
        (void)wifi_set_mode(RTW_MODE_STA);
        return -3;
    }
    for (i = 0; i < AP_READY_POLLS && !ready; ++i) {
        memset(current, 0, sizeof(current));
        if (wext_get_ssid(WLAN1_NAME, current) > 0 &&
            memcmp(current, ssid, ssid_len + 1) == 0)
            ready = 1;
        else
            vTaskDelay(pdMS_TO_TICKS(AP_READY_POLL_MS));
    }
    if (!ready) {
        printf("gw_prov: AP did not become ready\n");
        (void)wifi_set_mode(RTW_MODE_STA);
        return -4;
    }

    LwIP_UseStaticIP(&xnetif[1]);
    netif_set_up(&xnetif[1]);
    netif_set_link_up(&xnetif[1]);
    /* wifi_set_mode() ran dhcps_init() before the AP had its address. */
    dhcps_init(&xnetif[1]);
    /* dhcps_init() also starts the SDK DNS server (answers one example name on
     * ANY:53); replace it with the captive wildcard bound to the AP address. */
    dns_server_deinit();
    if (gw_dns_start(gw_sdk_ap_ip()) != 0) {
        printf("gw_prov: captive DNS failed\n");
        gw_sdk_ap_stop();
        return -5;
    }
    s_ap_channel = channel;
    printf("gw_prov: setup AP up on channel %d (%s, SSID length %d), STA %s on channel %d (%s)\n",
           channel, gw_prov_band_name(channel), (int)ssid_len, linked ? "linked" : "not linked",
           sta_channel, gw_prov_band_name(sta_channel));
    return 0;
}

void gw_sdk_ap_stop(void)
{
    s_ap_channel = 0;
    gw_dns_stop();
    if (wifi_set_mode(RTW_MODE_STA) != 0)
        printf("gw_prov: could not leave concurrent Wi-Fi mode\n");
}

static rtw_security_t join_security(uint8_t security)
{
    switch (security) {
    case GW_SEC_OPEN:
        return RTW_SECURITY_OPEN;
    case GW_SEC_WPA2_MIXED:
        return RTW_SECURITY_WPA2_MIXED_PSK;
    case GW_SEC_WPA_WPA2:
        return RTW_SECURITY_WPA_WPA2_MIXED_PSK;
    case GW_SEC_WPA3_SAE:
        return RTW_SECURITY_WPA3_AES_PSK;
    case GW_SEC_WPA2_AES:
    default:
        return RTW_SECURITY_WPA2_AES_PSK;
    }
}

static void clear_sta_address(void)
{
    ip4_addr_t zero;

    ip4_addr_set_zero(&zero);
    netif_set_addr(&xnetif[0], &zero, &zero, &zero);
}

uint32_t gw_sdk_join(const struct gw_prov_record *r, int use_hint, uint32_t *ip_be,
                     uint8_t *channel)
{
    char ssid[33];
    char pass[65];
    rtw_security_t security = join_security(r->security);
    rtw_wifi_setting_t setting;
    uint32_t reason = 0;
    int ret;

    *ip_be = 0;
    if (r->ssid_len == 0 || r->ssid_len > 32 || r->pass_len > 64)
        return GW_JOIN_ERR_INTERNAL;
    memcpy(ssid, r->ssid, r->ssid_len);
    ssid[r->ssid_len] = 0;
    memcpy(pass, r->pass, r->pass_len);
    pass[r->pass_len] = 0;

    if (use_hint && r->channel_hint >= 1 && r->channel_hint <= 165) {
        uint8_t hint = r->channel_hint;
        uint8_t config = PSCAN_ENABLE | PSCAN_FAST_SURVEY;

        (void)wifi_set_pscan_chan(&hint, &config, 1);
    }
    printf("gw_prov: joining (SSID length %d, security %d)\n", (int)r->ssid_len, (int)r->security);
    ret = wifi_connect(ssid, security, security == RTW_SECURITY_OPEN ? NULL : pass,
                       (int)r->ssid_len, (int)r->pass_len, 0, NULL);
    gw_secure_zero(pass, sizeof(pass));
    gw_secure_zero(ssid, sizeof(ssid));
    if (ret != RTW_SUCCESS) {
        int last = wifi_get_last_error();

        reason = last >= 1 && last <= 4 ? (uint32_t)last : GW_JOIN_ERR_CONNECT;
        printf("gw_prov: join failed, reason %d\n", (int)reason);
        return reason;
    }
    if (LwIP_DHCP(0, DHCP_START) != DHCP_ADDRESS_ASSIGNED) {
        /* LwIP_DHCP() falls back to a static address on timeout; never use it. */
        wifi_disconnect();
        clear_sta_address();
        printf("gw_prov: DHCP failed\n");
        return GW_JOIN_ERR_DHCP;
    }
    *ip_be = ip_addr_get_ip4_u32(netif_ip_addr4(&xnetif[0]));
    if (*ip_be == 0) {
        wifi_disconnect();
        return GW_JOIN_ERR_DHCP;
    }
    if (channel) {
        memset(&setting, 0, sizeof(setting));
        *channel = 0;
        if (wifi_get_setting(WLAN0_NAME, &setting) == 0 &&
            setting.channel >= 1 && setting.channel <= 165)
            *channel = (uint8_t)setting.channel;
        gw_secure_zero(&setting, sizeof(setting));
    }
    printf("gw_prov: joined\n");
    return 0;
}

void gw_sdk_disconnect(void)
{
    (void)wifi_disconnect();
    clear_sta_address();
}

int gw_sdk_sta_link_ok(void)
{
    return wifi_is_ready_to_transceive(RTW_STA_INTERFACE) == RTW_SUCCESS;
}

uint32_t gw_sdk_sta_netif_ip(void)
{
    return ip_addr_get_ip4_u32(netif_ip_addr4(&xnetif[0]));
}

uint32_t gw_sdk_sta_rx_frames(void)
{
    return (uint32_t)gw_eth_rx_sta_frames;
}

static volatile int s_probe_queued;

/* Runs in the lwIP thread: etharp_request() is not thread safe here
 * (LWIP_TCPIP_CORE_LOCKING 0). */
static void probe_gateway(void *ctx)
{
    struct netif *n = &xnetif[0];
    const ip4_addr_t *gw = netif_ip4_gw(n);

    (void)ctx;
    s_probe_queued = 0;
    if (netif_is_up(n) && netif_is_link_up(n) && !ip4_addr_isany(gw))
        (void)etharp_request(n, gw);
}

void gw_sdk_sta_probe_gateway(void)
{
    if (s_probe_queued)
        return;
    s_probe_queued = 1;
    if (tcpip_callback_with_block(probe_gateway, NULL, 0) != ERR_OK)
        s_probe_queued = 0;
}

uint32_t gw_sdk_free_heap(void)
{
    return (uint32_t)xPortGetFreeHeapSize();
}

void gw_sdk_reboot(void)
{
    ota_platform_reset();
}

/* ----------------------------------------------------------------- scan */

static struct gw_scan_entry s_stage[SCAN_STAGE_MAX];
static volatile size_t s_stage_count;
static volatile int s_scan_running;
static volatile int s_scan_complete;
static uint32_t s_scan_started;

static int scan_security(rtw_security_t s, uint8_t *out)
{
    switch (s) {
    case RTW_SECURITY_OPEN:
        *out = GW_SEC_OPEN;
        return 1;
    case RTW_SECURITY_WPA2_AES_PSK:
    case RTW_SECURITY_WPA2_AES_CMAC:
    case RTW_SECURITY_WPA2_WPA3_MIXED:
        *out = GW_SEC_WPA2_AES;
        return 1;
    case RTW_SECURITY_WPA2_TKIP_PSK:
    case RTW_SECURITY_WPA2_MIXED_PSK:
        *out = GW_SEC_WPA2_MIXED;
        return 1;
    case RTW_SECURITY_WPA_TKIP_PSK:
    case RTW_SECURITY_WPA_AES_PSK:
    case RTW_SECURITY_WPA_MIXED_PSK:
    case RTW_SECURITY_WPA_WPA2_TKIP_PSK:
    case RTW_SECURITY_WPA_WPA2_AES_PSK:
    case RTW_SECURITY_WPA_WPA2_MIXED_PSK:
        *out = GW_SEC_WPA_WPA2;
        return 1;
    case RTW_SECURITY_WPA3_AES_PSK:
        *out = GW_SEC_WPA3_SAE;
        return 1;
    default:
        /* WEP, enterprise, WPS and unknown networks are not offered. */
        return 0;
    }
}

/* RTW thread context: never blocks. */

/* The driver leaves rtw_scan_result.band at 0, which is RTW_802_11_BAND_5GHZ, for every network
 * (2.4 GHz networks on channels 1 and 6 were shown as "5G"). The channel
 * number decides: 1-14 are 2.4 GHz, 36 and above are 5 GHz. */
static int scan_is_5ghz(unsigned int channel)
{
    return channel > 14;
}

static rtw_result_t scan_result(rtw_scan_handler_result_t *result)
{
    const rtw_scan_result_t *ap;
    struct gw_scan_entry *e;
    uint8_t security;
    size_t i, n;

    if (!s_scan_running)
        return RTW_SUCCESS;
    if (result->scan_complete == RTW_TRUE) {
        s_scan_complete = 1;
        return RTW_SUCCESS;
    }
    ap = &result->ap_details;
    if (ap->SSID.len == 0 || ap->SSID.len > 32 || !scan_security(ap->security, &security))
        return RTW_SUCCESS;
    n = s_stage_count;
    for (i = 0; i < n; ++i) {
        e = &s_stage[i];
        if (e->ssid_len == ap->SSID.len && memcmp(e->ssid, ap->SSID.val, e->ssid_len) == 0) {
            if (ap->signal_strength > e->rssi) {
                e->rssi = ap->signal_strength;
                e->channel = (uint8_t)ap->channel;
                e->band_5ghz = scan_is_5ghz(ap->channel);
                e->security = security;
            }
            return RTW_SUCCESS;
        }
    }
    if (n >= SCAN_STAGE_MAX) {
        /* Keep the strongest: replace the weakest entry if this one is stronger. */
        size_t weakest = 0;

        for (i = 1; i < n; ++i) {
            if (s_stage[i].rssi < s_stage[weakest].rssi)
                weakest = i;
        }
        if (ap->signal_strength <= s_stage[weakest].rssi)
            return RTW_SUCCESS;
        e = &s_stage[weakest];
    } else {
        e = &s_stage[n];
        s_stage_count = n + 1;
    }
    memset(e, 0, sizeof(*e));
    memcpy(e->ssid, ap->SSID.val, ap->SSID.len);
    e->ssid_len = ap->SSID.len;
    e->security = security;
    e->rssi = ap->signal_strength;
    e->channel = (uint8_t)ap->channel;
    e->band_5ghz = scan_is_5ghz(ap->channel);
    return RTW_SUCCESS;
}

int gw_sdk_scan_start(void)
{
    if (s_scan_running)
        return 0;
    s_stage_count = 0;
    s_scan_complete = 0;
    s_scan_started = gw_now_ms();
    s_scan_running = 1;
    if (wifi_scan_networks(scan_result, NULL) != RTW_SUCCESS) {
        s_scan_running = 0;
        printf("gw_prov: scan start failed\n");
        return -1;
    }
    return 0;
}

int gw_sdk_scan_busy(void)
{
    return s_scan_running;
}

int gw_sdk_scan_poll(struct gw_scan_entry *out, size_t cap, size_t *count)
{
    size_t i, j, n;

    if (!s_scan_running)
        return 0;
    if (!s_scan_complete) {
        if (gw_now_ms() - s_scan_started < SCAN_TIMEOUT_MS)
            return 0;
        printf("gw_prov: scan timed out\n");
    }
    /* Stop accepting callbacks before reading the staging list. */
    s_scan_running = 0;
    n = s_stage_count < cap ? s_stage_count : cap;
    for (i = 0; i < n; ++i)
        out[i] = s_stage[i];
    /* Insertion sort by RSSI, strongest first (n <= 16). */
    for (i = 1; i < n; ++i) {
        struct gw_scan_entry key = out[i];

        for (j = i; j > 0 && out[j - 1].rssi < key.rssi; --j)
            out[j] = out[j - 1];
        out[j] = key;
    }
    *count = n;
    return 1;
}
