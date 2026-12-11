#ifndef GW_PROV_HTTP_H
#define GW_PROV_HTTP_H

#include <stddef.h>
#include <stdint.h>

#include "gw_prov_fsm.h"
#include "gw_prov_record.h"

#define GW_HTTP_MAX_REQUEST 1536u
#define GW_HTTP_MAX_BODY 512u
#define GW_HTTP_RECV_MS 2000u
#define GW_HTTP_DEADLINE_MS 5000u
#define GW_HTTP_MAX_MAIN 3072u
#define GW_HTTP_MAX_RESPONSE 4096u
#define GW_HTTP_MAX_STATUS 160u
#define GW_HTTP_MAX_NETWORKS 16u
#define GW_HTTP_MAX_HEAD 256u

enum gw_http_method { GW_HTTP_GET, GW_HTTP_POST };
enum gw_http_route {
    GW_HTTP_REDIRECT, GW_HTTP_MAIN, GW_HTTP_WAIT, GW_HTTP_STATUS,
    GW_HTTP_SAVE, GW_HTTP_SCAN, GW_HTTP_FINISH
};
enum gw_http_form { GW_HTTP_FORM_URLENCODED, GW_HTTP_FORM_MULTIPART, GW_HTTP_FORM_OTHER };

struct gw_http_req {
    enum gw_http_method method;
    enum gw_http_route route;
    enum gw_http_form form;
    /* Views into the original request, which the caller owns and wipes. */
    const char *body;
    size_t body_len;
    const char *boundary;
    size_t boundary_len;
};

struct gw_scan_entry {
    uint8_t ssid[32];
    uint8_t ssid_len;
    uint8_t security;
    int16_t rssi;
    uint8_t band_5ghz;
    uint8_t channel;
};

struct gw_view {
    enum gw_prov_state state;
    uint32_t reason, ip_be, lock_seconds, close_seconds, generation;
    const struct gw_scan_entry *networks;
    size_t network_count;
    const uint8_t *trial_ssid;
    size_t trial_ssid_len;
    const char *ap_ssid;   /* NUL-terminated setup AP name, or NULL */
};

static inline int gw_http_deadline_expired(uint32_t started, uint32_t now)
{
    return now - started >= GW_HTTP_DEADLINE_MS;
}

int gw_http_parse(const char *buf, size_t len, struct gw_http_req *req);
/* The body is a byte span. Return -1 on invalid, 0 on absent/empty, or length. */
int gw_form_field(const char *body, size_t len, const char *key, uint8_t *out, size_t cap);
int gw_multipart_field(const struct gw_http_req *req, const char *key, uint8_t *out, size_t cap);
int gw_url_decode(const char *in, size_t len, uint8_t *out, size_t cap);
/* Return required byte count, excluding NUL. Short output ends at an entity boundary. */
size_t gw_html_escape(const uint8_t *in, size_t len, char *out, size_t cap);

/* Emit callback returns zero for a fully written span; NULL counts bytes only. */
typedef int (*gw_emit_fn)(void *ctx, const char *p, size_t n);
int gw_render_main(gw_emit_fn emit, void *ctx, const struct gw_view *v);
int gw_render_wait(gw_emit_fn emit, void *ctx, const struct gw_view *v);
int gw_render_status_json(char *out, size_t cap, const struct gw_view *v);
/* Response head with Content-Length, Cache-Control: no-store and Connection:
 * close. Location is required for 302/303 and refused otherwise. Fails (-1)
 * if the head exceeds GW_HTTP_MAX_HEAD or head + body exceeds 4 KiB. */
int gw_render_head(char *out, size_t cap, unsigned status, const char *content_type,
                   size_t content_length, const char *location);
/* GW_PROV_AP_SSID_PREFIX + last two MAC bytes as upper-case hex. Needs cap >= 33
 * for any allowed prefix; returns the length or -1. */
int gw_prov_ap_ssid(const uint8_t mac[6], char *out, size_t cap);

#endif
