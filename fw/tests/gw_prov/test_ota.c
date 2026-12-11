#include "gw_prov_ota.h"
#include "gw_prov_config.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static unsigned checks;
#define CHECK(x) do { assert(x); ++checks; } while (0)

static uint32_t ip(uint8_t a, uint8_t b, uint8_t c, uint8_t d)
{
    uint8_t bytes[4] = { a, b, c, d };
    uint32_t v;

    memcpy(&v, bytes, 4);
    return v;
}

static enum gw_ota_route parse(const char *s, struct gw_ota_target *t)
{
    memset(t, 0xA5, sizeof(*t));
    return gw_ota_parse_request(s, strlen(s), t);
}

static void request_defaults(void)
{
    struct gw_ota_target t;
    char text[GW_OTA_TARGET_TEXT];

    /* GET and POST /ota require a host and default to port 8000. */
    CHECK(parse("GET /ota?host=192.0.2.110 HTTP/1.1\r\nHost: x\r\n\r\n", &t) == GW_OTA_ROUTE_OTA);
    CHECK(t.host_be == ip(192, 0, 2, 110) && t.port == 8000u);
    CHECK(parse("POST /ota?host=192.0.2.110 HTTP/1.0\r\n", &t) == GW_OTA_ROUTE_OTA);
    CHECK(t.host_be == ip(192, 0, 2, 110) && t.port == GW_OTA_DEFAULT_PORT);
    CHECK(parse("GET /ota?host=192.0.2.110 HTTP/1.1\n", &t) == GW_OTA_ROUTE_OTA);   /* bare LF */
    CHECK(gw_ota_format_target(text, sizeof(text), &t) == 16);
    CHECK(strcmp(text, "192.0.2.110:8000") == 0);

    /* Port and host overrides, either order. */
    CHECK(parse("GET /ota?host=192.0.2.110&port=8123 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_OTA);
    CHECK(t.host_be == ip(192, 0, 2, 110) && t.port == 8123u);
    CHECK(parse("GET /ota?host=192.0.2.167 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_OTA);
    CHECK(t.host_be == ip(192, 0, 2, 167) && t.port == 8000u);
    CHECK(parse("POST /ota?host=198.51.100.5&port=1 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_OTA);
    CHECK(t.host_be == ip(198, 51, 100, 5) && t.port == 1u);
    CHECK(parse("GET /ota?port=65535&host=223.255.255.254 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_OTA);
    CHECK(t.host_be == ip(223, 255, 255, 254) && t.port == 65535u);
    CHECK(gw_ota_format_target(text, sizeof(text), &t) == 21);
    CHECK(strcmp(text, "223.255.255.254:65535") == 0);
    CHECK(parse("GET /ota?host=1.0.0.0 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_OTA);
    CHECK(gw_ota_format_ip(text, sizeof(text), t.host_be) == 7 && strcmp(text, "1.0.0.0") == 0);
    CHECK(gw_ota_format_ip(text, 15, t.host_be) == -1);
    CHECK(gw_ota_format_target(text, GW_OTA_TARGET_TEXT - 1, &t) == -1);

    /* Version routes. */
    CHECK(parse("GET / HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_VERSION);
    CHECK(parse("GET /version HTTP/1.0\r\n", &t) == GW_OTA_ROUTE_VERSION);
    CHECK(parse("POST /version HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_METHOD);
    CHECK(parse("GET /version?x=1 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("GET /otax HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_NOT_FOUND);
    CHECK(parse("GET /ota/ HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_NOT_FOUND);

    /* Rollback test flag (tyzb1-v1.0). */
    CHECK(parse("GET /ota?host=192.0.2.110 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_OTA && t.rollback_test == 0);
    CHECK(parse("POST /ota?host=192.0.2.110&rollback_test=1 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_OTA);
    CHECK(t.rollback_test == 1 && t.host_be == ip(192, 0, 2, 110) && t.port == 8000u);
    CHECK(parse("GET /ota?host=192.0.2.167&rollback_test=1&port=8001 HTTP/1.1\r\n", &t) ==
          GW_OTA_ROUTE_OTA);
    CHECK(t.rollback_test == 1 && t.host_be == ip(192, 0, 2, 167) && t.port == 8001u);
    CHECK(parse("GET /ota?host=192.0.2.110&rollback_test=0 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("GET /ota?host=192.0.2.110&rollback_test=11 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("GET /ota?host=192.0.2.110&rollback_test= HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("GET /ota?host=192.0.2.110&rollback_test HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("GET /ota?host=192.0.2.110&rollback_test=1&rollback_test=1 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("GET /ota?rollback_tes=1 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    /* tyzb1-v1.0: cut=K (rollback step 1..5) only with rollback_test=1. */
    CHECK(parse("GET /ota?host=192.0.2.110 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_OTA && t.cut == 0);
    CHECK(parse("GET /ota?host=192.0.2.110&rollback_test=1 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_OTA && t.cut == 0);
    {
        static const char *const ok[] = {
            "GET /ota?host=192.0.2.110&rollback_test=1&cut=1 HTTP/1.1\r\n",
            "POST /ota?host=192.0.2.110&cut=2&rollback_test=1 HTTP/1.1\r\n",
            "GET /ota?host=192.0.2.167&rollback_test=1&cut=3&port=8001 HTTP/1.1\r\n",
            "GET /ota?host=192.0.2.110&rollback_test=1&cut=4 HTTP/1.1\r\n",
            "GET /ota?host=192.0.2.110&port=8000&cut=5&rollback_test=1 HTTP/1.1\r\n",
        };
        unsigned k;

        for (k = 1; k <= GW_OTA_CUT_STEPS; ++k) {
            memset(&t, 0xA5, sizeof(t));
            CHECK(parse(ok[k - 1], &t) == GW_OTA_ROUTE_OTA);
            CHECK(t.cut == k && t.rollback_test == 1);
        }
    }
    CHECK(GW_OTA_CUT_STEPS == 5u);
    CHECK(parse("GET /ota?host=192.0.2.110&cut=1 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);   /* no test image */
    CHECK(parse("GET /ota?host=192.0.2.110&port=8000&cut=3 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("GET /ota?host=192.0.2.110&rollback_test=1&cut=0 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("GET /ota?host=192.0.2.110&rollback_test=1&cut=6 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("GET /ota?host=192.0.2.110&rollback_test=1&cut=9 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("GET /ota?host=192.0.2.110&rollback_test=1&cut=01 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("GET /ota?host=192.0.2.110&rollback_test=1&cut=12 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("GET /ota?host=192.0.2.110&rollback_test=1&cut= HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("GET /ota?host=192.0.2.110&rollback_test=1&cut HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("GET /ota?host=192.0.2.110&rollback_test=1&cut=a HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("GET /ota?host=192.0.2.110&rollback_test=1&cut=-1 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("GET /ota?host=192.0.2.110&rollback_test=1&cut=1&cut=2 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("GET /ota?host=192.0.2.110&rollback_test=1&cut=1&cut=1 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("GET /ota?host=192.0.2.110&rollback_test=1&cutx=1 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("GET /ota?host=192.0.2.110&rollback_test=1&cu=1 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("GET /ota/status?cut=1 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("POST /boot/rollback-test?cut=1 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);

    /* Boot state and tests. */
    CHECK(parse("GET /boot HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BOOT);
    CHECK(parse("POST /boot HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_METHOD);
    CHECK(parse("GET /boot?x=1 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("GET /boot/ HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_NOT_FOUND);
    CHECK(parse("GET /bootx HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_NOT_FOUND);
    CHECK(parse("POST /boot/rollback-test HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_ROLLBACK_TEST);
    CHECK(parse("GET /boot/rollback-test HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_METHOD);
    CHECK(parse("POST /boot/rollback-test?now=1 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("POST /boot/watchdog-test HTTP/1.0\r\n", &t) == GW_OTA_ROUTE_WATCHDOG_TEST);
    CHECK(parse("GET /boot/watchdog-test HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_METHOD);
    CHECK(parse("POST /boot/watchdog-test?x HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("POST /boot/other HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_NOT_FOUND);
    CHECK(parse("POST /boot/rollback-testx HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_NOT_FOUND);

    /* Status and reboot (tyzb1-v1.0). */
    /* tyzb1-v1.0 Wi-Fi test hooks: GET /wifi, POST /ap/open, /ap/close,
     * /wifi/drop-test; no query, other methods 405. */
    CHECK(parse("GET /wifi HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_WIFI);
    CHECK(parse("GET /wifi HTTP/1.0\r\n\r\n", &t) == GW_OTA_ROUTE_WIFI);
    CHECK(parse("POST /wifi HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_METHOD);
    CHECK(parse("GET /wifi?x=1 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("GET /wifix HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_NOT_FOUND);
    CHECK(parse("GET /wifi/ HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_NOT_FOUND);
    CHECK(parse("GET /WIFI HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_NOT_FOUND);
    CHECK(parse("POST /ap/open HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_AP_OPEN);
    CHECK(parse("POST /ap/open HTTP/1.0\r\n", &t) == GW_OTA_ROUTE_AP_OPEN);
    CHECK(parse("GET /ap/open HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_METHOD);
    CHECK(parse("PUT /ap/open HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_METHOD);
    CHECK(parse("POST /ap/open?x=1 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("POST /ap/openx HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_NOT_FOUND);
    CHECK(parse("POST /ap/close HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_AP_CLOSE);
    CHECK(parse("GET /ap/close HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_METHOD);
    CHECK(parse("POST /ap/close?now HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("POST /ap HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_NOT_FOUND);
    CHECK(parse("POST /ap/ HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_NOT_FOUND);
    CHECK(parse("POST /ap/other HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_NOT_FOUND);
    CHECK(parse("POST /wifi/drop-test HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_DROP_TEST);
    CHECK(parse("GET /wifi/drop-test HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_METHOD);
    CHECK(parse("POST /wifi/drop-test?s=5 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("POST /wifi/drop-testx HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_NOT_FOUND);
    CHECK(parse("POST /wifi/drop HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_NOT_FOUND);
    /* tyzb1-v1.0 ZS3L reset: POST, boot and flow both required, 0|1, once each. */
    CHECK(parse("POST /zigbee/reset?boot=0&flow=0 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_ZIGBEE_RESET);
    CHECK(t.zb_boot == 0 && t.zb_flow == 0);
    CHECK(parse("POST /zigbee/reset?flow=1&boot=1 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_ZIGBEE_RESET);
    CHECK(t.zb_boot == 1 && t.zb_flow == 1);
    CHECK(parse("POST /zigbee/reset?boot=1&flow=0 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_ZIGBEE_RESET);
    CHECK(t.zb_boot == 1 && t.zb_flow == 0);
    CHECK(parse("POST /zigbee/reset?boot=0&flow=1 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_ZIGBEE_RESET);
    CHECK(t.zb_boot == 0 && t.zb_flow == 1);
    CHECK(parse("GET /zigbee/reset?boot=0&flow=0 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_METHOD);
    CHECK(parse("POST /zigbee/reset HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("POST /zigbee/reset? HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("POST /zigbee/reset?boot=0 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("POST /zigbee/reset?flow=0 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("POST /zigbee/reset?boot=2&flow=0 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("POST /zigbee/reset?boot=0&flow=10 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("POST /zigbee/reset?boot=&flow=0 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("POST /zigbee/reset?boot=0&boot=1&flow=0 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("POST /zigbee/reset?boot=0&flow=0&x=1 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("POST /zigbee/reset?boot=0&flow=0& HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("POST /zigbee/reset?boot0&flow=0 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("POST /zigbee/resetx?boot=0&flow=0 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_NOT_FOUND);
    CHECK(parse("POST /zigbee HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_NOT_FOUND);
    CHECK(parse("POST /zigbee/reset?boot=0&flow=0&flow=1 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("POST /zigbee/reset?BOOT=1&flow=0 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("POST /zigbee/reset?boot=01&flow=0 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("POST /zigbee/reset/?boot=0&flow=0 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_NOT_FOUND);
    CHECK(parse("GET /ota/status HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_STATUS);
    CHECK(parse("GET /ota/status HTTP/1.0\r\n\r\n", &t) == GW_OTA_ROUTE_STATUS);
    CHECK(parse("POST /ota/status HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_METHOD);
    CHECK(parse("GET /ota/status?x=1 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("GET /ota/statusx HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_NOT_FOUND);
    CHECK(parse("GET /reboot HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_REBOOT);
    CHECK(parse("POST /reboot HTTP/1.0\r\n", &t) == GW_OTA_ROUTE_REBOOT);
    CHECK(parse("PUT /reboot HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_METHOD);
    CHECK(parse("GET /reboot?now=1 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("GET /reboot/ HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_NOT_FOUND);
    CHECK(parse("GET /REBOOT HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_NOT_FOUND);
    CHECK(parse("GET /OTA HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_NOT_FOUND);
    CHECK(parse("PUT /ota HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_METHOD);
    CHECK(parse("get /ota HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_METHOD);
    CHECK(parse("DELETE /nothing HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_METHOD);
}

static void request_rejects(void)
{
    static const char *const bad[] = {
        "GET /ota?host=192.0.2.110&port=0 HTTP/1.1\r\n", "GET /ota?host=192.0.2.110&port=65536 HTTP/1.1\r\n",
        "GET /ota?host=192.0.2.110&port=080 HTTP/1.1\r\n", "GET /ota?host=192.0.2.110&port=+80 HTTP/1.1\r\n",
        "GET /ota?host=192.0.2.110&port=-1 HTTP/1.1\r\n", "GET /ota?host=192.0.2.110&port= HTTP/1.1\r\n",
        "GET /ota?host=192.0.2.110&port=123456 HTTP/1.1\r\n", "GET /ota?host=192.0.2.110&port=8a HTTP/1.1\r\n",
        "GET /ota?host=192.0.2.110&port HTTP/1.1\r\n", "GET /ota? HTTP/1.1\r\n",
        "GET /ota?host=192.0.2.110&port=1&port=2 HTTP/1.1\r\n", "GET /ota?host=1.2.3.4&host=1.2.3.4 HTTP/1.1\r\n",
        "GET /ota?host=192.0.2.110&port=1& HTTP/1.1\r\n", "GET /ota?&port=1 HTTP/1.1\r\n",
        "GET /ota?file=x HTTP/1.1\r\n", "GET /ota?Port=1 HTTP/1.1\r\n",
        "GET /ota?host=1.2.3 HTTP/1.1\r\n", "GET /ota?host=1.2.3.4.5 HTTP/1.1\r\n",
        "GET /ota?host=1.2.3.256 HTTP/1.1\r\n", "GET /ota?host=01.2.3.4 HTTP/1.1\r\n",
        "GET /ota?host=1..3.4 HTTP/1.1\r\n", "GET /ota?host=1.2.3.4. HTTP/1.1\r\n",
        "GET /ota?host=.1.2.3 HTTP/1.1\r\n", "GET /ota?host=1.2.3.4x HTTP/1.1\r\n",
        "GET /ota?host=1234.2.3.4 HTTP/1.1\r\n", "GET /ota?host=gw.lan HTTP/1.1\r\n",
        "GET /ota?host=0.0.0.0 HTTP/1.1\r\n", "GET /ota?host=0.1.2.3 HTTP/1.1\r\n",
        "GET /ota?host=127.0.0.1 HTTP/1.1\r\n", "GET /ota?host=224.0.0.1 HTTP/1.1\r\n",
        "GET /ota?host=255.255.255.255 HTTP/1.1\r\n", "GET /ota?host=%31.2.3.4 HTTP/1.1\r\n",
        "GET /ota?port=1%26host=1.2.3.4 HTTP/1.1\r\n",
        "GET /ota HTTP/2\r\n", "GET /ota?host=192.0.2.110 HTTP/1.1 extra\r\n", "GET /ota\r\n",
        "GET  /ota HTTP/1.1\r\n", "GET ota HTTP/1.1\r\n", "GET /o\tta HTTP/1.1\r\n",
        "GET /ota?host=192.0.2.110 HTTP/1.1\r\r\n", "\r\n", "GET /ota\x80 HTTP/1.1\r\n"
    };
    struct gw_ota_target t;
    char big[GW_OTA_MAX_REQUEST + 8];
    size_t i;

    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i)
        CHECK(parse(bad[i], &t) == GW_OTA_ROUTE_BAD);

    /* Incomplete request line: wait, until the buffer limit. */
    CHECK(parse("GET /ota?host=192.0.2.110 HTTP/1.1", &t) == GW_OTA_NEED_MORE);
    CHECK(parse("", &t) == GW_OTA_NEED_MORE);
    memset(big, 'a', sizeof(big));
    CHECK(gw_ota_parse_request(big, GW_OTA_MAX_REQUEST - 1, &t) == GW_OTA_NEED_MORE);
    CHECK(gw_ota_parse_request(big, GW_OTA_MAX_REQUEST, &t) == GW_OTA_ROUTE_BAD);
    /* A line ending only after the limit is refused, too. */
    big[GW_OTA_MAX_REQUEST + 2] = '\n';
    CHECK(gw_ota_parse_request(big, sizeof(big), &t) == GW_OTA_ROUTE_BAD);
    CHECK(gw_ota_parse_request(NULL, 4, &t) == GW_OTA_ROUTE_BAD);
    CHECK(gw_ota_parse_request("GET /ota?host=192.0.2.110 HTTP/1.1\r\n", 36, NULL) == GW_OTA_ROUTE_BAD);
    CHECK(parse("GET /ota HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("POST /ota?port=8000 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);
    CHECK(parse("GET /ota?host=127.0.0.1 HTTP/1.1\r\n", &t) == GW_OTA_ROUTE_BAD);

    /* Address classes. */
    CHECK(gw_ota_host_ok(ip(192, 0, 2, 167)) && gw_ota_host_ok(ip(1, 0, 0, 0)));
    CHECK(gw_ota_host_ok(ip(223, 255, 255, 255)));
    CHECK(!gw_ota_host_ok(ip(0, 9, 9, 9)) && !gw_ota_host_ok(ip(127, 1, 1, 1)));
    CHECK(!gw_ota_host_ok(ip(224, 0, 0, 0)) && !gw_ota_host_ok(ip(240, 1, 1, 1)));
    CHECK(gw_ota_parse_ipv4("192.0.2.167", 11, &t.host_be) == 0 &&
          t.host_be == ip(192, 0, 2, 167));
    CHECK(gw_ota_parse_ipv4("192.0.2.167", 10, &t.host_be) == 0 &&
          t.host_be == ip(192, 0, 2, 16));
    CHECK(gw_ota_parse_ipv4("0.0.0.0", 7, &t.host_be) == 0 && t.host_be == 0);
    CHECK(gw_ota_parse_ipv4(NULL, 7, &t.host_be) == -1);
    CHECK(gw_ota_parse_ipv4(GW_OTA_HOST, sizeof(GW_OTA_HOST) - 1, &t.host_be) == -1);
}

static void gate(void)
{
    struct gw_ota_gate g = { 0 };

    CHECK(gw_ota_gate_try(&g, 0, 1) == GW_OTA_OFFLINE && !g.busy);
    /* An unconfirmed image cannot install another one (its fallback). */
    CHECK(gw_ota_gate_try(&g, 1, 0) == GW_OTA_UNCONFIRMED && !g.busy);
    CHECK(gw_ota_gate_try(&g, 0, 0) == GW_OTA_OFFLINE && !g.busy);
    CHECK(gw_ota_gate_try(&g, 1, 1) == GW_OTA_START && g.busy);
    CHECK(gw_ota_gate_try(&g, 1, 1) == GW_OTA_BUSY);   /* only one OTA at a time */
    CHECK(gw_ota_gate_try(&g, 0, 1) == GW_OTA_BUSY);
    CHECK(gw_ota_gate_try(&g, 1, 0) == GW_OTA_BUSY);
    gw_ota_gate_done(&g);
    CHECK(!g.busy && gw_ota_gate_try(&g, 1, 1) == GW_OTA_START);
}

/* ------------------------------------------------------------ file header */

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void file_header(uint8_t h[32], uint32_t image_len)
{
    memset(h, 0, 32);
    put32(h, 0xFFFFFFFFu);
    put32(h + 4, 1);
    memcpy(h + 8, "OTA1", 4);
    put32(h + 12, 24);
    put32(h + 16, 0x041B54BFu);
    put32(h + 20, image_len);
    put32(h + 24, 32);
    put32(h + 28, 0xFFFFFFFFu);
}

static void header_checks(void)
{
    uint8_t h[32];

    /* The header of the current build (688128-byte image). */
    file_header(h, 0xA8000u);
    CHECK(gw_ota_check_file_header(h, 32) == GW_OTA_OK);
    CHECK(gw_ota_check_file_header(h, 31) == GW_OTA_ERR_SHORT);
    CHECK(gw_ota_check_file_header(NULL, 32) == GW_OTA_ERR_SHORT);
    file_header(h, GW_OTA_MAX_IMAGE_LEN);
    CHECK(gw_ota_check_file_header(h, 32) == GW_OTA_OK);
    file_header(h, GW_OTA_MAX_IMAGE_LEN + GW_OTA_SECTOR);
    CHECK(gw_ota_check_file_header(h, 32) == GW_OTA_ERR_SIZE);
    file_header(h, 0xA8001u);
    CHECK(gw_ota_check_file_header(h, 32) == GW_OTA_ERR_SIZE);
    file_header(h, GW_OTA_MIN_IMAGE_LEN);
    CHECK(gw_ota_check_file_header(h, 32) == GW_OTA_OK);
    file_header(h, 0);
    CHECK(gw_ota_check_file_header(h, 32) == GW_OTA_ERR_SIZE);
    file_header(h, 0xFFFFF000u);
    CHECK(gw_ota_check_file_header(h, 32) == GW_OTA_ERR_SIZE);
    file_header(h, 0xA8000u);
    put32(h + 4, 2);
    CHECK(gw_ota_check_file_header(h, 32) == GW_OTA_ERR_COUNT);
    put32(h + 4, 0);
    CHECK(gw_ota_check_file_header(h, 32) == GW_OTA_ERR_COUNT);
    file_header(h, 0xA8000u);
    memcpy(h + 8, "RDP1", 4);
    CHECK(gw_ota_check_file_header(h, 32) == GW_OTA_ERR_ID);
    file_header(h, 0xA8000u);
    put32(h + 12, 25);
    CHECK(gw_ota_check_file_header(h, 32) == GW_OTA_ERR_HDRLEN);
    file_header(h, 0xA8000u);
    put32(h + 24, 0);
    CHECK(gw_ota_check_file_header(h, 32) == GW_OTA_ERR_OFFSET);
    put32(h + 24, 33);
    CHECK(gw_ota_check_file_header(h, 32) == GW_OTA_ERR_OFFSET);
}

/* ------------------------------------------------------------ extent */

static void extent_checks(void)
{
    uint32_t len, slot;

    /* The documented bounds: images end below the two reserved sectors. */
    CHECK(GW_OTA_SLOT_B_END <= 0x200000u && GW_OTA_SLOT_B_END == 0x1FC000u);
    CHECK(GW_OTA_SLOT_A_END == 0x0FC000u && GW_OTA_SLOT_A_END <= GW_OTA_SLOT_B);
    CHECK(GW_OTA_RESERVED_LEN == 0x2000u && GW_OTA_MAX_IMAGE_LEN == 0xF4000u);
    CHECK(gw_ota_erase_end(GW_OTA_SLOT_B, GW_OTA_MAX_IMAGE_LEN) == 0x1FA000u);
    CHECK(gw_ota_erase_end(GW_OTA_SLOT_A, GW_OTA_MAX_IMAGE_LEN) == 0x0FA000u);
    CHECK(gw_ota_erase_end(GW_OTA_SLOT_B, 0xA8000u) == 0x1AE000u);
    CHECK(gw_ota_erase_end(GW_OTA_SLOT_A, 0xA8000u) == 0x0AE000u);
    CHECK(gw_ota_erase_end(GW_OTA_SLOT_A, 0xA7001u) == 0x0AE000u);
    CHECK(gw_ota_erase_end(GW_OTA_SLOT_B, 0xFFFFFFFFu) == 0);
    CHECK(gw_ota_erase_end(0xFFFFF000u, 0x2000u) == 0);
    CHECK(GW_OTA_SLOT_B_END <= GW_PROV_RECORD_A);

    /* Inactive slot only, in its window minus the reserved sectors. */
    CHECK(gw_ota_check_extent(1, GW_OTA_SLOT_B, GW_OTA_SLOT_A, 0xA8000u) == GW_OTA_OK);
    CHECK(gw_ota_check_extent(1, GW_OTA_SLOT_A, GW_OTA_SLOT_B, 0xA8000u) == GW_OTA_OK);
    CHECK(gw_ota_check_extent(1, GW_OTA_SLOT_B, GW_OTA_SLOT_A, GW_OTA_MAX_IMAGE_LEN) == GW_OTA_OK);
    CHECK(gw_ota_check_extent(1, GW_OTA_SLOT_A, GW_OTA_SLOT_B, GW_OTA_MAX_IMAGE_LEN) == GW_OTA_OK);
    CHECK(gw_ota_check_extent(1, GW_OTA_SLOT_B, GW_OTA_SLOT_A, GW_OTA_MAX_IMAGE_LEN + 1) ==
          GW_OTA_ERR_SIZE);
    CHECK(gw_ota_check_extent(1, GW_OTA_SLOT_A, GW_OTA_SLOT_B, GW_OTA_MAX_IMAGE_LEN + 0x1000u) ==
          GW_OTA_ERR_SIZE);
    CHECK(gw_ota_check_extent(1, GW_OTA_SLOT_A, GW_OTA_SLOT_B, 0x100000u) == GW_OTA_ERR_SIZE);
    CHECK(gw_ota_check_extent(1, GW_OTA_SLOT_B, GW_OTA_SLOT_A, GW_OTA_MIN_IMAGE_LEN - 1) ==
          GW_OTA_ERR_SIZE);
    CHECK(gw_ota_check_extent(1, GW_OTA_SLOT_A, GW_OTA_SLOT_A, 0xA8000u) == GW_OTA_ERR_SLOT);
    CHECK(gw_ota_check_extent(1, GW_OTA_SLOT_B, GW_OTA_SLOT_B, 0xA8000u) == GW_OTA_ERR_SLOT);
    CHECK(gw_ota_check_extent(1, 0x286000u, GW_OTA_SLOT_A, 0xA8000u) == GW_OTA_ERR_SLOT);
    CHECK(gw_ota_check_extent(1, 0x107000u, GW_OTA_SLOT_A, 0xA8000u) == GW_OTA_ERR_SLOT);
    CHECK(gw_ota_check_extent(2, GW_OTA_SLOT_B, GW_OTA_SLOT_A, 0xA8000u) == GW_OTA_ERR_COUNT);
    CHECK(gw_ota_check_extent(0, GW_OTA_SLOT_B, GW_OTA_SLOT_A, 0xA8000u) == GW_OTA_ERR_COUNT);

    /* Every accepted length erases inside the slot, never a reserved sector. */
    for (len = GW_OTA_MIN_IMAGE_LEN; len <= GW_OTA_MAX_IMAGE_LEN; len += 0x1000u) {
        for (slot = GW_OTA_SLOT_A; slot <= GW_OTA_SLOT_B; slot += GW_OTA_SLOT_B - GW_OTA_SLOT_A) {
            uint32_t end = slot == GW_OTA_SLOT_A ? GW_OTA_SLOT_A_END : GW_OTA_SLOT_B_END;

            CHECK(gw_ota_erase_end(slot, len) <= end - GW_OTA_RESERVED_LEN);
            CHECK(gw_ota_erase_end(slot, len) == slot + len);
        }
    }
}

/* ------------------------------------------------------------ written image */

#define IMG_LEN 0x20000u
static uint8_t img[IMG_LEN];
static unsigned reads, fail_read_at;

static int read_img(void *ctx, uint32_t offset, uint8_t *out, uint32_t len)
{
    (void)ctx;
    if (++reads == fail_read_at)
        return -1;
    assert(offset <= IMG_LEN && len <= IMG_LEN - offset);
    memcpy(out, img + offset, len);
    return 0;
}

static uint32_t segment(uint32_t at, uint32_t address, uint32_t size)
{
    memcpy(img + at, "81958711", 8);
    put32(img + at + 8, size);
    put32(img + at + 12, address);
    memset(img + at + 16, 0xFF, 16);
    return at + 32 + size;
}

/* KM0 XIP, KM0 RAM, pad, KM4 XIP (board id at id_at), KM4 RAM, PSRAM, pad. */
static void build_image(uint32_t id_at)
{
    uint32_t p, km4;

    memset(img, 0xFF, sizeof(img));
    p = segment(0, 0x0C000020u, 0x3000u);
    p = segment(p, 0x00084000u, 0x200u);
    km4 = (p + 0xFFFu) & ~0xFFFu;
    p = segment(km4, 0x0E000020u, 0x18000u);
    memset(img + km4 + 32, 0x11, 0x18000u);
    memcpy(img + id_at, GW_BOARD_ID, sizeof(GW_BOARD_ID) - 1);
    p = segment(p, 0x10005000u, 0x400u);
    p = segment(p, 0x02000020u, 0x3000u);
    assert(((p + 0xFFFu) & ~0xFFFu) == IMG_LEN);
    /* The SDK writes everything but the first 8 bytes before this check. */
    memset(img, 0xFF, 8);
}

static int check(uint32_t len, const char *sign)
{
    reads = 0;
    return gw_ota_check_image(read_img, NULL, len, (const uint8_t *)sign);
}

static void image_checks(void)
{
    const uint32_t km4 = 0x4000u, payload = km4 + 32u, end = payload + 0x18000u;
    uint32_t at;

    build_image(payload + 0x1234u);
    CHECK(check(IMG_LEN, "81958711") == GW_OTA_OK);
    CHECK(check(IMG_LEN, "81958712") == GW_OTA_ERR_SIGNATURE);
    CHECK(check(IMG_LEN, "\xff\xff\xff\xff\xff\xff\xff\xff") == GW_OTA_ERR_SIGNATURE);
    CHECK(check(IMG_LEN - 0x1000u, "81958711") == GW_OTA_ERR_LAYOUT);   /* truncated */
    CHECK(check(IMG_LEN + 0x1000u, "81958711") == GW_OTA_ERR_LAYOUT);   /* trailing data */
    CHECK(check(GW_OTA_MAX_IMAGE_LEN + 1u, "81958711") == GW_OTA_ERR_SIZE);
    CHECK(gw_ota_check_image(NULL, NULL, IMG_LEN, (const uint8_t *)"81958711") == GW_OTA_ERR_SHORT);
    CHECK(gw_ota_check_image(read_img, NULL, IMG_LEN, NULL) == GW_OTA_ERR_SHORT);

    /* Board id at the first and last possible positions, and across every
     * 256-byte scan chunk boundary. */
    for (at = payload; at < payload + 600u; ++at) {
        build_image(at);
        CHECK(check(IMG_LEN, "81958711") == GW_OTA_OK);
    }
    build_image(end - (uint32_t)(sizeof(GW_BOARD_ID) - 1));
    CHECK(check(IMG_LEN, "81958711") == GW_OTA_OK);
    /* Outside the KM4 XIP payload or absent: refused (for example, another board image). */
    build_image(end - (uint32_t)(sizeof(GW_BOARD_ID) - 2));
    img[end] = '8';  /* keep the KM4 RAM header intact: the id is cut at the end */
    CHECK(check(IMG_LEN, "81958711") == GW_OTA_ERR_BOARD);
    build_image(km4 + 8u);
    put32(img + km4 + 8u, 0x18000u);
    put32(img + km4 + 12u, 0x0E000020u);
    CHECK(check(IMG_LEN, "81958711") == GW_OTA_ERR_BOARD);
    build_image(payload);
    img[payload] ^= 1u;
    CHECK(check(IMG_LEN, "81958711") == GW_OTA_ERR_BOARD);

    /* Each segment header: signature and load address. */
    build_image(payload + 64u);
    img[0x3020u] ^= 1u;                                 /* KM0 RAM signature */
    CHECK(check(IMG_LEN, "81958711") == GW_OTA_ERR_LAYOUT);
    build_image(payload + 64u);
    put32(img + 12, 0x0C000000u);                       /* KM0 XIP address */
    CHECK(check(IMG_LEN, "81958711") == GW_OTA_ERR_LAYOUT);
    build_image(payload + 64u);
    put32(img + 0x3020u + 12u, 0x00083000u);            /* stock KM0 RAM address */
    CHECK(check(IMG_LEN, "81958711") == GW_OTA_ERR_LAYOUT);
    build_image(payload + 64u);
    img[km4] ^= 1u;                                     /* KM4 XIP signature */
    CHECK(check(IMG_LEN, "81958711") == GW_OTA_ERR_LAYOUT);
    build_image(payload + 64u);
    put32(img + km4 + 8u, 0);                           /* empty KM4 XIP */
    CHECK(check(IMG_LEN, "81958711") == GW_OTA_ERR_LAYOUT);
    build_image(payload + 64u);
    put32(img + km4 + 8u, 0xFFFFFF00u);                 /* KM4 XIP size overflow */
    CHECK(check(IMG_LEN, "81958711") == GW_OTA_ERR_LAYOUT);
    build_image(payload + 64u);
    put32(img + end + 12u, 0x10006000u);                /* KM4 RAM address */
    CHECK(check(IMG_LEN, "81958711") == GW_OTA_ERR_LAYOUT);
    build_image(payload + 64u);
    put32(img + end + 32u + 0x400u + 12u, 0x02000000u); /* PSRAM address */
    CHECK(check(IMG_LEN, "81958711") == GW_OTA_ERR_LAYOUT);
    /* A shorter last segment leaves the image ending early: refused. */
    build_image(payload + 64u);
    put32(img + end + 32u + 0x400u + 8u, 0);
    CHECK(check(IMG_LEN, "81958711") == GW_OTA_ERR_LAYOUT);

    /* Read errors propagate. */
    build_image(payload + 64u);
    for (fail_read_at = 1; fail_read_at <= 6; ++fail_read_at)  /* 5 headers + scan */
        CHECK(check(IMG_LEN, "81958711") == GW_OTA_ERR_READ);
    fail_read_at = 0;
    CHECK(check(IMG_LEN, "81958711") == GW_OTA_OK);

    /* Measuring an installed image from its headers (boot module). */
    {
        uint32_t got = 0;

        reads = 0;
        CHECK(gw_ota_measure_image(read_img, NULL, (const uint8_t *)"81958711", &got) == GW_OTA_OK);
        CHECK(got == IMG_LEN);
        img[km4] ^= 1u;
        CHECK(gw_ota_measure_image(read_img, NULL, (const uint8_t *)"81958711", &got) ==
              GW_OTA_ERR_LAYOUT);
        img[km4] ^= 1u;
        /* The length comes from the segment headers alone. */
        put32(img + end + 32u + 0x400u + 8u, 0x3000u + 0x1000u); /* ends at 0x21000 */
        CHECK(gw_ota_measure_image(read_img, NULL, (const uint8_t *)"81958711", &got) == GW_OTA_OK);
        CHECK(got == IMG_LEN + 0x1000u);
        put32(img + end + 32u + 0x400u + 8u, GW_OTA_MAX_IMAGE_LEN);   /* past the limit */
        CHECK(gw_ota_measure_image(read_img, NULL, (const uint8_t *)"81958711", &got) != GW_OTA_OK);
        build_image(payload + 64u);
        img[payload + 64u] ^= 1u;
        CHECK(gw_ota_measure_image(read_img, NULL, (const uint8_t *)"81958711", &got) ==
              GW_OTA_ERR_BOARD);
        build_image(payload + 64u);
        CHECK(gw_ota_measure_image(read_img, NULL, (const uint8_t *)"81958712", &got) ==
              GW_OTA_ERR_SIGNATURE);
        CHECK(gw_ota_measure_image(NULL, NULL, (const uint8_t *)"81958711", &got) != GW_OTA_OK);
        CHECK(gw_ota_measure_image(read_img, NULL, (const uint8_t *)"81958711", NULL) != GW_OTA_OK);
    }
}

int main(void)
{
    request_defaults();
    request_rejects();
    gate();
    header_checks();
    extent_checks();
    image_checks();
    printf("ota: 6 groups, %u checks\n", checks);
    return 0;
}
