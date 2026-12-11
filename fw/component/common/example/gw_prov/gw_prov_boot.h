#ifndef GW_PROV_BOOT_H
#define GW_PROV_BOOT_H

/*
 * Boot confirmation and automatic rollback (tyzb1-v1.0). Pure C, no SDK,
 * no heap, no logging: host-tested in fw/tests/gw_prov/test_boot.c against a
 * fake NOR flash and a model of the KM0 bootloader.
 *
 * KM0 bootloader rule (lib_bootloader_lp.a, boot_flash_lp.o, disassembled;
 * see fw/README.md section 6): BOOT_FLASH_Image1 calls
 * BOOT_FLASH_OTA_Check(OTA2) first and boots OTA2 when it returns 1, else it
 * checks OTA1, else it loops forever ("IMG2 Invalid"). OTA_Check(slot) maps
 * the slot and compares the KM0 image2 header words with "8195" "8711"; if
 * they match it checks the KM4 header behind the KM0 image the same way, and
 * a valid KM0 header followed by an invalid KM4 header hangs the loader
 * (2 s DelayMs loop, no fallback). OTASelectHook and FwCheckCallback are NULL
 * and Force_OTA1_GPIO is 0xFF (rtl8721d_bootcfg.c), so nothing else decides.
 *
 * Per slot (gw_prov_ota.h): [end - 0x2000, end - 0x1000) holds a 4 KiB copy
 * of the slot's own first sector (backup, written before an update leaves
 * the slot), [end - 0x1000, end) the boot record of the image in the slot.
 *
 * Record (written by the installer before the switch, or on the first boot
 * of an image installed by ota2's writer, "legacy": the other slot holds a
 * TYZB1 image whose signature word is cleared and that did not roll back
 * into this one): magic, version, slot, image
 * length and CRC-32 (signature included), the previous slot with its length,
 * CRC-32 and the CRC-32 of its backup, flags, header CRC-32; then one-way markers
 * (FFFFFFFF -> 00000000, no erase): confirmed, test armed, rolled back, no
 * fallback; then GW_BOOT_COUNTER_WORDS trial-boot words. The record binds to
 * the image by its CRC-32: a stale record (for example after a UART
 * flash) does not match and is ignored.
 *
 * Boot (gw_boot_start): a bound, confirmed record -> CONFIRMED. Unconfirmed
 * with fewer than GW_BOOT_MAX_TRIES trial boots -> one more word cleared,
 * PENDING. Exhausted -> rollback, ordered so that every power cut leaves at
 * least one bootable slot (P = previous, C = current):
 *   1. validate P from flash + backup: backup CRC, segment headers, board id,
 *      CRC-32 = the record's; otherwise NO_FALLBACK (keep running C);
 *   2. mark C "rolled back" (informational);
 *   3. unless P's first sector already equals the backup: erase it and write
 *      backup bytes 8..4095 (signature still FF: P invalid, C valid);
 *   4. CRC-32 of P read back from flash; only then write P's 8-byte
 *      signature (P and C valid: OTA2 wins);
 *   5. clear C's signature word if still set (P alone valid);
 *   6. the caller resets.
 * Rollback interruption test (tyzb1-v1.0): an image installed with
 * /ota?rollback_test=1&cut=K carries K (1..5) in its record flags. On the
 * boot that rolls back it first sets the one-way CUT_DONE mark in its own
 * record, then runs the steps above and stops right after step K
 * (state ROLLBACK, cut_hit = K): the glue resets at once. The next boots see
 * CUT_DONE and run the rollback normally, from whatever step K left.
 * A cut in 3 or 4 leaves C bootable and exhausted, so the next boot repeats
 * the rollback from the persistent backup. A cut before 5 with P = OTA2 boots
 * P already; with P = OTA1 it boots C, which repeats 5. C is never
 * invalidated before P is complete and signed. An OTA2 image installed from
 * OTA1 leaves OTA1 signed (gw_prov_ota_writer.c), so its rollback skips 3-4.
 */

#include <stddef.h>
#include <stdint.h>

#define GW_BOOT_MAX_TRIES 3u
#define GW_BOOT_COUNTER_WORDS 32u
#define GW_BOOT_WORK_BUFFER 0x1000u /* caller's work buffer: one sector */

/* Record layout (offsets in the state sector). */
#define GW_BOOT_MAGIC 0x53425A4Au /* "JZBS" */
#define GW_BOOT_VERSION 1u
#define GW_BOOT_HEADER_LEN 44u
#define GW_BOOT_MARK_CONFIRMED 64u
#define GW_BOOT_MARK_TEST 68u
#define GW_BOOT_MARK_ROLLED_BACK 72u
#define GW_BOOT_MARK_NO_FALLBACK 76u
#define GW_BOOT_MARK_CUT_DONE 80u   /* the rollback test cut has happened */
#define GW_BOOT_COUNTER_OFFSET 128u
#define GW_BOOT_FLAG_TEST 1u /* installed with /ota?rollback_test=1 */
/* Rollback steps (1 validate, 2 mark, 3 first sector, 4 signature of P,
 * 5 clear C); /ota?rollback_test=1&cut=K stores K in these flag bits. */
#define GW_BOOT_ROLLBACK_STEPS 5u
#define GW_BOOT_FLAG_CUT_SHIFT 8u
#define GW_BOOT_FLAG_CUT_MASK (0xFu << GW_BOOT_FLAG_CUT_SHIFT)

/* Physical flash access (offsets, not XIP addresses); 0 on success. */
struct gw_boot_flash {
    void *ctx;
    int (*read)(void *ctx, uint32_t addr, uint8_t *out, uint32_t len);
    int (*erase)(void *ctx, uint32_t sector);
    int (*write)(void *ctx, uint32_t addr, const uint8_t *data, uint32_t len);
};

enum gw_boot_state {
    GW_BOOT_STARTING = 0, /* not decided yet */
    GW_BOOT_UNMANAGED,    /* no record (UART flash): no rollback possible */
    GW_BOOT_CONFIRMED,
    GW_BOOT_PENDING,      /* unconfirmed trial boot */
    GW_BOOT_NO_FALLBACK,  /* unconfirmed, but the previous image is gone */
    GW_BOOT_ROLLBACK,     /* rollback done: reset now */
    GW_BOOT_STATE_COUNT
};

/* Why NO_FALLBACK (struct gw_boot_info.error). */
enum {
    GW_BOOT_OK = 0,
    GW_BOOT_ERR_IO = -40,       /* flash read/write/erase failed */
    GW_BOOT_ERR_PREV = -41,     /* no previous slot in the record */
    GW_BOOT_ERR_BACKUP = -42,   /* backup sector CRC or signature wrong */
    GW_BOOT_ERR_IMAGE = -43,    /* previous image headers or board id wrong */
    GW_BOOT_ERR_CRC = -44,      /* previous image CRC-32 differs */
    GW_BOOT_ERR_VERIFY = -45,   /* restored sector or signature read back wrong */
    GW_BOOT_ERR_ARGS = -46
};

struct gw_boot_record {
    uint32_t slot, image_len, image_crc;
    uint32_t prev_slot, prev_len, prev_crc, backup_crc, flags;
};

struct gw_boot_info {
    uint8_t state;       /* enum gw_boot_state */
    uint8_t boots;       /* trial boots used, this one included */
    uint8_t test;        /* never confirms (rollback test) */
    uint8_t legacy;      /* record created on this boot for an ota2 install */
    uint8_t rolled_back; /* the other slot's image rolled back into this one */
    uint8_t cut;         /* rollback test: armed cut step K (0 none) */
    uint8_t cut_done;    /* rollback test: the cut has happened (CUT_DONE mark) */
    uint8_t cut_hit;     /* this boot stopped after rollback step cut_hit: reset now */
    uint32_t running, prev;
    int32_t error;       /* GW_BOOT_ERR_* behind NO_FALLBACK, else 0 */
};

uint32_t gw_boot_other(uint32_t slot);
uint32_t gw_boot_backup_sector(uint32_t slot);
uint32_t gw_boot_state_sector(uint32_t slot);
uint32_t gw_boot_crc32(uint32_t crc, const uint8_t *p, uint32_t n);

/* Decides this boot (see above). running: GW_OTA_SLOT_A or _B. buf: at
 * least GW_BOOT_WORK_BUFFER bytes. Never returns STARTING. */
void gw_boot_start(const struct gw_boot_flash *fl, uint32_t running, uint8_t *buf,
                   uint32_t cap, struct gw_boot_info *info);
/* One-way markers in the running slot's record (bound records only). */
int gw_boot_confirm(const struct gw_boot_flash *fl, uint32_t running);
int gw_boot_arm_test(const struct gw_boot_flash *fl, uint32_t running);

/* Record flags for an install: GW_BOOT_FLAG_TEST when rollback_test, with
 * the cut step K in GW_BOOT_FLAG_CUT_MASK (gw_boot_prepare_install refuses
 * a cut without the test flag or above GW_BOOT_ROLLBACK_STEPS). */
uint32_t gw_boot_install_flags(int rollback_test, unsigned cut);

/* Installer hook, after the new image in target passed every check and
 * before its signature is written: backs up the running slot's first sector
 * into its backup sector, then writes target's record (its CRC-32 read back
 * from flash; previous = running, with the running image's measured length
 * and CRC-32). flags: gw_boot_install_flags(). */
int gw_boot_prepare_install(const struct gw_boot_flash *fl, uint32_t running, uint32_t target,
                            uint32_t image_len, uint32_t flags, uint8_t *buf, uint32_t cap);

/* Record (de)serialisation, exposed for tests. */
void gw_boot_encode(const struct gw_boot_record *r, uint8_t out[GW_BOOT_HEADER_LEN]);
int gw_boot_decode(const uint8_t in[GW_BOOT_HEADER_LEN], struct gw_boot_record *r);

/* Trial supervision. Feed once a second: healthy = STA has an IP and the
 * :8080 listener is bound. */
enum gw_boot_action { GW_BOOT_IDLE = 0, GW_BOOT_DO_CONFIRM, GW_BOOT_DO_REBOOT };
struct gw_boot_monitor {
    uint32_t start_ms, healthy_since;
    uint8_t healthy, done;
};
void gw_boot_monitor_init(struct gw_boot_monitor *m, uint32_t now_ms);
/* state: enum gw_boot_state; test: never confirm, reboot after the short
 * test trial. Returns each action once. */
enum gw_boot_action gw_boot_monitor_tick(struct gw_boot_monitor *m, uint32_t now_ms,
                                         int state, int test, int healthy);

const char *gw_boot_state_name(int state);
/* "boot=<state> slot=OTA1 prev=OTA2 boots=N max=3 test=0 legacy=0
 * rolled_back=0 error=0\n", with " cut=K cut_done=0|1" before the newline
 * when a rollback-test cut is armed; returns the length or -1. */
int gw_boot_format(char *out, size_t cap, const struct gw_boot_info *info);
/* 1 if this image never rolls back on its own (OTA allowed). */
int gw_boot_is_final(int state);

#endif
