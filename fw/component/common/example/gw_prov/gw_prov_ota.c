#include "gw_prov_ota.h"
#include "gw_prov_config.h"

#include <string.h>

#define SCAN_CHUNK 256u
#define BOARD_ID_LEN (sizeof(GW_BOARD_ID) - 1u)

/* Compile-time guards (C99 has no _Static_assert). */
typedef char gw_ota_slot_b_below_2mib[GW_OTA_SLOT_B_END <= 0x200000u ? 1 : -1];
typedef char gw_ota_slot_a_below_settings[GW_OTA_SLOT_A_END <= 0x0FC000u ? 1 : -1];
typedef char gw_ota_slots_disjoint[GW_OTA_SLOT_A_END <= GW_OTA_SLOT_B ? 1 : -1];
/* The largest image ends where the reserved sectors of each slot begin. */
typedef char gw_ota_max_sector_multiple[GW_OTA_MAX_IMAGE_LEN % GW_OTA_SECTOR == 0 ? 1 : -1];
typedef char gw_ota_max_fits_a[
    GW_OTA_SLOT_A + GW_OTA_MAX_IMAGE_LEN <= GW_OTA_SLOT_A_END - GW_OTA_RESERVED_LEN ? 1 : -1];
typedef char gw_ota_max_fits_b[
    GW_OTA_SLOT_B + GW_OTA_MAX_IMAGE_LEN <= GW_OTA_SLOT_B_END - GW_OTA_RESERVED_LEN ? 1 : -1];
typedef char gw_ota_board_id_len[BOARD_ID_LEN >= 1u && BOARD_ID_LEN <= 16u ? 1 : -1];

/* ------------------------------------------------------------ addresses */

static uint32_t ip_from_bytes(const uint8_t b[4])
{
    uint32_t v;

    memcpy(&v, b, 4); /* network order in memory, like sockaddr_in */
    return v;
}

static void ip_to_bytes(uint32_t v, uint8_t b[4])
{
    memcpy(b, &v, 4);
}

int gw_ota_host_ok(uint32_t host_be)
{
    uint8_t b[4];

    ip_to_bytes(host_be, b);
    return b[0] != 0 && b[0] != 127 && b[0] < 224;
}

static size_t put_decimal(char *out, uint32_t value)
{
    char digits[10];
    size_t n = 0, i;

    do {
        digits[n++] = (char)('0' + value % 10u);
        value /= 10u;
    } while (value);
    for (i = 0; i < n; ++i)
        out[i] = digits[n - 1 - i];
    return n;
}

int gw_ota_format_ip(char *out, size_t cap, uint32_t host_be)
{
    char tmp[16];
    uint8_t b[4];
    size_t n = 0;
    int i;

    if (!out || cap < 16)
        return -1;
    ip_to_bytes(host_be, b);
    for (i = 0; i < 4; ++i) {
        if (i)
            tmp[n++] = '.';
        n += put_decimal(tmp + n, b[i]);
    }
    memcpy(out, tmp, n);
    out[n] = '\0';
    return (int)n;
}

int gw_ota_format_target(char *out, size_t cap, const struct gw_ota_target *target)
{
    int n;

    if (!out || !target || cap < GW_OTA_TARGET_TEXT)
        return -1;
    n = gw_ota_format_ip(out, cap, target->host_be);
    out[n++] = ':';
    n += (int)put_decimal(out + n, target->port);
    out[n] = '\0';
    return n;
}

/* ------------------------------------------------------------ request line */

static int span_is(const char *p, size_t n, const char *s)
{
    return strlen(s) == n && memcmp(p, s, n) == 0;
}

/* Decimal without sign or leading zero ("0" itself allowed), at most max. */
static int parse_number(const char *p, size_t n, size_t max_digits, uint32_t max,
                        uint32_t *value)
{
    uint32_t v = 0;
    size_t i;

    if (n == 0 || n > max_digits || (n > 1 && p[0] == '0'))
        return -1;
    for (i = 0; i < n; ++i) {
        if (p[i] < '0' || p[i] > '9')
            return -1;
        v = v * 10u + (uint32_t)(p[i] - '0');
    }
    if (v > max)
        return -1;
    *value = v;
    return 0;
}

int gw_ota_parse_ipv4(const char *p, size_t n, uint32_t *host_be)
{
    uint8_t b[4];
    size_t start = 0, i;
    int part = 0;

    if (!p || !host_be)
        return -1;
    for (i = 0; i <= n; ++i) {
        if (i == n || p[i] == '.') {
            uint32_t v;

            if (part > 3 || parse_number(p + start, i - start, 3, 255u, &v) != 0)
                return -1;
            b[part++] = (uint8_t)v;
            start = i + 1;
        }
    }
    if (part != 4)
        return -1;
    *host_be = ip_from_bytes(b);
    return 0;
}

/* "port=N&host=a.b.c.d&rollback_test=1&cut=K" in any order, each at most
 * once, nothing else; cut only together with rollback_test=1. */
static int parse_query(const char *q, size_t n, struct gw_ota_target *t)
{
    int have_port = 0, have_host = 0, have_test = 0, have_cut = 0;
    size_t start = 0, i;

    if (n == 0)
        return -1;
    for (i = 0; i <= n; ++i) {
        const char *item, *eq;
        size_t len, key;

        if (i < n && q[i] != '&')
            continue;
        item = q + start;
        len = i - start;
        start = i + 1;
        eq = memchr(item, '=', len);
        if (!eq)
            return -1;
        key = (size_t)(eq - item);
        if (span_is(item, key, "port") && !have_port) {
            uint32_t port;

            if (parse_number(eq + 1, len - key - 1, 5, 65535u, &port) != 0 || port == 0)
                return -1;
            t->port = (uint16_t)port;
            have_port = 1;
        } else if (span_is(item, key, "host") && !have_host) {
            if (gw_ota_parse_ipv4(eq + 1, len - key - 1, &t->host_be) != 0)
                return -1;
            have_host = 1;
        } else if (span_is(item, key, "rollback_test") && !have_test) {
            if (!span_is(eq + 1, len - key - 1, "1"))
                return -1;
            t->rollback_test = 1;
            have_test = 1;
        } else if (span_is(item, key, "cut") && !have_cut) {
            uint32_t step;

            if (parse_number(eq + 1, len - key - 1, 1, GW_OTA_CUT_STEPS, &step) != 0 || step == 0)
                return -1;
            t->cut = (uint8_t)step;
            have_cut = 1;
        } else {
            return -1;
        }
    }
    return have_cut && !have_test ? -1 : 0;
}

/* boot=0|1&flow=0|1, both required, each once, nothing else. */
static int parse_zigbee_query(const char *q, size_t n, struct gw_ota_target *t)
{
    int have_boot = 0, have_flow = 0;
    size_t start = 0, i;

    if (n == 0)
        return -1;
    for (i = 0; i <= n; ++i) {
        const char *item, *eq;
        size_t len, key;
        uint8_t value;

        if (i < n && q[i] != '&')
            continue;
        item = q + start;
        len = i - start;
        start = i + 1;
        eq = memchr(item, '=', len);
        if (!eq)
            return -1;
        key = (size_t)(eq - item);
        if (span_is(eq + 1, len - key - 1, "0"))
            value = 0;
        else if (span_is(eq + 1, len - key - 1, "1"))
            value = 1;
        else
            return -1;
        if (span_is(item, key, "boot") && !have_boot) {
            t->zb_boot = value;
            have_boot = 1;
        } else if (span_is(item, key, "flow") && !have_flow) {
            t->zb_flow = value;
            have_flow = 1;
        } else {
            return -1;
        }
    }
    return have_boot && have_flow ? 0 : -1;
}

enum gw_ota_route gw_ota_parse_request(const char *buf, size_t len,
                                       struct gw_ota_target *target)
{
    const char *line_end, *sp1, *sp2, *path, *query;
    size_t line, method_len, uri_len, path_len, i;
    int is_get, is_post;

    if (!buf || !target)
        return GW_OTA_ROUTE_BAD;
    line_end = memchr(buf, '\n', len > GW_OTA_MAX_REQUEST ? GW_OTA_MAX_REQUEST : len);
    if (!line_end)
        return len >= GW_OTA_MAX_REQUEST ? GW_OTA_ROUTE_BAD : GW_OTA_NEED_MORE;
    line = (size_t)(line_end - buf);
    if (line && buf[line - 1] == '\r')
        --line;
    for (i = 0; i < line; ++i) {
        if (buf[i] < 0x20 || buf[i] > 0x7e)
            return GW_OTA_ROUTE_BAD;
    }
    sp1 = memchr(buf, ' ', line);
    if (!sp1)
        return GW_OTA_ROUTE_BAD;
    method_len = (size_t)(sp1 - buf);
    sp2 = memchr(sp1 + 1, ' ', line - method_len - 1);
    if (!sp2)
        return GW_OTA_ROUTE_BAD;
    uri_len = (size_t)(sp2 - sp1 - 1);
    if (!span_is(sp2 + 1, line - method_len - uri_len - 2, "HTTP/1.1") &&
        !span_is(sp2 + 1, line - method_len - uri_len - 2, "HTTP/1.0"))
        return GW_OTA_ROUTE_BAD;
    path = sp1 + 1;
    if (uri_len == 0 || path[0] != '/')
        return GW_OTA_ROUTE_BAD;
    query = memchr(path, '?', uri_len);
    path_len = query ? (size_t)(query - path) : uri_len;

    is_get = span_is(buf, method_len, "GET");
    is_post = span_is(buf, method_len, "POST");
    if (!is_get && !is_post)
        return GW_OTA_ROUTE_METHOD;

    if (span_is(path, path_len, "/") || span_is(path, path_len, "/version")) {
        if (!is_get)
            return GW_OTA_ROUTE_METHOD;
        return query ? GW_OTA_ROUTE_BAD : GW_OTA_ROUTE_VERSION;
    }
    if (span_is(path, path_len, "/ota/status")) {
        if (!is_get)
            return GW_OTA_ROUTE_METHOD;
        return query ? GW_OTA_ROUTE_BAD : GW_OTA_ROUTE_STATUS;
    }
    if (span_is(path, path_len, "/reboot"))
        return query ? GW_OTA_ROUTE_BAD : GW_OTA_ROUTE_REBOOT;
    if (span_is(path, path_len, "/boot")) {
        if (!is_get)
            return GW_OTA_ROUTE_METHOD;
        return query ? GW_OTA_ROUTE_BAD : GW_OTA_ROUTE_BOOT;
    }
    if (span_is(path, path_len, "/boot/rollback-test") ||
        span_is(path, path_len, "/boot/watchdog-test")) {
        if (!is_post)
            return GW_OTA_ROUTE_METHOD;
        if (query)
            return GW_OTA_ROUTE_BAD;
        return span_is(path, path_len, "/boot/rollback-test") ? GW_OTA_ROUTE_ROLLBACK_TEST :
                                                                 GW_OTA_ROUTE_WATCHDOG_TEST;
    }
    if (span_is(path, path_len, "/wifi")) {
        if (!is_get)
            return GW_OTA_ROUTE_METHOD;
        return query ? GW_OTA_ROUTE_BAD : GW_OTA_ROUTE_WIFI;
    }
    if (span_is(path, path_len, "/ap/open") || span_is(path, path_len, "/ap/close") ||
        span_is(path, path_len, "/wifi/drop-test")) {
        if (!is_post)
            return GW_OTA_ROUTE_METHOD;
        if (query)
            return GW_OTA_ROUTE_BAD;
        if (span_is(path, path_len, "/ap/open"))
            return GW_OTA_ROUTE_AP_OPEN;
        return span_is(path, path_len, "/ap/close") ? GW_OTA_ROUTE_AP_CLOSE :
                                                       GW_OTA_ROUTE_DROP_TEST;
    }
    if (span_is(path, path_len, "/zigbee/reset")) {
        if (!is_post)
            return GW_OTA_ROUTE_METHOD;
        if (!query || parse_zigbee_query(query + 1, uri_len - path_len - 1, target) != 0)
            return GW_OTA_ROUTE_BAD;
        return GW_OTA_ROUTE_ZIGBEE_RESET;
    }
    if (!span_is(path, path_len, "/ota"))
        return GW_OTA_ROUTE_NOT_FOUND;

    target->host_be = 0;
    target->port = GW_OTA_DEFAULT_PORT;
    target->rollback_test = 0;
    target->cut = 0;
    if (query && parse_query(query + 1, uri_len - path_len - 1, target) != 0)
        return GW_OTA_ROUTE_BAD;
    if (!gw_ota_host_ok(target->host_be))
        return GW_OTA_ROUTE_BAD;
    return GW_OTA_ROUTE_OTA;
}

/* ------------------------------------------------------------ gate */

enum gw_ota_decision gw_ota_gate_try(struct gw_ota_gate *gate, int sta_connected,
                                     int confirmed)
{
    if (gate->busy)
        return GW_OTA_BUSY;
    if (!sta_connected)
        return GW_OTA_OFFLINE;
    if (!confirmed)
        return GW_OTA_UNCONFIRMED;
    gate->busy = 1;
    return GW_OTA_START;
}

void gw_ota_gate_done(struct gw_ota_gate *gate)
{
    gate->busy = 0;
}

/* ------------------------------------------------------------ image checks */

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint32_t sector_up(uint32_t v)
{
    return (v + GW_OTA_SECTOR - 1u) / GW_OTA_SECTOR * GW_OTA_SECTOR;
}

uint32_t gw_ota_erase_end(uint32_t slot, uint32_t image_len)
{
    uint32_t span;

    if (image_len > 0xFFFFFFFFu - GW_OTA_SECTOR)
        return 0;
    span = sector_up(image_len);
    if (span > 0xFFFFFFFFu - slot)
        return 0;
    return slot + span;
}

int gw_ota_check_file_header(const uint8_t *hdr, size_t len)
{
    uint32_t image_len;

    if (!hdr || len < GW_OTA_FILE_HEADER_LEN)
        return GW_OTA_ERR_SHORT;
    /* FwVer at 0 is not used. */
    if (le32(hdr + 4) != 1u)
        return GW_OTA_ERR_COUNT;
    if (memcmp(hdr + 8, "OTA", 3) != 0)
        return GW_OTA_ERR_ID;
    if (le32(hdr + 12) != GW_OTA_IMAGE_HEADER_LEN)
        return GW_OTA_ERR_HDRLEN;
    /* Checksum at 16 is verified after the download (gw_prov_ota_writer.c). */
    image_len = le32(hdr + 20);
    if (image_len < GW_OTA_MIN_IMAGE_LEN || image_len > GW_OTA_MAX_IMAGE_LEN ||
        image_len % GW_OTA_SECTOR)
        return GW_OTA_ERR_SIZE;
    if (le32(hdr + 24) != GW_OTA_FILE_HEADER_LEN)
        return GW_OTA_ERR_OFFSET;
    /* FlashAddr at 28 is ignored: the target is the inactive slot. */
    return GW_OTA_OK;
}

int gw_ota_check_extent(uint32_t image_count, uint32_t target, uint32_t running,
                        uint32_t image_len)
{
    uint32_t limit, end;

    if (image_count != 1u)
        return GW_OTA_ERR_COUNT;
    /* The reserved sectors at the slot end are never part of an image. */
    if (target == GW_OTA_SLOT_A && running == GW_OTA_SLOT_B)
        limit = GW_OTA_SLOT_A_END - GW_OTA_RESERVED_LEN;
    else if (target == GW_OTA_SLOT_B && running == GW_OTA_SLOT_A)
        limit = GW_OTA_SLOT_B_END - GW_OTA_RESERVED_LEN;
    else
        return GW_OTA_ERR_SLOT;
    if (image_len < GW_OTA_MIN_IMAGE_LEN || image_len > GW_OTA_MAX_IMAGE_LEN)
        return GW_OTA_ERR_SIZE;
    end = gw_ota_erase_end(target, image_len);
    if (end == 0 || end > limit)
        return GW_OTA_ERR_EXTENT;
    return GW_OTA_OK;
}

struct segment {
    uint32_t start, payload, end;
};

static int read_segment(gw_ota_read_fn read, void *ctx, uint32_t image_len,
                        const uint8_t *sign, uint32_t offset, uint32_t address,
                        int allow_empty, struct segment *seg)
{
    uint8_t h[32];
    uint32_t size;

    if (offset > image_len || image_len - offset < sizeof(h))
        return GW_OTA_ERR_LAYOUT;
    if (read(ctx, offset, h, sizeof(h)) != 0)
        return GW_OTA_ERR_READ;
    if (offset == 0)
        memcpy(h, sign, 8); /* the signature is written only after this check */
    if (memcmp(h, "81958711", 8) != 0)
        return offset == 0 ? GW_OTA_ERR_SIGNATURE : GW_OTA_ERR_LAYOUT;
    size = le32(h + 8);
    if (le32(h + 12) != address || (!allow_empty && size == 0) ||
        size > image_len - offset - sizeof(h))
        return GW_OTA_ERR_LAYOUT;
    seg->start = offset;
    seg->payload = offset + (uint32_t)sizeof(h);
    seg->end = seg->payload + size;
    return GW_OTA_OK;
}

/* 1 found, 0 not found, GW_OTA_ERR_READ. */
static int find_board_id(gw_ota_read_fn read, void *ctx, uint32_t start, uint32_t end)
{
    uint8_t buf[SCAN_CHUNK + BOARD_ID_LEN];
    uint32_t pos = start;
    size_t keep = 0;

    while (pos < end) {
        uint32_t take = end - pos < SCAN_CHUNK ? end - pos : SCAN_CHUNK;
        size_t total, i;

        if (read(ctx, pos, buf + keep, take) != 0)
            return GW_OTA_ERR_READ;
        total = keep + take;
        for (i = 0; i + BOARD_ID_LEN <= total; ++i) {
            if (memcmp(buf + i, GW_BOARD_ID, BOARD_ID_LEN) == 0)
                return 1;
        }
        keep = total < BOARD_ID_LEN - 1u ? total : BOARD_ID_LEN - 1u;
        memmove(buf, buf + total - keep, keep);
        pos += take;
    }
    return 0;
}

/* Walks the five segment headers inside [0, image_len); *end = padded end of
 * the PSRAM segment, *board = KM4 XIP payload span for the board-id scan. */
static int walk(gw_ota_read_fn read, void *ctx, uint32_t image_len, const uint8_t *sign,
                uint32_t *end, struct segment *board)
{
    struct segment km0_xip, km0_ram, km4_xip, km4_ram, psram;
    int r;

    if ((r = read_segment(read, ctx, image_len, sign, 0, 0x0C000020u, 0, &km0_xip)) != 0 ||
        (r = read_segment(read, ctx, image_len, sign, km0_xip.end, 0x00084000u, 0, &km0_ram)) != 0 ||
        (r = read_segment(read, ctx, image_len, sign, sector_up(km0_ram.end), 0x0E000020u, 0,
                          &km4_xip)) != 0 ||
        (r = read_segment(read, ctx, image_len, sign, km4_xip.end, 0x10005000u, 0, &km4_ram)) != 0 ||
        (r = read_segment(read, ctx, image_len, sign, km4_ram.end, 0x02000020u, 1, &psram)) != 0)
        return r;
    *end = sector_up(psram.end);
    *board = km4_xip;
    return GW_OTA_OK;
}

int gw_ota_check_image(gw_ota_read_fn read, void *ctx, uint32_t image_len,
                       const uint8_t *sign)
{
    struct segment km4_xip;
    uint32_t end;
    int r;

    if (!read || !sign)
        return GW_OTA_ERR_SHORT;
    if (image_len < GW_OTA_MIN_IMAGE_LEN || image_len > GW_OTA_MAX_IMAGE_LEN)
        return GW_OTA_ERR_SIZE;
    if ((r = walk(read, ctx, image_len, sign, &end, &km4_xip)) != GW_OTA_OK)
        return r;
    if (end != image_len)
        return GW_OTA_ERR_LAYOUT;
    r = find_board_id(read, ctx, km4_xip.payload, km4_xip.end);
    if (r < 0)
        return r;
    return r ? GW_OTA_OK : GW_OTA_ERR_BOARD;
}

int gw_ota_measure_image(gw_ota_read_fn read, void *ctx, const uint8_t *sign,
                         uint32_t *image_len)
{
    struct segment km4_xip;
    uint32_t end;
    int r;

    if (!read || !sign || !image_len)
        return GW_OTA_ERR_SHORT;
    if ((r = walk(read, ctx, GW_OTA_MAX_IMAGE_LEN, sign, &end, &km4_xip)) != GW_OTA_OK)
        return r;
    if (end < GW_OTA_MIN_IMAGE_LEN || end > GW_OTA_MAX_IMAGE_LEN)
        return GW_OTA_ERR_SIZE;
    if ((r = gw_ota_check_image(read, ctx, end, sign)) != GW_OTA_OK)
        return r;
    *image_len = end;
    return GW_OTA_OK;
}
