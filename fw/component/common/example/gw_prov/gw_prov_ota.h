#ifndef GW_PROV_OTA_H
#define GW_PROV_OTA_H

/*
 * Pure helpers for the unauthenticated LAN OTA (see
 * documentation/decisions.md). No SDK, no heap, no logging: host-tested.
 *
 *  - Request line parser for the STA listener (GW_OTA_LISTEN_PORT):
 *    GET|POST /ota?host=a.b.c.d[&port=N][&rollback_test=1[&cut=K]],
 *    GET /ota/status, GET|POST /reboot, GET / and GET /version, GET /boot,
 *    POST /boot/rollback-test, POST /boot/watchdog-test and the
 *    tyzb1-v1.0 Wi-Fi test hooks GET /wifi, POST /ap/open, POST
 *    /ap/close and POST /wifi/drop-test.
 *  - One-at-a-time gate for OTA requests (button and HTTP).
 *  - Anti-brick checks used by our own writer (gw_prov_ota_writer.c, since
 *    tyzb1-v1.0; ota1 called them from the SDK http_update_ota()):
 *    OTA_All.bin file header, flash write/erase extent of the target slot,
 *    and the image2 headers and board identity read back from flash before
 *    the signature switch.
 *
 * Flash layout per slot (tyzb1-v1.0, fw/README.md sections 5 and 6):
 *     [slot, slot + GW_OTA_MAX_IMAGE_LEN)      image (OTA1 0x006000, OTA2 0x106000)
 *     [end - 0x2000, end - 0x1000)             sector-0 backup (gw_prov_boot.c)
 *     [end - 0x1000, end)                      boot state record (gw_prov_boot.c)
 * with end = GW_OTA_SLOT_A_END (0x0FC000) or GW_OTA_SLOT_B_END (0x1FC000).
 * Our writer erases exactly [slot, slot + image_len), image_len a sector
 * multiple of at most 0xF4000, so the image never reaches the two reserved
 * sectors (OTA1 image end <= 0x0FA000, OTA2 <= 0x1FA000). Nothing at or above
 * 0x1FC000 is reachable: not 0x200000, the credential sectors
 * 0x260000/0x261000, the FTL 0x282000, Tuya slot B 0x286000 or the Tuya data
 * from 0x500000. (ota1/ota2 kept a 512-byte SDK-writer overshoot budget in
 * the extent check; our writer never overshoots, so ota3 drops it.)
 */

#include <stddef.h>
#include <stdint.h>

/* Physical flash offsets (SDK LS_IMG2_OTA1_ADDR/OTA2 minus SPI_FLASH_BASE). */
#define GW_OTA_SLOT_A 0x006000u
#define GW_OTA_SLOT_B 0x106000u
/* Exclusive end of everything runtime OTA may erase or write per slot. */
#define GW_OTA_SLOT_A_END 0x0FC000u
#define GW_OTA_SLOT_B_END 0x1FC000u
#define GW_OTA_SECTOR 0x1000u
/* Reserved at the end of each slot: sector-0 backup + boot state record. */
#define GW_OTA_RESERVED_LEN 0x2000u
/* Largest accepted image (the OTA1/OTA2 image incl. its 8-byte signature):
 * the slot window minus the reserved sectors. */
#define GW_OTA_MAX_IMAGE_LEN 0xF4000u
#define GW_OTA_MIN_IMAGE_LEN 0x1000u
/* OTA_All.bin: 8-byte file header + one 24-byte image header. */
#define GW_OTA_FILE_HEADER_LEN 32u
#define GW_OTA_IMAGE_HEADER_LEN 24u

#define GW_OTA_MAX_REQUEST 512u
#define GW_OTA_DEFAULT_PORT 8000u
#define GW_OTA_TARGET_TEXT 22u /* "255.255.255.255:65535" + NUL */

enum gw_ota_route {
    GW_OTA_NEED_MORE = 0,   /* no complete request line yet */
    GW_OTA_ROUTE_OTA,       /* start an OTA from *target */
    GW_OTA_ROUTE_VERSION,   /* GET / or GET /version */
    GW_OTA_ROUTE_NOT_FOUND, /* 404 */
    GW_OTA_ROUTE_METHOD,    /* 405 */
    GW_OTA_ROUTE_BAD,       /* 400: malformed line, query or address */
    GW_OTA_ROUTE_STATUS,    /* GET /ota/status */
    GW_OTA_ROUTE_REBOOT,    /* GET|POST /reboot */
    GW_OTA_ROUTE_BOOT,      /* GET /boot: confirm/rollback state */
    GW_OTA_ROUTE_ROLLBACK_TEST, /* POST /boot/rollback-test */
    GW_OTA_ROUTE_WATCHDOG_TEST, /* POST /boot/watchdog-test */
    GW_OTA_ROUTE_WIFI,          /* GET /wifi: STA/AP channel, band, RSSI, AP state */
    GW_OTA_ROUTE_AP_OPEN,       /* POST /ap/open: the short-press path, open only */
    GW_OTA_ROUTE_AP_CLOSE,      /* POST /ap/close: the short-press path, close only */
    GW_OTA_ROUTE_DROP_TEST,     /* POST /wifi/drop-test: simulated STA link loss */
    GW_OTA_ROUTE_ZIGBEE_RESET   /* POST /zigbee/reset?boot=B&flow=F (tyzb1-v1.0) */
};

/* Rollback steps of gw_prov_boot.c (fw/README.md section 6) that
 * /ota?rollback_test=1&cut=K can interrupt with a reset: K = 1..this. */
#define GW_OTA_CUT_STEPS 5u

struct gw_ota_target {
    uint32_t host_be; /* IPv4 in network byte order (as in sockaddr_in) */
    uint16_t port;
    uint8_t rollback_test; /* /ota?rollback_test=1: the new image never confirms */
    uint8_t cut;           /* &cut=K (with rollback_test=1 only): reset after rollback
                            * step K, once; 0 = none */
    uint8_t zb_boot;       /* /zigbee/reset: level of the ZS3L boot pin PB4 during the reset */
    uint8_t zb_flow;       /* /zigbee/reset: 1 = UART0 RTS/CTS on afterwards, 0 = off */
};

/* POST /zigbee/reset (tyzb1-v1.0) takes exactly the two query keys boot=0|1 and
 * flow=0|1, in any order, each once: boot is the level of PB4 while PA28 pulses the
 * ZS3L reset, flow is the UART0 flow control afterwards (the NCP application runs with
 * RTS/CTS, the Gecko bootloader without).
 * buf/len: the bytes received so far. /ota requires host=a.b.c.d. The port
 * defaults to GW_OTA_DEFAULT_PORT. Other query keys are port=N,
 * rollback_test=1 and cut=K (K = 1 ..
 * GW_OTA_CUT_STEPS, only together with rollback_test=1), each at most once.
 * Only the request line is inspected; headers and body are ignored. */
enum gw_ota_route gw_ota_parse_request(const char *buf, size_t len,
                                       struct gw_ota_target *target);
/* Strict dotted quad (no leading zeros, no signs); 0 on success. */
int gw_ota_parse_ipv4(const char *p, size_t n, uint32_t *host_be);
/* 1 if host_be is a usable unicast source (not 0/8, 127/8 or >= 224/4). */
int gw_ota_host_ok(uint32_t host_be);
/* "a.b.c.d:port" into out (cap >= GW_OTA_TARGET_TEXT); returns length or -1. */
int gw_ota_format_target(char *out, size_t cap, const struct gw_ota_target *target);
/* "a.b.c.d" into out (cap >= 16); returns length or -1. */
int gw_ota_format_ip(char *out, size_t cap, uint32_t host_be);

/* One OTA at a time, only while the STA is up and only from a confirmed
 * image (an unconfirmed one may still roll back into the slot an OTA would
 * overwrite). The caller serialises gate calls (critical section). */
enum gw_ota_decision { GW_OTA_START, GW_OTA_BUSY, GW_OTA_OFFLINE, GW_OTA_UNCONFIRMED };
struct gw_ota_gate {
    uint8_t busy;
};
enum gw_ota_decision gw_ota_gate_try(struct gw_ota_gate *gate, int sta_connected,
                                     int confirmed);
void gw_ota_gate_done(struct gw_ota_gate *gate);

/* Check results (0 = OK). */
enum {
    GW_OTA_OK = 0,
    GW_OTA_ERR_SHORT = -1,
    GW_OTA_ERR_COUNT = -2,     /* HdrNum != 1 */
    GW_OTA_ERR_ID = -3,        /* image id is not "OTA" */
    GW_OTA_ERR_HDRLEN = -4,    /* ImgHdrLen != 24 */
    GW_OTA_ERR_SIZE = -5,      /* length out of range or not sector aligned */
    GW_OTA_ERR_OFFSET = -6,    /* image does not follow the header */
    GW_OTA_ERR_SLOT = -7,      /* target is not the inactive OTA slot */
    GW_OTA_ERR_EXTENT = -8,    /* erase/write would leave the slot window */
    GW_OTA_ERR_SIGNATURE = -9, /* image signature is not 81958711 */
    GW_OTA_ERR_LAYOUT = -10,   /* image2 segment header invalid */
    GW_OTA_ERR_BOARD = -11,    /* GW_BOARD_ID missing from KM4 XIP */
    GW_OTA_ERR_READ = -12
};

/* Exclusive end of the erase/write extent of an image at slot (image_len
 * rounded up to whole sectors); 0 on overflow. */
uint32_t gw_ota_erase_end(uint32_t slot, uint32_t image_len);
/* hdr: first GW_OTA_FILE_HEADER_LEN bytes of OTA_All.bin. */
int gw_ota_check_file_header(const uint8_t *hdr, size_t len);
/* target/running: physical slot offsets; image_count: SDK ValidImgCnt. */
int gw_ota_check_extent(uint32_t image_count, uint32_t target, uint32_t running,
                        uint32_t image_len);

/* Reads len bytes at offset (relative to the slot start); 0 on success. */
typedef int (*gw_ota_read_fn)(void *ctx, uint32_t offset, uint8_t *out, uint32_t len);
/* Validates the written (still unsigned) image in the target slot: sign is
 * the 8-byte signature about to be written; then KM0 XIP/RAM, KM4
 * XIP/RAM/PSRAM headers and padding end, and GW_BOARD_ID in KM4 XIP. */
int gw_ota_check_image(gw_ota_read_fn read, void *ctx, uint32_t image_len,
                       const uint8_t *sign);
/* Derives the image length from the segment headers (padded end of the
 * PSRAM segment) of an image of at most GW_OTA_MAX_IMAGE_LEN bytes, then runs
 * gw_ota_check_image on it. sign replaces the first 8 bytes (a slot whose
 * signature word was cleared by a switch). *image_len only on GW_OTA_OK. */
int gw_ota_measure_image(gw_ota_read_fn read, void *ctx, const uint8_t *sign,
                         uint32_t *image_len);

#endif
