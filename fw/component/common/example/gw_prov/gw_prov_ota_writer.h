#ifndef GW_PROV_OTA_WRITER_H
#define GW_PROV_OTA_WRITER_H

/*
 * Own LAN OTA writer (tyzb1-v1.0, two-phase since ota3). Pure C, no SDK,
 * no heap, no logging: host-tested against a fake flash in
 * fw/tests/gw_prov/test_ota_writer.c.
 *
 * Why: tyzb1-v1.0 used the SDK http_update_ota(), whose writer erases
 * with FLASH_EraseXIP and programs with ota_writestream_user(). On this
 * board that path froze the chip. The glue (gw_ota.c) backs the callbacks
 * below with the flash_api calls that the credential store already uses:
 * flash_erase_sector, flash_stream_write and flash_stream_read under
 * device_mutex_lock(RT_DEV_LOCK_FLASH).
 *
 * Sequence (gw_ota_install):
 *   1. Probe connection: HTTP head (status 200, optional Content-Length must
 *      equal 32 + image length) and the 32-byte OTA_All.bin header
 *      (gw_ota_check_file_header) plus the target slot (gw_ota_check_extent):
 *      the inactive slot only. Nothing is erased before both pass. The
 *      connection is then closed.
 *   2. Erase [target, target + image_len) sector by sector, in order, with a
 *      yield after each. No connection is open meanwhile. ota2 erased while
 *      the server kept sending; during that download the Wi-Fi RX path ran
 *      out of pool pbufs 142 times ("Cannot allocate pbuf to receive
 *      packet") and it took twice as long. Each sector erase
 *      blocks flash (XIP) access for tens of ms while the 7.3 KB TCP window
 *      (15 of the 20 PBUF_POOL buffers) is in flight; ota3 receives nothing
 *      while it erases.
 *   3. Second connection: the same checks, the 32-byte header must be
 *      byte-identical to the first one, then image bytes 8.. are written
 *      (page programs only, no erase). The first 8 bytes, the image
 *      signature, stay in RAM, so the slot start stays erased (FF) and the
 *      KM0 bootloader ignores the slot until step 6.
 *   4. Verify by reading back: SDK byte-sum checksum over bytes 8.. plus the
 *      signature (OTA_All.bin header offset 16, prepend_ota_header.sh), then
 *      gw_ota_check_image (segment headers, padding end, board id).
 *   5. io->prepare (may be NULL): the glue writes the boot-state record of
 *      the new image and the sector-0 backup of the running one
 *      (gw_prov_boot.c), so the new image can roll back.
 *   6. Switch: write the 8-byte signature at the target slot start and read
 *      it back. Only when the target is OTA1 is the running OTA2's signature
 *      word then cleared (4 bytes 00, read back): the KM0 bootloader
 *      (lib_bootloader_lp.a BOOT_FLASH_Image1) boots OTA2 whenever OTA2's KM0
 *      and KM4 headers carry "81958711" and OTA1 only otherwise, so an
 *      update into OTA2 needs no change to OTA1, which then stays a valid
 *      fallback that a rollback re-enables by clearing OTA2 alone.
 * The running slot's image is not touched before step 6. Any failure before
 * step 6 leaves it valid and active.
 */

#include <stddef.h>
#include <stdint.h>

/* Receive chunk and verify read size; the glue's buffer must be at least this. */
#define GW_OTA_WRITER_MIN_BUFFER 512u
/* HTTP response head limit (status line + headers). */
#define GW_OTA_WRITER_MAX_HEAD 1024u
/* Progress events every this many bytes (and for the first erase/write). */
#define GW_OTA_WRITER_PROGRESS_STEP 0x10000u

/* Results beyond gw_prov_ota.h (GW_OTA_OK = 0, GW_OTA_ERR_* -1..-12). */
enum {
    GW_OTA_ERR_HTTP = -20,     /* malformed head, status not 200, head too long */
    GW_OTA_ERR_LENGTH = -21,   /* Content-Length != 32 + image length */
    GW_OTA_ERR_RECV = -22,     /* receive error or timeout */
    GW_OTA_ERR_TRUNCATED = -23,/* connection closed before the image ended */
    GW_OTA_ERR_ERASE = -24,
    GW_OTA_ERR_WRITE = -25,
    GW_OTA_ERR_CHECKSUM = -26,
    GW_OTA_ERR_SWITCH = -27,   /* signature write/read-back failed */
    GW_OTA_ERR_GUARD = -28,    /* internal: flash access outside the target */
    GW_OTA_ERR_CONNECT = -29,  /* socket/connect/send failed */
    GW_OTA_ERR_ARGS = -30,
    GW_OTA_ERR_CHANGED = -31,  /* second download's header differs from the first */
    GW_OTA_ERR_PREPARE = -32   /* boot record / backup before the switch failed */
};

enum gw_ota_stage {
    GW_OTA_STAGE_IDLE = 0,
    GW_OTA_STAGE_START,         /* value: server port */
    GW_OTA_STAGE_HEADER_OK,     /* value: image KiB */
    GW_OTA_STAGE_ERASE,         /* before an erase; value: KiB erased after it */
    /* (the erase phase runs between the two connections) */
    GW_OTA_STAGE_WRITE,         /* before a write; value: KiB written after it */
    GW_OTA_STAGE_VERIFY_OK,     /* value: image KiB */
    GW_OTA_STAGE_SWITCH,        /* before the signature switch; value 0 */
    GW_OTA_STAGE_REBOOT,        /* glue, after a successful switch */
    GW_OTA_STAGE_REJECTED,      /* header/target refused, nothing erased; value: -code */
    GW_OTA_STAGE_VERIFY_FAILED, /* value: -code */
    GW_OTA_STAGE_FAILED,        /* value: -code */
    GW_OTA_STAGE_COUNT
};

/* What the switch is about to make bootable (for io->prepare). */
struct gw_ota_image_info {
    uint32_t target, running, image_len, checksum;
};

struct gw_ota_io {
    void *ctx;
    /* Opens a connection to the image server and sends the GET; 0 on
     * success. close ends it (also after a failure). */
    int (*connect)(void *ctx);
    void (*close)(void *ctx);
    /* > 0 bytes received, 0 connection closed, < 0 error or receive timeout. */
    int (*recv)(void *ctx, uint8_t *buf, uint32_t cap);
    /* Physical flash offsets. 0 on success. */
    int (*erase)(void *ctx, uint32_t sector);
    int (*write)(void *ctx, uint32_t addr, const uint8_t *data, uint32_t len);
    int (*read)(void *ctx, uint32_t addr, uint8_t *out, uint32_t len);
    /* Called after every sector erase and every 4 KiB of verify reads. */
    void (*yield)(void *ctx);
    /* Progress (may be NULL). */
    void (*report)(void *ctx, enum gw_ota_stage stage, uint32_t value);
    /* After the verify, before the switch (may be NULL); 0 on success. */
    int (*prepare)(void *ctx, const struct gw_ota_image_info *info);
};

/* Head parser: GW_OTA_OK with *status, *content_length (UINT32_MAX when
 * absent) and *head_len; 1 when more bytes are needed; GW_OTA_ERR_HTTP. */
int gw_ota_parse_http_head(const char *buf, size_t len, uint32_t *status,
                           uint32_t *content_length, size_t *head_len);

/* "GET /<resource> HTTP/1.0\r\nHost: a.b.c.d:port\r\nConnection: close\r\n\r\n".
 * Returns the length, or -1 if it does not fit or the arguments are bad. */
int gw_ota_format_get(char *out, size_t cap, const char *resource, uint32_t host_be,
                      uint16_t port);

/* Whole update (two connections through io->connect). running:
 * GW_OTA_SLOT_A or GW_OTA_SLOT_B. buf: work buffer of at least
 * GW_OTA_WRITER_MAX_HEAD bytes. Returns GW_OTA_OK only after the switch; the
 * caller then resets. */
int gw_ota_install(const struct gw_ota_io *io, uint32_t running, uint8_t *buf, uint32_t cap);

/* Last state for GET /ota/status. */
struct gw_ota_status {
    uint8_t stage;      /* enum gw_ota_stage */
    int32_t error;      /* last GW_OTA_ERR_* (0 if none) */
    uint32_t image_kib;
    uint32_t erased_kib;
    uint32_t written_kib;
    uint32_t attempts;  /* OTA starts since boot */
    /* tyzb1-v1.0 evidence for the write-phase pbuf exhaustion, filled by
     * the glue, reset by GW_OTA_STAGE_START: milliseconds spent inside the
     * flash erase, flash write, flash read and socket receive callbacks,
     * the whole update, the fewest free PBUF_POOL buffers seen while a
     * download ran (of pool_size; pool_size 0 = not sampled) and the Wi-Fi
     * RX frames dropped for lack of a pbuf during this update. */
    uint32_t erase_ms, write_ms, read_ms, recv_ms, total_ms;
    uint16_t pool_min, pool_size;
    uint32_t rx_nopbuf;
};
const char *gw_ota_stage_name(enum gw_ota_stage stage);
/* Short reason for a GW_OTA_ERR_* code ("truncated", "wrong_board",
 * "checksum", ...); "none" for 0, "unknown" otherwise. */
const char *gw_ota_error_name(int32_t code);
void gw_ota_status_update(struct gw_ota_status *s, enum gw_ota_stage stage, uint32_t value);
/* "state=... error=... reason=... image_kib=... erased_kib=... written_kib=...
 * attempts=... erase_ms=... write_ms=... read_ms=... recv_ms=... total_ms=...
 * pool_min=N/M rx_nopbuf=N\n" (pool_min=none before a sample); returns the
 * length or -1. */
int gw_ota_format_status(char *out, size_t cap, const struct gw_ota_status *s);

#endif
