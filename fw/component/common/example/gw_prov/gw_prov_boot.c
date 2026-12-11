#include "gw_prov_boot.h"
#include "gw_prov_config.h"
#include "gw_prov_ota.h"

#include <string.h>

#define CHUNK 256u
#define WRITE_CHUNK 1024u
#define NO_SLOT 0xFFFFFFFFu
#define ERASED 0xFFFFFFFFu
/* rollback(): stopped on purpose after the armed step (rollback test). */
#define ROLLBACK_CUT 1

static const uint8_t k_sign[8] = { '8', '1', '9', '5', '8', '7', '1', '1' };

/* The record header and markers fit before the counter, the counter in the sector. */
typedef char gw_boot_header_fits[GW_BOOT_HEADER_LEN <= GW_BOOT_MARK_CONFIRMED ? 1 : -1];
typedef char gw_boot_counter_fits[
    GW_BOOT_COUNTER_OFFSET + 4u * GW_BOOT_COUNTER_WORDS <= GW_OTA_SECTOR ? 1 : -1];
typedef char gw_boot_tries_fit[GW_BOOT_MAX_TRIES >= 1u &&
                               GW_BOOT_MAX_TRIES <= GW_BOOT_COUNTER_WORDS ? 1 : -1];
typedef char gw_boot_reserved_two[GW_OTA_RESERVED_LEN == 2u * GW_OTA_SECTOR ? 1 : -1];
typedef char gw_boot_work_sector[GW_BOOT_WORK_BUFFER == GW_OTA_SECTOR ? 1 : -1];
typedef char gw_boot_chunks[GW_OTA_SECTOR % WRITE_CHUNK == 0 && WRITE_CHUNK % CHUNK == 0 ? 1 : -1];
typedef char gw_boot_marks_fit[GW_BOOT_MARK_CUT_DONE + 4u <= GW_BOOT_COUNTER_OFFSET ? 1 : -1];
typedef char gw_boot_cut_steps[GW_BOOT_ROLLBACK_STEPS == GW_OTA_CUT_STEPS &&
                               GW_BOOT_ROLLBACK_STEPS <= 15u ? 1 : -1];

/* ------------------------------------------------------------ helpers */

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

/* CRC-32 (IEEE, reflected), nibble table: 64 bytes of table, two lookups
 * per byte. */
uint32_t gw_boot_crc32(uint32_t crc, const uint8_t *p, uint32_t n)
{
    static const uint32_t table[16] = {
        0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu, 0x76DC4190u, 0x6B6B51F4u,
        0x4DB26158u, 0x5005713Cu, 0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
        0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu
    };
    uint32_t i;

    crc = ~crc;
    for (i = 0; i < n; ++i) {
        crc ^= p[i];
        crc = (crc >> 4) ^ table[crc & 15u];
        crc = (crc >> 4) ^ table[crc & 15u];
    }
    return ~crc;
}

uint32_t gw_boot_other(uint32_t slot)
{
    return slot == GW_OTA_SLOT_A ? GW_OTA_SLOT_B : GW_OTA_SLOT_A;
}

static uint32_t slot_end(uint32_t slot)
{
    return slot == GW_OTA_SLOT_A ? GW_OTA_SLOT_A_END : GW_OTA_SLOT_B_END;
}

uint32_t gw_boot_backup_sector(uint32_t slot)
{
    return slot_end(slot) - GW_OTA_RESERVED_LEN;
}

uint32_t gw_boot_state_sector(uint32_t slot)
{
    return slot_end(slot) - GW_OTA_SECTOR;
}

static int is_slot(uint32_t slot)
{
    return slot == GW_OTA_SLOT_A || slot == GW_OTA_SLOT_B;
}

/* ------------------------------------------------------------ image view */

/* An image as the loader would see it once signed: bytes 0..7 are always
 * the signature; with sector0 set, bytes 8..4095 come from that buffer (a
 * backup) instead of the flash. */
struct view {
    const struct gw_boot_flash *fl;
    uint32_t slot;
    const uint8_t *sector0;
};

static int view_read(void *ctx, uint32_t offset, uint8_t *out, uint32_t len)
{
    const struct view *v = ctx;

    if (offset > GW_OTA_MAX_IMAGE_LEN || len > GW_OTA_MAX_IMAGE_LEN - offset)
        return -1;
    while (len) {
        uint32_t take;

        if (offset < 8u) {
            take = 8u - offset < len ? 8u - offset : len;
            memcpy(out, k_sign + offset, take);
        } else if (v->sector0 && offset < GW_OTA_SECTOR) {
            take = GW_OTA_SECTOR - offset < len ? GW_OTA_SECTOR - offset : len;
            memcpy(out, v->sector0 + offset, take);
        } else {
            take = len;
            if (v->fl->read(v->fl->ctx, v->slot + offset, out, take) != 0)
                return -1;
        }
        out += take;
        offset += take;
        len -= take;
    }
    return 0;
}

/* CRC-32 of the view (signature + bytes 8..len); 0 on success. Unlike the
 * SDK byte sum it notices reordered bytes. */
static int view_crc(const struct view *v, uint32_t len, uint32_t *crc)
{
    uint8_t chunk[CHUNK];
    uint32_t c = 0, offset;

    for (offset = 0; offset < len;) {
        uint32_t n = len - offset < CHUNK ? len - offset : CHUNK;

        if (view_read((void *)v, offset, chunk, n) != 0)
            return -1;
        c = gw_boot_crc32(c, chunk, n);
        offset += n;
    }
    *crc = c;
    return 0;
}

/* ------------------------------------------------------------ flash steps */

static int read_word(const struct gw_boot_flash *fl, uint32_t addr, uint32_t *word)
{
    uint8_t b[4];

    if (fl->read(fl->ctx, addr, b, 4) != 0)
        return -1;
    *word = le32(b);
    return 0;
}

/* Programs a word to 0 (bits 1 -> 0 only) and reads it back. */
static int clear_word(const struct gw_boot_flash *fl, uint32_t addr)
{
    static const uint8_t zero[4] = { 0, 0, 0, 0 };
    uint32_t back;

    if (fl->write(fl->ctx, addr, zero, 4) != 0 || read_word(fl, addr, &back) != 0 || back != 0)
        return GW_BOOT_ERR_IO;
    return GW_BOOT_OK;
}

/* 1 if [addr, addr + len) equals data, 0 if not, < 0 on read error. */
static int flash_equals(const struct gw_boot_flash *fl, uint32_t addr, const uint8_t *data,
                        uint32_t len)
{
    uint8_t chunk[CHUNK];
    uint32_t done = 0;

    while (done < len) {
        uint32_t n = len - done < CHUNK ? len - done : CHUNK;

        if (fl->read(fl->ctx, addr + done, chunk, n) != 0)
            return -1;
        if (memcmp(chunk, data + done, n) != 0)
            return 0;
        done += n;
    }
    return 1;
}

static int write_verified(const struct gw_boot_flash *fl, uint32_t addr, const uint8_t *data,
                          uint32_t len)
{
    uint32_t done = 0;

    while (done < len) {
        uint32_t n = len - done < WRITE_CHUNK ? len - done : WRITE_CHUNK;

        if (fl->write(fl->ctx, addr + done, data + done, n) != 0)
            return GW_BOOT_ERR_IO;
        done += n;
    }
    return flash_equals(fl, addr, data, len) == 1 ? GW_BOOT_OK : GW_BOOT_ERR_VERIFY;
}

/* Erases a whole sector and writes data (one sector) into it, read back. */
static int rewrite_sector(const struct gw_boot_flash *fl, uint32_t sector, const uint8_t *data)
{
    if (fl->erase(fl->ctx, sector) != 0)
        return GW_BOOT_ERR_IO;
    return write_verified(fl, sector, data, GW_OTA_SECTOR);
}

/* ------------------------------------------------------------ record */

void gw_boot_encode(const struct gw_boot_record *r, uint8_t out[GW_BOOT_HEADER_LEN])
{
    put32(out + 0, GW_BOOT_MAGIC);
    put32(out + 4, GW_BOOT_VERSION);
    put32(out + 8, r->slot);
    put32(out + 12, r->image_len);
    put32(out + 16, r->image_crc);
    put32(out + 20, r->prev_slot);
    put32(out + 24, r->prev_len);
    put32(out + 28, r->prev_crc);
    put32(out + 32, r->backup_crc);
    put32(out + 36, r->flags);
    put32(out + 40, gw_boot_crc32(0, out, 40));
}

int gw_boot_decode(const uint8_t in[GW_BOOT_HEADER_LEN], struct gw_boot_record *r)
{
    if (le32(in) != GW_BOOT_MAGIC || le32(in + 4) != GW_BOOT_VERSION ||
        le32(in + 40) != gw_boot_crc32(0, in, 40))
        return -1;
    r->slot = le32(in + 8);
    r->image_len = le32(in + 12);
    r->image_crc = le32(in + 16);
    r->prev_slot = le32(in + 20);
    r->prev_len = le32(in + 24);
    r->prev_crc = le32(in + 28);
    r->backup_crc = le32(in + 32);
    r->flags = le32(in + 36);
    if (!is_slot(r->slot) || r->image_len < GW_OTA_MIN_IMAGE_LEN ||
        r->image_len > GW_OTA_MAX_IMAGE_LEN || r->image_len % GW_OTA_SECTOR)
        return -1;
    if (r->prev_slot != NO_SLOT && r->prev_slot != gw_boot_other(r->slot))
        return -1;
    return 0;
}

/* 1 valid record for slot, 0 none/invalid, < 0 read error. */
static int load_record(const struct gw_boot_flash *fl, uint32_t slot, struct gw_boot_record *r)
{
    uint8_t h[GW_BOOT_HEADER_LEN];

    if (fl->read(fl->ctx, gw_boot_state_sector(slot), h, sizeof(h)) != 0)
        return -1;
    return gw_boot_decode(h, r) == 0 && r->slot == slot;
}

/* 1 if the record describes the image now in its slot (CRC-32). */
static int bound(const struct gw_boot_flash *fl, const struct gw_boot_record *r)
{
    struct view v;
    uint32_t crc;

    v.fl = fl;
    v.slot = r->slot;
    v.sector0 = NULL;
    return view_crc(&v, r->image_len, &crc) == 0 && crc == r->image_crc;
}

static int write_record(const struct gw_boot_flash *fl, const struct gw_boot_record *r,
                        uint8_t *buf)
{
    memset(buf, 0xFF, GW_OTA_SECTOR);
    gw_boot_encode(r, buf);
    return rewrite_sector(fl, gw_boot_state_sector(r->slot), buf);
}

/* 1 set, 0 clear, < 0 read error. */
static int mark_set(const struct gw_boot_flash *fl, uint32_t slot, uint32_t offset)
{
    uint32_t w;

    if (read_word(fl, gw_boot_state_sector(slot) + offset, &w) != 0)
        return -1;
    return w != ERASED;
}

static int set_mark(const struct gw_boot_flash *fl, uint32_t slot, uint32_t offset)
{
    int r = mark_set(fl, slot, offset);

    if (r < 0)
        return GW_BOOT_ERR_IO;
    return r ? GW_BOOT_OK : clear_word(fl, gw_boot_state_sector(slot) + offset);
}

/* Used trial words (anything but FFFFFFFF counts) and the first free one. */
static int count_trials(const struct gw_boot_flash *fl, uint32_t slot, uint32_t *used,
                        uint32_t *next)
{
    uint8_t words[4u * GW_BOOT_COUNTER_WORDS];
    uint32_t i;

    if (fl->read(fl->ctx, gw_boot_state_sector(slot) + GW_BOOT_COUNTER_OFFSET, words,
                 sizeof(words)) != 0)
        return -1;
    *used = 0;
    *next = GW_BOOT_COUNTER_WORDS;
    for (i = 0; i < GW_BOOT_COUNTER_WORDS; ++i) {
        if (le32(words + 4u * i) != ERASED)
            ++*used;
        else if (*next == GW_BOOT_COUNTER_WORDS)
            *next = i;
    }
    return 0;
}

/* Length and CRC-32 of a signed-or-cleared image in slot (with the
 * signature assumed); sector0 as in struct view. */
static int measure(const struct gw_boot_flash *fl, uint32_t slot, const uint8_t *sector0,
                   uint32_t *len, uint32_t *crc)
{
    struct view v;

    v.fl = fl;
    v.slot = slot;
    v.sector0 = sector0;
    if (gw_ota_measure_image(view_read, &v, k_sign, len) != GW_OTA_OK)
        return GW_BOOT_ERR_IMAGE;
    return view_crc(&v, *len, crc) == 0 ? GW_BOOT_OK : GW_BOOT_ERR_IO;
}

/* Copies slot's first sector (signature forced) into its backup sector. */
static int backup_slot(const struct gw_boot_flash *fl, uint32_t slot, uint8_t *buf,
                       uint32_t *crc)
{
    int r;

    if (fl->read(fl->ctx, slot, buf, GW_OTA_SECTOR) != 0)
        return GW_BOOT_ERR_IO;
    memcpy(buf, k_sign, sizeof(k_sign));
    if ((r = rewrite_sector(fl, gw_boot_backup_sector(slot), buf)) != GW_BOOT_OK)
        return r;
    *crc = gw_boot_crc32(0, buf, GW_OTA_SECTOR);
    return GW_BOOT_OK;
}

/* ------------------------------------------------------------ install */

uint32_t gw_boot_install_flags(int rollback_test, unsigned cut)
{
    return (rollback_test ? GW_BOOT_FLAG_TEST : 0u) |
           ((uint32_t)(cut & 0xFu) << GW_BOOT_FLAG_CUT_SHIFT);
}

/* The armed cut step of a record, 0 if none (test images only). */
static unsigned flags_cut(uint32_t flags)
{
    unsigned cut = (unsigned)((flags & GW_BOOT_FLAG_CUT_MASK) >> GW_BOOT_FLAG_CUT_SHIFT);

    return (flags & GW_BOOT_FLAG_TEST) && cut <= GW_BOOT_ROLLBACK_STEPS ? cut : 0u;
}

int gw_boot_prepare_install(const struct gw_boot_flash *fl, uint32_t running, uint32_t target,
                            uint32_t image_len, uint32_t flags, uint8_t *buf, uint32_t cap)
{
    struct gw_boot_record r;
    struct view v;
    int e;

    if (!fl || !buf || cap < GW_BOOT_WORK_BUFFER || !is_slot(running) ||
        target != gw_boot_other(running) || image_len < GW_OTA_MIN_IMAGE_LEN ||
        image_len > GW_OTA_MAX_IMAGE_LEN || image_len % GW_OTA_SECTOR)
        return GW_BOOT_ERR_ARGS;
    /* Only the test flag and a cut step 1..5 that comes with it. */
    if ((flags & ~(GW_BOOT_FLAG_TEST | GW_BOOT_FLAG_CUT_MASK)) ||
        ((flags & GW_BOOT_FLAG_CUT_MASK) && flags_cut(flags) == 0))
        return GW_BOOT_ERR_ARGS;
    memset(&r, 0, sizeof(r));
    r.slot = target;
    r.image_len = image_len;
    r.prev_slot = running;
    r.flags = flags;
    /* The new image (still unsigned: the view supplies the signature). */
    v.fl = fl;
    v.slot = target;
    v.sector0 = NULL;
    if (view_crc(&v, image_len, &r.image_crc) != 0)
        return GW_BOOT_ERR_IO;
    if ((e = measure(fl, running, NULL, &r.prev_len, &r.prev_crc)) != GW_BOOT_OK ||
        (e = backup_slot(fl, running, buf, &r.backup_crc)) != GW_BOOT_OK)
        return e;
    return write_record(fl, &r, buf);
}

/* ------------------------------------------------------------ legacy */

/* An image installed by ota2's writer has no record; the other slot then
 * holds the previous image with its signature word cleared ("0000" "8711")
 * and no record bound to it. Creates the record. 0 created, 1 not legacy,
 * < 0 error. */
static int legacy_create(const struct gw_boot_flash *fl, uint32_t running, uint8_t *buf)
{
    struct gw_boot_record r, peer;
    uint32_t other = gw_boot_other(running);
    uint8_t head[8];
    int e;

    if (fl->read(fl->ctx, other, head, sizeof(head)) != 0)
        return GW_BOOT_ERR_IO;
    if (le32(head) != 0 || memcmp(head + 4, k_sign + 4, 4) != 0)
        return 1;
    /* Not legacy if the other image rolled back into this one: its bound
     * record names this slot as previous and carries the rolled-back mark. */
    e = load_record(fl, other, &peer);
    if (e < 0)
        return GW_BOOT_ERR_IO;
    if (e == 1 && peer.prev_slot == running && bound(fl, &peer) &&
        mark_set(fl, other, GW_BOOT_MARK_ROLLED_BACK) != 0)
        return 1;
    memset(&r, 0, sizeof(r));
    r.slot = running;
    r.prev_slot = other;
    if (measure(fl, other, NULL, &r.prev_len, &r.prev_crc) != GW_BOOT_OK)
        return 1;
    if ((e = measure(fl, running, NULL, &r.image_len, &r.image_crc)) != GW_BOOT_OK ||
        (e = backup_slot(fl, other, buf, &r.backup_crc)) != GW_BOOT_OK ||
        (e = write_record(fl, &r, buf)) != GW_BOOT_OK)
        return e;
    return 0;
}

/* ------------------------------------------------------------ rollback */

/* cut: 0, or stop with ROLLBACK_CUT right after that step (rollback test). */
static int rollback(const struct gw_boot_flash *fl, const struct gw_boot_record *r,
                    uint32_t running, uint8_t *buf, unsigned cut)
{
    uint32_t prev = r->prev_slot, len, crc, word;
    struct view v;
    int same, e;

    /* 1. Validate P (backup + flash) before changing anything. */
    if (prev != gw_boot_other(running))
        return GW_BOOT_ERR_PREV;
    if (fl->read(fl->ctx, gw_boot_backup_sector(prev), buf, GW_OTA_SECTOR) != 0)
        return GW_BOOT_ERR_IO;
    if (gw_boot_crc32(0, buf, GW_OTA_SECTOR) != r->backup_crc ||
        memcmp(buf, k_sign, sizeof(k_sign)) != 0)
        return GW_BOOT_ERR_BACKUP;
    if ((e = measure(fl, prev, buf, &len, &crc)) != GW_BOOT_OK)
        return e;
    if (len != r->prev_len)
        return GW_BOOT_ERR_IMAGE;
    if (crc != r->prev_crc)
        return GW_BOOT_ERR_CRC;
    if (cut == 1u)
        return ROLLBACK_CUT;
    /* 2. Informational: P reports that it was rolled back into. */
    (void)set_mark(fl, running, GW_BOOT_MARK_ROLLED_BACK);
    if (cut == 2u)
        return ROLLBACK_CUT;
    /* 3. P's first sector, signature last. */
    same = flash_equals(fl, prev, buf, GW_OTA_SECTOR);
    if (same < 0)
        return GW_BOOT_ERR_IO;
    if (!same) {
        static const uint8_t erased[8] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
        int body = flash_equals(fl, prev + 8u, buf + 8, GW_OTA_SECTOR - 8u);
        int head = flash_equals(fl, prev, erased, sizeof(erased));

        if (body < 0 || head < 0)
            return GW_BOOT_ERR_IO;
        if (!body || !head) {
            if (fl->erase(fl->ctx, prev) != 0)
                return GW_BOOT_ERR_IO;
            if ((e = write_verified(fl, prev + 8u, buf + 8, GW_OTA_SECTOR - 8u)) != GW_BOOT_OK)
                return e;
        }
    }
    if (cut == 3u)
        return ROLLBACK_CUT;
    if (!same) {
        /* 4. The whole image as now in flash, then the signature. */
        v.fl = fl;
        v.slot = prev;
        v.sector0 = NULL;
        if (view_crc(&v, r->prev_len, &crc) != 0)
            return GW_BOOT_ERR_IO;
        if (crc != r->prev_crc)
            return GW_BOOT_ERR_VERIFY;
        if ((e = write_verified(fl, prev, k_sign, sizeof(k_sign))) != GW_BOOT_OK)
            return e;
    }
    if (cut == 4u)
        return ROLLBACK_CUT;
    /* 5. Only now the running image stops being bootable. */
    if (read_word(fl, running, &word) != 0)
        return GW_BOOT_ERR_IO;
    if (word != 0 && (e = clear_word(fl, running)) != GW_BOOT_OK)
        return e;
    return cut == 5u ? ROLLBACK_CUT : GW_BOOT_OK;
}

/* Rollback test: the cut step to use on this boot, 0 for a normal rollback.
 * The CUT_DONE mark is set before any rollback step, so the cut happens
 * once and the reset leaves exactly what step K produced. */
static unsigned take_cut(const struct gw_boot_flash *fl, const struct gw_boot_record *r,
                         uint32_t running, struct gw_boot_info *info)
{
    unsigned cut = flags_cut(r->flags);
    int done;

    if (!cut)
        return 0;
    done = mark_set(fl, running, GW_BOOT_MARK_CUT_DONE);
    if (done != 0) {
        info->cut_done = (uint8_t)(done > 0);
        return 0;
    }
    if (set_mark(fl, running, GW_BOOT_MARK_CUT_DONE) != GW_BOOT_OK)
        return 0;
    info->cut_done = 1;
    return cut;
}

/* ------------------------------------------------------------ boot */

static void no_fallback(const struct gw_boot_flash *fl, struct gw_boot_info *info, int error)
{
    (void)set_mark(fl, info->running, GW_BOOT_MARK_NO_FALLBACK);
    info->state = GW_BOOT_NO_FALLBACK;
    info->error = error;
}

/* 1 if the other slot's record names running as its previous image and
 * marks that it rolled back. */
static int rolled_back_into(const struct gw_boot_flash *fl, uint32_t running)
{
    struct gw_boot_record peer;
    uint32_t other = gw_boot_other(running);

    return load_record(fl, other, &peer) == 1 && peer.prev_slot == running &&
           mark_set(fl, other, GW_BOOT_MARK_ROLLED_BACK) == 1;
}

void gw_boot_start(const struct gw_boot_flash *fl, uint32_t running, uint8_t *buf,
                   uint32_t cap, struct gw_boot_info *info)
{
    struct gw_boot_record r;
    uint32_t used, next;
    int e;

    memset(info, 0, sizeof(*info));
    info->running = running;
    info->prev = NO_SLOT;
    info->state = GW_BOOT_UNMANAGED;
    if (!fl || !buf || cap < GW_BOOT_WORK_BUFFER || !is_slot(running)) {
        info->error = GW_BOOT_ERR_ARGS;
        return;
    }
    e = load_record(fl, running, &r);
    if (e < 0) {
        info->error = GW_BOOT_ERR_IO;
        return;
    }
    if (e == 0 || !bound(fl, &r)) {
        e = legacy_create(fl, running, buf);
        if (e != 0) {
            info->error = e > 0 ? GW_BOOT_OK : e;
            info->rolled_back = (uint8_t)rolled_back_into(fl, running);
            return;
        }
        info->legacy = 1;
        if (load_record(fl, running, &r) != 1 || !bound(fl, &r)) {
            info->error = GW_BOOT_ERR_VERIFY;
            return;
        }
    }
    info->prev = r.prev_slot;
    info->rolled_back = (uint8_t)rolled_back_into(fl, running);
    if (count_trials(fl, running, &used, &next) != 0) {
        no_fallback(fl, info, GW_BOOT_ERR_IO);
        return;
    }
    info->boots = (uint8_t)(used < 255u ? used : 255u);
    if ((e = mark_set(fl, running, GW_BOOT_MARK_CONFIRMED)) != 0) {
        info->state = GW_BOOT_CONFIRMED;
        if (e < 0)
            info->error = GW_BOOT_ERR_IO;
        return;
    }
    if (mark_set(fl, running, GW_BOOT_MARK_NO_FALLBACK) == 1) {
        info->state = GW_BOOT_NO_FALLBACK;
        return;
    }
    info->test = (r.flags & GW_BOOT_FLAG_TEST) || mark_set(fl, running, GW_BOOT_MARK_TEST) == 1;
    info->cut = (uint8_t)flags_cut(r.flags);
    if (info->cut)
        info->cut_done = (uint8_t)(mark_set(fl, running, GW_BOOT_MARK_CUT_DONE) == 1);
    if (used >= GW_BOOT_MAX_TRIES) {
        unsigned cut;

        if (r.prev_slot == NO_SLOT) {
            no_fallback(fl, info, GW_BOOT_ERR_PREV);
            return;
        }
        cut = take_cut(fl, &r, running, info);
        e = rollback(fl, &r, running, buf, cut);
        if (e == ROLLBACK_CUT) {
            info->state = GW_BOOT_ROLLBACK;
            info->cut_hit = (uint8_t)cut;
            return;
        }
        if (e != GW_BOOT_OK) {
            no_fallback(fl, info, e);
            return;
        }
        info->state = GW_BOOT_ROLLBACK;
        return;
    }
    if (next >= GW_BOOT_COUNTER_WORDS ||
        clear_word(fl, gw_boot_state_sector(running) + GW_BOOT_COUNTER_OFFSET + 4u * next) !=
            GW_BOOT_OK) {
        no_fallback(fl, info, GW_BOOT_ERR_IO);
        return;
    }
    info->boots = (uint8_t)(used + 1u);
    info->state = GW_BOOT_PENDING;
}

static int bound_mark(const struct gw_boot_flash *fl, uint32_t running, uint32_t offset)
{
    struct gw_boot_record r;

    if (!fl || !is_slot(running))
        return GW_BOOT_ERR_ARGS;
    if (load_record(fl, running, &r) != 1 || !bound(fl, &r))
        return GW_BOOT_ERR_PREV;
    return set_mark(fl, running, offset);
}

int gw_boot_confirm(const struct gw_boot_flash *fl, uint32_t running)
{
    return bound_mark(fl, running, GW_BOOT_MARK_CONFIRMED);
}

int gw_boot_arm_test(const struct gw_boot_flash *fl, uint32_t running)
{
    return bound_mark(fl, running, GW_BOOT_MARK_TEST);
}

/* ------------------------------------------------------------ monitor */

void gw_boot_monitor_init(struct gw_boot_monitor *m, uint32_t now_ms)
{
    memset(m, 0, sizeof(*m));
    m->start_ms = now_ms;
}

enum gw_boot_action gw_boot_monitor_tick(struct gw_boot_monitor *m, uint32_t now_ms,
                                         int state, int test, int healthy)
{
    if (m->done || state != GW_BOOT_PENDING)
        return GW_BOOT_IDLE;
    if (test) {
        if (now_ms - m->start_ms >= GW_BOOT_TEST_TRIAL_MS) {
            m->done = 1;
            return GW_BOOT_DO_REBOOT;
        }
        return GW_BOOT_IDLE;
    }
    if (!healthy) {
        m->healthy = 0;
    } else if (!m->healthy) {
        m->healthy = 1;
        m->healthy_since = now_ms;
    }
    if (m->healthy && now_ms - m->healthy_since >= GW_BOOT_STABLE_MS) {
        m->done = 1;
        return GW_BOOT_DO_CONFIRM;
    }
    if (now_ms - m->start_ms >= GW_BOOT_TRIAL_MS) {
        m->done = 1;
        return GW_BOOT_DO_REBOOT;
    }
    return GW_BOOT_IDLE;
}

/* ------------------------------------------------------------ text */

static const char *const k_state_names[GW_BOOT_STATE_COUNT] = {
    "starting", "unmanaged", "confirmed", "pending", "no_fallback", "rollback"
};

const char *gw_boot_state_name(int state)
{
    return state >= 0 && state < GW_BOOT_STATE_COUNT ? k_state_names[state] : "unknown";
}

int gw_boot_is_final(int state)
{
    return state == GW_BOOT_UNMANAGED || state == GW_BOOT_CONFIRMED ||
           state == GW_BOOT_NO_FALLBACK;
}

static size_t put_text(char *out, size_t cap, size_t len, const char *s)
{
    size_t n = strlen(s);

    if (len > cap || n > cap - len)
        return cap + 1;
    memcpy(out + len, s, n);
    return len + n;
}

static size_t put_number(char *out, size_t cap, size_t len, uint32_t v)
{
    char digits[10];
    size_t n = 0;

    do {
        digits[n++] = (char)('0' + v % 10u);
        v /= 10u;
    } while (v);
    while (n && len < cap)
        out[len++] = digits[--n];
    return n ? cap + 1 : len;
}

static const char *slot_name(uint32_t slot)
{
    return slot == GW_OTA_SLOT_A ? "OTA1" : slot == GW_OTA_SLOT_B ? "OTA2" : "none";
}

int gw_boot_format(char *out, size_t cap, const struct gw_boot_info *info)
{
    size_t len = 0;

    if (!out || !info || cap == 0)
        return -1;
    len = put_text(out, cap, len, "boot=");
    len = put_text(out, cap, len, gw_boot_state_name(info->state));
    len = put_text(out, cap, len, " slot=");
    len = put_text(out, cap, len, slot_name(info->running));
    len = put_text(out, cap, len, " prev=");
    len = put_text(out, cap, len, slot_name(info->prev));
    len = put_text(out, cap, len, " boots=");
    len = put_number(out, cap, len, info->boots);
    len = put_text(out, cap, len, " max=");
    len = put_number(out, cap, len, GW_BOOT_MAX_TRIES);
    len = put_text(out, cap, len, " test=");
    len = put_number(out, cap, len, info->test);
    len = put_text(out, cap, len, " legacy=");
    len = put_number(out, cap, len, info->legacy);
    len = put_text(out, cap, len, " rolled_back=");
    len = put_number(out, cap, len, info->rolled_back);
    len = put_text(out, cap, len, " error=");
    if (info->error < 0)
        len = put_text(out, cap, len, "-");
    len = put_number(out, cap, len,
                     info->error < 0 ? (uint32_t)-info->error : (uint32_t)info->error);
    if (info->cut) {
        len = put_text(out, cap, len, " cut=");
        len = put_number(out, cap, len, info->cut);
        len = put_text(out, cap, len, " cut_done=");
        len = put_number(out, cap, len, info->cut_done != 0);
    }
    len = put_text(out, cap, len, "\n");
    if (len >= cap)
        return -1;
    out[len] = '\0';
    return (int)len;
}
