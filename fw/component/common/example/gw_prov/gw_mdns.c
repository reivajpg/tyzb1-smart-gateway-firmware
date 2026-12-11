/*
 * TYZB1 mDNS glue (see gw_mdns.h) on the SDK's lib_mdns.a (Apple
 * mDNSResponder core). One task: waits for the STA address, initialises the
 * responder once, registers the service, and re-announces the interfaces
 * whenever the STA address changes.
 */
#include "gw_mdns.h"

#include <FreeRTOS.h>
#include <task.h>
#include <platform/platform_stdlib.h>

#include <wifi_conf.h>
#include <mDNS/mDNS.h>
#include "socket_tcp_trx/gateway_diag.h"

#include "gw_prov.h"
#include "gw_prov_config.h"
#include "gw_prov_sdk.h"

#define MDNS_STACK_WORDS 1024
#define MDNS_PRIORITY (tskIDLE_PRIORITY + 1)
#define MDNS_POLL_MS 2000u
#define MDNS_RETRY_MS 30000u
#define MDNS_INSTANCE "TYZB1 Zigbee gateway"

static char s_hostname[] = GW_MDNS_HOSTNAME;

char *gw_mdns_hostname(void)
{
    return s_hostname;
}

/* Upper-case hex digits of the STA MAC ("xx:xx:..." text form); 12 or 0. */
static size_t mac_hex(char out[13])
{
    static const char digits[] = "01234567" "89ABCDEF";
    char mac[32];
    size_t i, n = 0;

    memset(mac, 0, sizeof(mac));
    out[0] = '\0';
    if (wifi_get_mac_address(mac) < 0)
        return 0;
    for (i = 0; i < sizeof(mac) && mac[i] && n < 12u; ++i) {
        char c = mac[i];
        int v = c >= '0' && c <= '9' ? c - '0' :
                c >= 'a' && c <= 'f' ? c - 'a' + 10 :
                c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;

        if (v >= 0)
            out[n++] = digits[v];
    }
    out[n] = '\0';
    return n == 12u ? n : 0;
}

static void txt_put(TXTRecordRef *txt, const char *key, const char *value)
{
    (void)TXTRecordSetValue(txt, key, (uint8_t)strlen(value), value);
}

static DNSServiceRef register_service(void)
{
    static char name[sizeof(MDNS_INSTANCE) + 8];
    static char type[] = "_zigbee-coordinator._tcp";
    static char domain[] = "local";
    static unsigned char buf[128];
    TXTRecordRef txt;
    DNSServiceRef ref;
    char serial[13];
    size_t n = sizeof(MDNS_INSTANCE) - 1;

    memcpy(name, MDNS_INSTANCE, n);
    name[n] = '\0';
    if (mac_hex(serial) == 0)
        memcpy(serial, "000000000000", 13);
    else {
        /* "... gateway 4D7DC0": unique per board, stable across boots. */
        name[n++] = ' ';
        memcpy(name + n, serial + 6, 6);
        name[n + 6] = '\0';
    }
    TXTRecordCreate(&txt, sizeof(buf), buf);
    txt_put(&txt, "radio_type", GW_MDNS_RADIO_TYPE);
    txt_put(&txt, "serial_number", serial);
    txt_put(&txt, "board", GW_BOARD_ID);
    txt_put(&txt, "fw", GW_PROV_FW_VERSION);
    ref = mDNSRegisterService(name, type, domain, (unsigned short)GW_BRIDGE_PORT, &txt);
    TXTRecordDeallocate(&txt);
    return ref;
}

static void mdns_task(void *arg)
{
    DNSServiceRef ref = NULL;
    uint32_t announced = 0, heap;
    int up = 0;

    (void)arg;
    for (;;) {
        uint32_t ip = gw_prov_sta_ip();

        if (!up && ip) {
            heap = gw_sdk_free_heap();
            if (mDNSResponderInit() != 0) {
                gateway_diag_event(GW_DIAG_MDNS_ERROR, 1);
                printf("gw_mdns: responder init failed\n");
                vTaskDelay(pdMS_TO_TICKS(MDNS_RETRY_MS));
                continue;
            }
            ref = register_service();
            if (!ref) {
                gateway_diag_event(GW_DIAG_MDNS_ERROR, 2);
                printf("gw_mdns: service registration failed\n");
                mDNSResponderDeinit();
                vTaskDelay(pdMS_TO_TICKS(MDNS_RETRY_MS));
                continue;
            }
            up = 1;
            announced = ip;
            gateway_diag_event(GW_DIAG_MDNS_UP, GW_BRIDGE_PORT);
            printf("gw_mdns: " GW_MDNS_HOSTNAME ".local _zigbee-coordinator._tcp port %d, heap %d -> %d\n",
                   (int)GW_BRIDGE_PORT, (int)heap, (int)gw_sdk_free_heap());
        } else if (up && ip != announced) {
            /* New or lost STA address: withdraw, then announce the current
             * interfaces (the responder reads their addresses again). */
            mDNSDeregisterAllInterfaces();
            if (ip)
                mDNSRegisterAllInterfaces();
            announced = ip;
            printf("gw_mdns: interfaces %s\n", ip ? "re-announced" : "withdrawn");
        }
        vTaskDelay(pdMS_TO_TICKS(MDNS_POLL_MS));
    }
}

void gw_mdns_start(void)
{
#if GW_MDNS_ENABLED
    if (xTaskCreate(mdns_task, "gw_mdns", MDNS_STACK_WORDS, NULL, MDNS_PRIORITY, NULL) != pdPASS)
        printf("gw_mdns: task create failed\n");
#endif
}
