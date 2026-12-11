/*
 * Host tests for the own OTA writer (gw_prov_ota_writer.c) against a fake
 * NOR flash (erase -> FF, program -> AND), a fake HTTP server (every
 * connection replays the response from its start) and a model of the KM0
 * bootloader slot choice (lib_bootloader_lp.a BOOT_FLASH_Image1: OTA2 if its
 * KM0 and KM4 headers carry "81958711", else OTA1; a valid KM0 header
 * followed by an invalid KM4 header hangs the bootloader).
 */
#include "gw_prov_ota_writer.h"
#include "gw_prov_ota.h"
#include "gw_prov_config.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;
#define CHECK(x) do { assert(x); ++checks; } while (0)

#define FLASH_LEN 0x200000u
#define MAX_OPS 0x30000u

/* ------------------------------------------------------------ fake flash */

enum op_kind { OP_ERASE, OP_WRITE, OP_READ };
struct op {
    enum op_kind kind;
    uint32_t addr, len;
};

static uint8_t flash[FLASH_LEN];
static struct op ops[MAX_OPS];
static unsigned op_count, fail_op, fail_kind_mask, yields;
static unsigned erase_count[FLASH_LEN / GW_OTA_SECTOR];
static uint32_t drop_byte; /* a program that silently leaves this byte unprogrammed */

static int record(enum op_kind kind, uint32_t addr, uint32_t len)
{
    assert(op_count < MAX_OPS);
    ops[op_count].kind = kind;
    ops[op_count].addr = addr;
    ops[op_count].len = len;
    ++op_count;
    /* A failing op changes nothing: models a power cut just before it. */
    return fail_op && op_count == fail_op && (fail_kind_mask & (1u << kind)) ? -1 : 0;
}

static int conn_open;     /* a connection is open */
static unsigned connects, connect_fail_at, closes;

static int f_erase(void *ctx, uint32_t sector)
{
    (void)ctx;
    assert(sector % GW_OTA_SECTOR == 0 && sector < FLASH_LEN);
    /* ota3: never erase while the server may be sending. */
    assert(!conn_open);
    if (record(OP_ERASE, sector, GW_OTA_SECTOR))
        return -1;
    memset(flash + sector, 0xFF, GW_OTA_SECTOR);
    ++erase_count[sector / GW_OTA_SECTOR];
    return 0;
}

static int f_write(void *ctx, uint32_t addr, const uint8_t *data, uint32_t len)
{
    uint32_t i;

    (void)ctx;
    assert(len && addr < FLASH_LEN && len <= FLASH_LEN - addr);
    assert(len <= 4096u); /* small chunks only */
    if (record(OP_WRITE, addr, len))
        return -1;
    for (i = 0; i < len; ++i) {
        if (drop_byte && addr + i == drop_byte)
            continue;
        flash[addr + i] &= data[i];
    }
    return 0;
}

static int f_read(void *ctx, uint32_t addr, uint8_t *out, uint32_t len)
{
    (void)ctx;
    assert(len && addr < FLASH_LEN && len <= FLASH_LEN - addr);
    if (record(OP_READ, addr, len))
        return -1;
    memcpy(out, flash + addr, len);
    return 0;
}

static void f_yield(void *ctx)
{
    (void)ctx;
    ++yields;
}

/* ------------------------------------------------------------ reports */

static enum gw_ota_stage stages[MAX_OPS];
static uint32_t values[MAX_OPS];
static unsigned report_count;
static unsigned op_at_switch;

static struct gw_ota_image_info prepared;
static unsigned prepares, op_at_prepare;
static int prepare_result;

static int f_prepare(void *ctx, const struct gw_ota_image_info *info)
{
    (void)ctx;
    assert(!conn_open);
    prepared = *info;
    ++prepares;
    op_at_prepare = op_count;
    return prepare_result;
}

static void f_report(void *ctx, enum gw_ota_stage stage, uint32_t value)
{
    (void)ctx;
    assert(report_count < MAX_OPS);
    stages[report_count] = stage;
    values[report_count++] = value;
    if (stage == GW_OTA_STAGE_SWITCH)
        op_at_switch = op_count;
}

static unsigned count_stage(enum gw_ota_stage stage)
{
    unsigned i, n = 0;

    for (i = 0; i < report_count; ++i)
        n += stages[i] == stage;
    return n;
}

/* ------------------------------------------------------------ stream */

static uint8_t stream[0x120000];
static uint32_t stream_len, stream_pos;
static const uint32_t *chunks;
static unsigned chunk_count, chunk_index;
static uint32_t timeout_at = 0xFFFFFFFFu; /* recv fails once this many bytes were delivered */

/* Second-connection variant of the stream (header change test). */
static uint8_t stream2[0x120000];
static uint32_t stream2_len;
static int use_stream2;

static int f_connect(void *ctx)
{
    (void)ctx;
    assert(!conn_open);
    ++connects;
    if (connect_fail_at && connects == connect_fail_at)
        return -1;
    conn_open = 1;
    stream_pos = 0;
    chunk_index = 0;
    if (use_stream2 && connects == 2) {
        memcpy(stream, stream2, stream2_len);
        stream_len = stream2_len;
    }
    return 0;
}

static void f_close(void *ctx)
{
    (void)ctx;
    assert(conn_open);
    conn_open = 0;
    ++closes;
}

static int f_recv(void *ctx, uint8_t *buf, uint32_t cap)
{
    uint32_t n;

    (void)ctx;
    assert(conn_open);
    if (stream_pos >= timeout_at)
        return -1;
    if (stream_pos >= stream_len)
        return 0;
    n = chunks ? chunks[chunk_index++ % chunk_count] : 1024u;
    if (n > cap)
        n = cap;
    if (n > stream_len - stream_pos)
        n = stream_len - stream_pos;
    if (timeout_at != 0xFFFFFFFFu && n > timeout_at - stream_pos)
        n = timeout_at - stream_pos;
    memcpy(buf, stream + stream_pos, n);
    stream_pos += n;
    return (int)n;
}

static const struct gw_ota_io io = {
    NULL, f_connect, f_close, f_recv, f_erase, f_write, f_read, f_yield, f_report, f_prepare
};

/* ------------------------------------------------------------ images */

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint32_t segment(uint8_t *img, uint32_t at, uint32_t address, uint32_t size, uint8_t fill)
{
    memcpy(img + at, "81958711", 8);
    put32(img + at + 8, size);
    put32(img + at + 12, address);
    memset(img + at + 16, 0xFF, 16);
    memset(img + at + 32, fill, size);
    return at + 32 + size;
}

/* A layout gw_ota_check_image() accepts, len bytes (sector multiple). */
static void build_image(uint8_t *img, uint32_t len, uint8_t fill, int board_id)
{
    const uint32_t km4 = 0x4000u;
    uint32_t p, xip = len - km4 - 3u * 32u - 0x400u - 0x3000u - 16u;

    memset(img, 0xFF, len);
    p = segment(img, 0, 0x0C000020u, 0x3000u, fill);
    p = segment(img, p, 0x00084000u, 0x200u, (uint8_t)(fill + 1));
    assert(((p + 0xFFFu) & ~0xFFFu) == km4);
    p = segment(img, km4, 0x0E000020u, xip, (uint8_t)(fill + 2));
    if (board_id)
        memcpy(img + km4 + 32 + 77, GW_BOARD_ID, sizeof(GW_BOARD_ID) - 1);
    p = segment(img, p, 0x10005000u, 0x400u, (uint8_t)(fill + 3));
    p = segment(img, p, 0x02000020u, 0x3000u, (uint8_t)(fill + 4));
    assert(((p + 0xFFFu) & ~0xFFFu) == len);
}

static uint32_t image_sum(const uint8_t *img, uint32_t len)
{
    uint32_t i, s = 0;

    for (i = 0; i < len; ++i)
        s += img[i];
    return s;
}

static uint8_t new_img[GW_OTA_MAX_IMAGE_LEN];
static uint8_t old_img[0x40000];
#define OLD_LEN 0x40000u

/* Head + OTA_All.bin (+ extra trailing bytes). checksum_delta corrupts the
 * header checksum; content_length: 0 = correct, 1 = absent, 2 = wrong. */
static void build_stream(uint32_t len, uint32_t checksum_delta, int content_length, uint32_t extra)
{
    char head[256];
    uint32_t total = 32u + len;
    int n;

    if (content_length == 1)
        n = snprintf(head, sizeof(head), "HTTP/1.0 200 OK\r\nServer: SimpleHTTP/0.6\r\n\r\n");
    else
        n = snprintf(head, sizeof(head), "HTTP/1.0 200 OK\r\nServer: SimpleHTTP/0.6\r\n"
                     "Content-type: application/octet-stream\r\nContent-Length: %u\r\n"
                     "Last-Modified: Thu, 10 Dec 2026 16:00:00 GMT\r\n\r\n",
                     (unsigned)(content_length == 2 ? total + 1u : total));
    assert(n > 0 && (size_t)n < sizeof(head));
    memcpy(stream, head, (size_t)n);
    stream_len = (uint32_t)n;
    memset(stream + stream_len, 0, 32);
    put32(stream + stream_len + 0, 0xFFFFFFFFu);  /* FwVer: unused */
    put32(stream + stream_len + 4, 1u);
    memcpy(stream + stream_len + 8, "OTA", 4);
    put32(stream + stream_len + 12, 24u);
    put32(stream + stream_len + 16, image_sum(new_img, len) + checksum_delta);
    put32(stream + stream_len + 20, len);
    put32(stream + stream_len + 24, 32u);
    put32(stream + stream_len + 28, 0x08006000u);
    stream_len += 32;
    memcpy(stream + stream_len, new_img, len);
    stream_len += len;
    assert(stream_len + extra <= sizeof(stream));
    memset(stream + stream_len, 0x5A, extra);
    stream_len += extra;
}

static uint32_t head_len(void)
{
    const uint8_t *p = stream;

    while (memcmp(p, "\r\n\r\n", 4) != 0)
        ++p;
    return (uint32_t)(p - stream) + 4u;
}

/* Flash with a valid running image in `running` and stale bytes elsewhere. */
static uint32_t running_slot, target_slot;
static uint8_t before[FLASH_LEN];

static uint8_t pattern[FLASH_LEN];

static void reset_flash(uint32_t running)
{
    uint32_t i;

    if (pattern[1] == 0) {
        for (i = 0; i < FLASH_LEN; ++i)
            pattern[i] = (uint8_t)(i * 7u + 3u);
    }
    running_slot = running;
    target_slot = running == GW_OTA_SLOT_A ? GW_OTA_SLOT_B : GW_OTA_SLOT_A;
    memcpy(flash, pattern, FLASH_LEN);
    memcpy(flash + running, old_img, OLD_LEN);
    /* A stale, unsigned image in the target slot (an earlier failed OTA). */
    memset(flash + target_slot, 0xFF, 8);
    memcpy(before, flash, FLASH_LEN);
    memset(erase_count, 0, sizeof(erase_count));
    op_count = report_count = yields = op_at_switch = 0;
    conn_open = 0;
    connects = connect_fail_at = closes = 0;
    prepares = op_at_prepare = 0;
    prepare_result = 0;
    use_stream2 = 0;
    memset(&prepared, 0, sizeof(prepared));
    fail_op = 0;
    fail_kind_mask = 0;
    drop_byte = 0;
    stream_pos = 0;
    chunk_index = 0;
    timeout_at = 0xFFFFFFFFu;
}

/* ------------------------------------------------------------ bootloader model */

enum boot { BOOT_NONE, BOOT_OTA1, BOOT_OTA2, BOOT_HANG };

static int km0_valid(uint32_t slot)
{
    return memcmp(flash + slot, "81958711", 8) == 0;
}

static int slot_ok(uint32_t slot, int *hang)
{
    uint32_t ls;

    *hang = 0;
    if (!km0_valid(slot))
        return 0;
    ls = get32(flash + slot + 8) + 32u;
    ls += get32(flash + slot + ls + 8) + 32u;
    ls = (ls + 0xFFFu) & ~0xFFFu;
    if (slot + ls + 8 > FLASH_LEN || memcmp(flash + slot + ls, "81958711", 8) != 0) {
        *hang = 1;
        return 0;
    }
    return 1;
}

static enum boot boot_choice(void)
{
    int hang;

    if (slot_ok(GW_OTA_SLOT_B, &hang))
        return BOOT_OTA2;
    if (hang)
        return BOOT_HANG;
    if (slot_ok(GW_OTA_SLOT_A, &hang))
        return BOOT_OTA1;
    return hang ? BOOT_HANG : BOOT_NONE;
}

static enum boot slot_boot(uint32_t slot)
{
    return slot == GW_OTA_SLOT_A ? BOOT_OTA1 : BOOT_OTA2;
}

/* ------------------------------------------------------------ invariants */

/* Nothing outside the target extent changed, except (after a switch) the
 * first 4 bytes of the running slot. */
static void check_untouched(uint32_t len, int switched)
{
    /* ota3: only an update into OTA1 clears the running OTA2's word 0. */
    int clears = switched && target_slot == GW_OTA_SLOT_A;
    uint32_t skip = clears ? 4u : 0u;

    if (clears)
        CHECK(memcmp(flash + running_slot, "\0\0\0\0", 4) == 0);
    /* [0, running + skip), [running + skip, target), [target + len, end) or
     * the mirrored order: compare everything but the two allowed spans. */
    if (running_slot < target_slot) {
        CHECK(memcmp(flash, before, running_slot) == 0);
        CHECK(memcmp(flash + running_slot + skip, before + running_slot + skip,
                     target_slot - running_slot - skip) == 0);
    } else {
        CHECK(memcmp(flash, before, target_slot) == 0);
        CHECK(memcmp(flash + target_slot + len, before + target_slot + len,
                     running_slot - target_slot - len) == 0);
        CHECK(memcmp(flash + running_slot + skip, before + running_slot + skip,
                     FLASH_LEN - running_slot - skip) == 0);
        return;
    }
    CHECK(memcmp(flash + target_slot + len, before + target_slot + len,
                 FLASH_LEN - target_slot - len) == 0);
}

/* No erase or write reached the running slot, nothing left the target extent
 * or its window, and every sector was erased at most once. */
static void check_ops(uint32_t len, int switched)
{
    uint32_t limit = target_slot == GW_OTA_SLOT_A ? GW_OTA_SLOT_A_END : GW_OTA_SLOT_B_END;
    unsigned i, switch_writes = 0, last_erase = 0, first_read = MAX_OPS, first_write = MAX_OPS;
    uint32_t next_sector = target_slot;

    for (i = 0; i < op_count; ++i) {
        const struct op *o = &ops[i];

        if (o->kind == OP_READ) {
            if (first_read == MAX_OPS)
                first_read = i;
            continue;
        }
        if (o->kind == OP_ERASE) {
            CHECK(first_write == MAX_OPS);              /* every erase before any write */
            CHECK(o->addr == next_sector);              /* in order, from the slot start */
            next_sector += GW_OTA_SECTOR;
            CHECK(o->addr + GW_OTA_SECTOR <= target_slot + len);
            CHECK(o->addr + GW_OTA_SECTOR <= limit);
            last_erase = i;
            continue;
        }
        if (first_write == MAX_OPS)
            first_write = i;
        if (o->addr == running_slot && o->len == 4u) {
            CHECK(switched && i + 2 >= op_count);      /* the last write */
            CHECK(target_slot == GW_OTA_SLOT_A);
            ++switch_writes;
            continue;
        }
        CHECK(o->addr >= target_slot && o->addr + o->len <= target_slot + len);
        if (o->addr == target_slot) {
            CHECK(o->len == 8u && switched);            /* signature only at the switch */
            CHECK(i > first_read);                      /* after the read-back verify */
            ++switch_writes;
        } else {
            CHECK(o->addr >= target_slot + 8u);
            /* The sector of every written byte was erased before. */
            CHECK(o->addr + o->len <= next_sector);
        }
    }
    CHECK(switch_writes == (switched ? (target_slot == GW_OTA_SLOT_A ? 2u : 1u) : 0u));
    for (i = 0; i < FLASH_LEN / GW_OTA_SECTOR; ++i)
        CHECK(erase_count[i] <= 1u);
    (void)last_erase;
}

static int install(void)
{
    static uint8_t buf[GW_OTA_WRITER_MAX_HEAD];

    return gw_ota_install(&io, running_slot, buf, sizeof(buf));
}

/* ------------------------------------------------------------ tests */

static const uint32_t chunk_1024[] = { 1024u };
static const uint32_t chunk_odd[] = { 1u, 7u, 13u, 1000u, 3u, 511u, 1024u, 2u, 999u };
static const uint32_t chunk_1[] = { 1u };
static const uint32_t chunk_512[] = { 512u };

static void success_case(uint32_t running, uint32_t len, const uint32_t *pattern, unsigned n,
                         int content_length, uint32_t extra)
{
    reset_flash(running);
    build_image(new_img, len, 0x30, 1);
    build_stream(len, 0, content_length, extra);
    chunks = pattern;
    chunk_count = n;
    CHECK(boot_choice() == slot_boot(running));
    CHECK(install() == GW_OTA_OK);
    CHECK(memcmp(flash + target_slot, new_img, len) == 0);   /* incl. the signature */
    if (target_slot == GW_OTA_SLOT_A)
        CHECK(memcmp(flash + running_slot, "\0\0\0\0", 4) == 0);
    else                                                     /* OTA1 stays a fallback */
        CHECK(memcmp(flash + running_slot, old_img, OLD_LEN) == 0);
    /* Two connections, both closed; prepare once, before the switch. */
    CHECK(connects == 2 && closes == 2 && !conn_open);
    CHECK(prepares == 1 && op_at_prepare <= op_at_switch && op_at_switch > 0);
    CHECK(prepared.target == target_slot && prepared.running == running_slot);
    CHECK(prepared.image_len == len && prepared.checksum == image_sum(new_img, len));
    check_untouched(len, 1);
    check_ops(len, 1);
    CHECK(boot_choice() == slot_boot(target_slot));
    /* Erased exactly the image extent, one erase per sector. */
    CHECK(erase_count[(target_slot + len) / GW_OTA_SECTOR] == 0);
    CHECK(erase_count[(target_slot + len - 1) / GW_OTA_SECTOR] == 1);
    /* One yield per erased sector plus one per 4 KiB of verify reads. */
    CHECK(yields >= 2u * (len / GW_OTA_SECTOR) - 1u);
    /* Trailing bytes are not read beyond what completes the image. */
    CHECK(stream_pos <= stream_len);
    /* Reports: header, erase progress up to the whole image, then write
     * progress, verify, switch. */
    CHECK(stages[0] == GW_OTA_STAGE_HEADER_OK && values[0] == len / 1024u);
    CHECK(stages[1] == GW_OTA_STAGE_ERASE && values[1] == 4u);
    {
        unsigned i = 1;

        while (stages[i] == GW_OTA_STAGE_ERASE)
            ++i;
        CHECK(values[i - 1] == len / 1024u && stages[i] == GW_OTA_STAGE_WRITE);
        for (; i < report_count; ++i)
            CHECK(stages[i] != GW_OTA_STAGE_ERASE);
    }
    CHECK(count_stage(GW_OTA_STAGE_ERASE) >= len / GW_OTA_WRITER_PROGRESS_STEP);
    CHECK(count_stage(GW_OTA_STAGE_ERASE) <= len / GW_OTA_WRITER_PROGRESS_STEP + 2u);
    CHECK(count_stage(GW_OTA_STAGE_WRITE) <= len / GW_OTA_WRITER_PROGRESS_STEP + 2u);
    CHECK(stages[report_count - 2] == GW_OTA_STAGE_VERIFY_OK);
    CHECK(stages[report_count - 1] == GW_OTA_STAGE_SWITCH);
    CHECK(count_stage(GW_OTA_STAGE_FAILED) == 0 && count_stage(GW_OTA_STAGE_REJECTED) == 0);
    {
        unsigned i;
        uint32_t last_erase = 0, last_write = 0;

        for (i = 0; i < report_count; ++i) {
            if (stages[i] == GW_OTA_STAGE_ERASE)
                last_erase = values[i];
            if (stages[i] == GW_OTA_STAGE_WRITE)
                last_write = values[i];
        }
        CHECK(last_erase == len / 1024u && last_write == len / 1024u);
    }
}

static void successes(void)
{
    success_case(GW_OTA_SLOT_A, 0x20000u, chunk_1024, 1, 0, 0);
    success_case(GW_OTA_SLOT_B, 0x20000u, chunk_1024, 1, 0, 0);
    success_case(GW_OTA_SLOT_A, 0x20000u, chunk_odd, 9, 0, 0);
    success_case(GW_OTA_SLOT_A, 0x20000u, chunk_1, 1, 1, 0);       /* no Content-Length */
    success_case(GW_OTA_SLOT_B, 0x20000u, chunk_512, 1, 0, 5000u); /* trailing bytes ignored */
    /* Largest image: erase ends exactly at 0x1FA000 / 0x0FA000, where the
     * reserved backup and state sectors begin. */
    success_case(GW_OTA_SLOT_A, GW_OTA_MAX_IMAGE_LEN, chunk_1024, 1, 0, 0);
    CHECK(GW_OTA_SLOT_B + GW_OTA_MAX_IMAGE_LEN == 0x1FA000u);
    CHECK(erase_count[0x1F9000u / GW_OTA_SECTOR] == 1 && erase_count[0x1FA000u / GW_OTA_SECTOR] == 0);
    CHECK(erase_count[0x1FB000u / GW_OTA_SECTOR] == 0);
    success_case(GW_OTA_SLOT_B, GW_OTA_MAX_IMAGE_LEN, chunk_odd, 9, 0, 0);
    CHECK(erase_count[0x0F9000u / GW_OTA_SECTOR] == 1 && erase_count[0x0FA000u / GW_OTA_SECTOR] == 0);
    CHECK(erase_count[0x0FB000u / GW_OTA_SECTOR] == 0);
}

/* A failed install: running slot valid and selected, no switch, target
 * signature still erased, and the given stage/code reported last. */
static void expect_failure(int rc, int code, enum gw_ota_stage stage, uint32_t len)
{
    CHECK(rc == code);
    CHECK(!conn_open);                          /* every connection closed */
    CHECK(report_count > 0 && stages[report_count - 1] == stage);
    CHECK(values[report_count - 1] == (uint32_t)-code);
    CHECK(op_at_switch == 0 || code == GW_OTA_ERR_SWITCH);
    CHECK(prepares == 0 || code == GW_OTA_ERR_SWITCH || code == GW_OTA_ERR_PREPARE);
    if (code != GW_OTA_ERR_SWITCH) {
        CHECK(memcmp(flash + running_slot, before + running_slot, OLD_LEN) == 0);
        check_untouched(len, 0);
        check_ops(len, 0);
    }
    CHECK(boot_choice() == slot_boot(running_slot));
}

static void prepare(uint32_t running, uint32_t len)
{
    reset_flash(running);
    build_image(new_img, len, 0x40, 1);
    build_stream(len, 0, 0, 0);
    chunks = chunk_odd;
    chunk_count = 9;
}

static void header_rejects(void)
{
    static const struct { uint32_t at, value; int code; } cases[] = {
        { 4, 2u, GW_OTA_ERR_COUNT },            /* two images */
        { 4, 0u, GW_OTA_ERR_COUNT },
        { 12, 32u, GW_OTA_ERR_HDRLEN },
        { 20, GW_OTA_MAX_IMAGE_LEN + 0x1000u, GW_OTA_ERR_SIZE },
        { 20, 0x20001u, GW_OTA_ERR_SIZE },      /* not sector aligned */
        { 20, 0u, GW_OTA_ERR_SIZE },
        { 24, 40u, GW_OTA_ERR_OFFSET },
    };
    unsigned i;
    uint32_t h;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        prepare(GW_OTA_SLOT_A, 0x20000u);
        build_stream(0x20000u, 0, 1, 0); /* no Content-Length: the header check decides */
        h = head_len();
        put32(stream + h + cases[i].at, cases[i].value);
        expect_failure(install(), cases[i].code, GW_OTA_STAGE_REJECTED, 0x20000u);
        CHECK(op_count == 0);                   /* nothing erased, written or read */
    }
    prepare(GW_OTA_SLOT_B, 0x20000u);
    stream[head_len() + 8] = 'X';               /* image id */
    expect_failure(install(), GW_OTA_ERR_ID, GW_OTA_STAGE_REJECTED, 0x20000u);
    CHECK(op_count == 0);
    /* Content-Length must match 32 + image length. */
    prepare(GW_OTA_SLOT_A, 0x20000u);
    build_stream(0x20000u, 0, 2, 0);
    expect_failure(install(), GW_OTA_ERR_LENGTH, GW_OTA_STAGE_REJECTED, 0x20000u);
    CHECK(op_count == 0);
    /* Only 32 header bytes then EOF: the probe passes, the extent is erased,
     * the download is truncated; nothing is written, the running slot stays. */
    prepare(GW_OTA_SLOT_A, 0x20000u);
    stream_len = head_len() + 32u;
    expect_failure(install(), GW_OTA_ERR_TRUNCATED, GW_OTA_STAGE_FAILED, 0x20000u);
    CHECK(count_stage(GW_OTA_STAGE_ERASE) > 0 && count_stage(GW_OTA_STAGE_WRITE) == 0);
    CHECK(connects == 2);
    /* Not a slot start: refused before anything. */
    prepare(GW_OTA_SLOT_A, 0x20000u);
    {
        static uint8_t buf[GW_OTA_WRITER_MAX_HEAD];

        CHECK(gw_ota_install(&io, 0x007000u, buf, sizeof(buf)) == GW_OTA_ERR_ARGS);
        CHECK(gw_ota_install(&io, GW_OTA_SLOT_A, buf, GW_OTA_WRITER_MAX_HEAD - 1u) == GW_OTA_ERR_ARGS);
        CHECK(gw_ota_install(&io, GW_OTA_SLOT_A, NULL, sizeof(buf)) == GW_OTA_ERR_ARGS);
        CHECK(gw_ota_install(NULL, GW_OTA_SLOT_A, buf, sizeof(buf)) == GW_OTA_ERR_ARGS);
        CHECK(op_count == 0 && connects == 0);
    }
}

static void http_rejects(void)
{
    static const char *const heads[] = {
        "HTTP/1.0 404 File not found\r\n\r\n",
        "HTTP/1.1 301 Moved\r\nLocation: http://x/\r\n\r\n",
        "HTTP/2.0 200 OK\r\n\r\n",
        "HTTP/1.0 2000 OK\r\n\r\n",
        "HTTP/1.0 20x OK\r\n\r\n",
        "ICY 200 OK\r\n\r\n",
        "HTTP/1.0 200 OK\r\nContent-Length: 12x\r\n\r\n",
        "HTTP/1.0 200 OK\r\nContent-Length: 1\r\nContent-Length: 1\r\n\r\n",
        "HTTP/1.0 200 OK\r\nno colon here\r\n\r\n",
        "HTTP/1.0 200 OK\r\nContent-Length: 99999999999\r\n\r\n",
    };
    unsigned i;

    for (i = 0; i < sizeof(heads) / sizeof(heads[0]); ++i) {
        prepare(GW_OTA_SLOT_A, 0x20000u);
        stream_len = (uint32_t)strlen(heads[i]);
        memcpy(stream, heads[i], stream_len);
        memset(stream + stream_len, 0, 64);
        stream_len += 64;
        expect_failure(install(), GW_OTA_ERR_HTTP, GW_OTA_STAGE_REJECTED, 0x20000u);
        CHECK(op_count == 0);
    }
    /* Head longer than GW_OTA_WRITER_MAX_HEAD. */
    prepare(GW_OTA_SLOT_A, 0x20000u);
    memcpy(stream, "HTTP/1.0 200 OK\r\nX: ", 20);
    memset(stream + 20, 'a', 2000);
    memcpy(stream + 2020, "\r\n\r\n", 4);
    stream_len = 2024;
    expect_failure(install(), GW_OTA_ERR_HTTP, GW_OTA_STAGE_REJECTED, 0x20000u);
    CHECK(op_count == 0 && stream_pos <= GW_OTA_WRITER_MAX_HEAD);
    /* EOF / timeout before the head ends. */
    prepare(GW_OTA_SLOT_A, 0x20000u);
    stream_len = 10;
    expect_failure(install(), GW_OTA_ERR_TRUNCATED, GW_OTA_STAGE_FAILED, 0x20000u);
    prepare(GW_OTA_SLOT_A, 0x20000u);
    timeout_at = 10;
    expect_failure(install(), GW_OTA_ERR_RECV, GW_OTA_STAGE_FAILED, 0x20000u);
    CHECK(op_count == 0);
}

static void head_parser(void)
{
    uint32_t status, cl;
    size_t hl;
    const char *h;

    h = "HTTP/1.0 200 OK\r\nContent-Length: 0042 \r\n\r\nBODY";
    CHECK(gw_ota_parse_http_head(h, strlen(h), &status, &cl, &hl) == GW_OTA_OK);
    CHECK(status == 200 && cl == 42 && hl == strlen(h) - 4);
    h = "HTTP/1.1 200\ncontent-LENGTH:7\n\n";
    CHECK(gw_ota_parse_http_head(h, strlen(h), &status, &cl, &hl) == GW_OTA_OK);
    CHECK(status == 200 && cl == 7 && hl == strlen(h));
    h = "HTTP/1.0 200 OK\r\nX-Content-Length: 5\r\n\r\n";
    CHECK(gw_ota_parse_http_head(h, strlen(h), &status, &cl, &hl) == GW_OTA_OK);
    CHECK(cl == 0xFFFFFFFFu);
    h = "HTTP/1.0 200 OK\r\nContent-Length: 4294967295\r\n\r\n";
    CHECK(gw_ota_parse_http_head(h, strlen(h), &status, &cl, &hl) == GW_OTA_ERR_HTTP);
    h = "HTTP/1.0 200 OK\r\nContent-Length: 4294967294\r\n\r\n";
    CHECK(gw_ota_parse_http_head(h, strlen(h), &status, &cl, &hl) == GW_OTA_OK && cl == 4294967294u);
    h = "HTTP/1.0 200 OK\r\nContent-Length:\r\n\r\n";
    CHECK(gw_ota_parse_http_head(h, strlen(h), &status, &cl, &hl) == GW_OTA_ERR_HTTP);
    h = "HTTP/1.0 200 OK\r\nContent-Length: 5\r\n";
    CHECK(gw_ota_parse_http_head(h, strlen(h), &status, &cl, &hl) == 1);  /* need more */
    CHECK(gw_ota_parse_http_head(h, 0, &status, &cl, &hl) == 1);
    CHECK(gw_ota_parse_http_head(NULL, 4, &status, &cl, &hl) == GW_OTA_ERR_HTTP);
    h = "HTTP/1.0 20";
    CHECK(gw_ota_parse_http_head(h, strlen(h), &status, &cl, &hl) == 1);
    h = "HTTP/1.0 200 OK\r\n\r\n";
    CHECK(gw_ota_parse_http_head(h, strlen(h), &status, &cl, &hl) == GW_OTA_OK);
    CHECK(status == 200 && hl == strlen(h));
}

static void body_failures(void)
{
    const uint32_t len = 0x20000u;
    uint32_t h;
    int rc;

    /* Receive timeout at several points of the image. */
    static const uint32_t cut[] = { 1, 8, 9, 40, 0x1000, 0x1001, 0x10000, 0x1FFFF };
    unsigned i;

    for (i = 0; i < sizeof(cut) / sizeof(cut[0]); ++i) {
        prepare(GW_OTA_SLOT_A, len);
        h = head_len();
        timeout_at = h + 32u + cut[i];
        expect_failure(install(), GW_OTA_ERR_RECV, GW_OTA_STAGE_FAILED, len);
        CHECK(!km0_valid(target_slot));
        prepare(GW_OTA_SLOT_B, len);
        stream_len = h + 32u + cut[i];
        expect_failure(install(), GW_OTA_ERR_TRUNCATED, GW_OTA_STAGE_FAILED, len);
    }
    /* Checksum mismatch. */
    prepare(GW_OTA_SLOT_A, len);
    build_stream(len, 1u, 0, 0);
    expect_failure(install(), GW_OTA_ERR_CHECKSUM, GW_OTA_STAGE_VERIFY_FAILED, len);
    CHECK(!km0_valid(target_slot));
    /* A program that silently leaves one byte as FF fails the read-back
     * checksum (the byte at 0x1234 of the image is 0x40, not 0xFF). */
    prepare(GW_OTA_SLOT_B, len);
    drop_byte = target_slot + 0x1234u;
    CHECK(new_img[0x1234] != 0xFF);
    rc = install();
    CHECK(rc == GW_OTA_ERR_CHECKSUM);
    expect_failure(rc, GW_OTA_ERR_CHECKSUM, GW_OTA_STAGE_VERIFY_FAILED, len);
    /* Foreign board (no TYZB1 marker), consistent checksum. */
    reset_flash(GW_OTA_SLOT_A);
    build_image(new_img, len, 0x50, 0);
    build_stream(len, 0, 0, 0);
    expect_failure(install(), GW_OTA_ERR_BOARD, GW_OTA_STAGE_VERIFY_FAILED, len);
    CHECK(!km0_valid(target_slot));
    /* Wrong signature bytes in the stream, checksum consistent with them. */
    reset_flash(GW_OTA_SLOT_B);
    build_image(new_img, len, 0x50, 1);
    new_img[7] = '2';
    build_stream(len, 0, 0, 0);
    expect_failure(install(), GW_OTA_ERR_SIGNATURE, GW_OTA_STAGE_VERIFY_FAILED, len);
    /* Broken KM4 header (would hang the bootloader if signed). */
    reset_flash(GW_OTA_SLOT_A);
    build_image(new_img, len, 0x50, 1);
    new_img[0x4000] ^= 1u;
    build_stream(len, 0, 0, 0);
    expect_failure(install(), GW_OTA_ERR_LAYOUT, GW_OTA_STAGE_VERIFY_FAILED, len);
    /* One corrupted byte of the downloaded image (header from the good file). */
    prepare(GW_OTA_SLOT_B, len);
    h = head_len();
    stream[h + 32u + 0x9000u] ^= 0x20u;
    expect_failure(install(), GW_OTA_ERR_CHECKSUM, GW_OTA_STAGE_VERIFY_FAILED, len);
    CHECK(!km0_valid(target_slot));
    /* The file changed between the probe and the download: the second
     * header differs, nothing is written. */
    prepare(GW_OTA_SLOT_A, len);
    memcpy(stream2, stream, stream_len);
    stream2_len = stream_len;
    stream2[head_len() + 16u] ^= 1u;
    use_stream2 = 1;
    expect_failure(install(), GW_OTA_ERR_CHANGED, GW_OTA_STAGE_FAILED, len);
    CHECK(count_stage(GW_OTA_STAGE_WRITE) == 0 && connects == 2);
    /* Same header, but the second response announces another length. */
    prepare(GW_OTA_SLOT_B, len);
    {
        static uint8_t saved[sizeof(stream)];
        uint32_t saved_len = stream_len;

        memcpy(saved, stream, stream_len);
        build_stream(len, 0, 2, 0);
        memcpy(stream2, stream, stream_len);
        stream2_len = stream_len;
        memcpy(stream, saved, saved_len);
        stream_len = saved_len;
    }
    use_stream2 = 1;
    expect_failure(install(), GW_OTA_ERR_LENGTH, GW_OTA_STAGE_FAILED, len);
    CHECK(count_stage(GW_OTA_STAGE_WRITE) == 0 && connects == 2);
    /* The server goes away after the probe. */
    prepare(GW_OTA_SLOT_B, len);
    connect_fail_at = 2;
    rc = install();
    CHECK(rc != GW_OTA_OK && connects == 2);
    expect_failure(rc, rc, GW_OTA_STAGE_FAILED, len);
    CHECK(count_stage(GW_OTA_STAGE_WRITE) == 0);
    /* No server at all: nothing erased. */
    prepare(GW_OTA_SLOT_A, len);
    connect_fail_at = 1;
    rc = install();
    CHECK(rc != GW_OTA_OK && connects == 1 && op_count == 0);
    /* The boot module cannot record the install: no switch. */
    prepare(GW_OTA_SLOT_A, len);
    prepare_result = -1;
    expect_failure(install(), GW_OTA_ERR_PREPARE, GW_OTA_STAGE_FAILED, len);
    CHECK(prepares == 1 && op_at_switch == 0 && !km0_valid(target_slot));
}

static unsigned total_ops(uint32_t running, uint32_t len)
{
    prepare(running, len);
    CHECK(install() == GW_OTA_OK);
    return op_count;
}

/* Fail (power-cut) every single flash operation in turn. Before the switch
 * the old image must stay the boot choice with an intact running slot; the
 * switch itself must never leave a hanging or empty boot. */
static void every_cut(uint32_t running)
{
    const uint32_t len = 0x20000u;
    unsigned total = total_ops(running, len), k;
    unsigned saw_write = 0, saw_erase = 0, saw_read = 0, saw_switch = 0;

    for (k = 1; k <= total; ++k) {
        enum op_kind kind;
        int rc;

        prepare(running, len);
        fail_op = k;
        fail_kind_mask = 7u;
        rc = install();
        CHECK(rc != GW_OTA_OK);
        kind = ops[k - 1].kind;
        if (op_at_switch && k > op_at_switch) {
            /* Switch: first the new signature, then the old one is cleared. */
            ++saw_switch;
            CHECK(rc == GW_OTA_ERR_SWITCH);
            CHECK(boot_choice() == BOOT_OTA1 || boot_choice() == BOOT_OTA2);
            if (k == op_at_switch + 1u)                 /* new signature not written */
                CHECK(boot_choice() == slot_boot(running));
            continue;
        }
        saw_write += kind == OP_WRITE;
        saw_erase += kind == OP_ERASE;
        saw_read += kind == OP_READ;
        CHECK(rc == (kind == OP_ERASE ? GW_OTA_ERR_ERASE :
                     kind == OP_WRITE ? GW_OTA_ERR_WRITE : rc));
        expect_failure(rc, rc, stages[report_count - 1], len);
        CHECK(!km0_valid(target_slot));
    }
    /* Switch into OTA1: write + verify the signature, clear + verify OTA2's
     * word 0. Into OTA2: only the signature (OTA1 stays the fallback). */
    CHECK(saw_erase == len / GW_OTA_SECTOR && saw_write > 0 && saw_read > 0 &&
          saw_switch == (running == GW_OTA_SLOT_B ? 4u : 2u));
}

static void http_request(void)
{
    char out[128];
    uint8_t b[4] = { 192, 0, 2, 167 };
    uint32_t host;

    memcpy(&host, b, 4);
    CHECK(gw_ota_format_get(out, sizeof(out), "OTA_All.bin", host, 8000) ==
          (int)strlen("GET /OTA_All.bin HTTP/1.0\r\nHost: 192.0.2.167:8000\r\n"
                      "Connection: close\r\n\r\n"));
    CHECK(strcmp(out, "GET /OTA_All.bin HTTP/1.0\r\nHost: 192.0.2.167:8000\r\n"
                      "Connection: close\r\n\r\n") == 0);
    CHECK(gw_ota_format_get(out, 60, "OTA_All.bin", host, 8000) == -1);
    CHECK(gw_ota_format_get(out, sizeof(out), "a b", host, 8000) == -1);
    CHECK(gw_ota_format_get(out, sizeof(out), "", host, 8000) == -1);
    CHECK(gw_ota_format_get(out, sizeof(out), "x", host, 0) == -1);
    b[0] = 127;
    memcpy(&host, b, 4);
    CHECK(gw_ota_format_get(out, sizeof(out), "x", host, 80) == -1);
}

static void status_text(void)
{
    struct gw_ota_status s;
    char out[320];
    int n;

    memset(&s, 0, sizeof(s));
    CHECK(gw_ota_format_status(out, sizeof(out), &s) > 0);
    CHECK(strcmp(out, "state=idle error=0 reason=none image_kib=0 erased_kib=0 written_kib=0 attempts=0"
                      " erase_ms=0 write_ms=0 read_ms=0 recv_ms=0 total_ms=0 pool_min=none"
                      " rx_nopbuf=0\n") == 0);
    gw_ota_status_update(&s, GW_OTA_STAGE_START, 8000);
    gw_ota_status_update(&s, GW_OTA_STAGE_HEADER_OK, 676);
    gw_ota_status_update(&s, GW_OTA_STAGE_ERASE, 128);
    gw_ota_status_update(&s, GW_OTA_STAGE_WRITE, 120);
    s.erase_ms = 9100;
    s.write_ms = 4200;
    s.read_ms = 800;
    s.recv_ms = 11000;
    s.total_ms = 27500;
    s.pool_min = 9;
    s.pool_size = 20;
    s.rx_nopbuf = 3;
    CHECK(gw_ota_format_status(out, sizeof(out), &s) > 0);
    CHECK(strcmp(out, "state=write error=0 reason=none image_kib=676 erased_kib=128 written_kib=120 attempts=1"
                      " erase_ms=9100 write_ms=4200 read_ms=800 recv_ms=11000 total_ms=27500"
                      " pool_min=9/20 rx_nopbuf=3\n") == 0);
    gw_ota_status_update(&s, GW_OTA_STAGE_FAILED, 22);
    CHECK(gw_ota_format_status(out, sizeof(out), &s) > 0);
    {
        static const char head[] = "state=failed error=-22 reason=receive image_kib=676 erased_kib=128 "
                                   "written_kib=120 attempts=1 erase_ms=9100 ";

        CHECK(strncmp(out, head, sizeof(head) - 1) == 0);
    }
    /* The worst case fits the glue's 512-byte /ota/status body with room for
     * the version and boot lines. */
    s.stage = GW_OTA_STAGE_VERIFY_FAILED;
    s.error = GW_OTA_ERR_PREPARE;
    s.image_kib = s.erased_kib = s.written_kib = s.attempts = 0xFFFFFFFFu;
    s.erase_ms = s.write_ms = s.read_ms = s.recv_ms = s.total_ms = s.rx_nopbuf = 0xFFFFFFFFu;
    s.pool_min = s.pool_size = 0xFFFFu;
    n = gw_ota_format_status(out, sizeof(out), &s);
    CHECK(n > 0 && n <= 280);
    /* A new attempt clears every per-update field. */
    gw_ota_status_update(&s, GW_OTA_STAGE_START, 8000);
    CHECK(s.error == 0 && s.image_kib == 0 && s.erased_kib == 0 && s.written_kib == 0 && s.attempts == 0);
    CHECK(s.erase_ms == 0 && s.write_ms == 0 && s.read_ms == 0 && s.recv_ms == 0 && s.total_ms == 0);
    CHECK(s.pool_min == 0 && s.pool_size == 0 && s.rx_nopbuf == 0);
    s.attempts = 1;
    gw_ota_status_update(&s, GW_OTA_STAGE_START, 8000);
    CHECK(s.attempts == 2);
    gw_ota_status_update(&s, GW_OTA_STAGE_COUNT, 1);
    CHECK(s.stage == GW_OTA_STAGE_START);
    CHECK(gw_ota_format_status(out, 20, &s) == -1);
    CHECK(strcmp(gw_ota_stage_name(GW_OTA_STAGE_VERIFY_FAILED), "verify_failed") == 0);
    CHECK(strcmp(gw_ota_stage_name(GW_OTA_STAGE_REBOOT), "reboot") == 0);
    CHECK(strcmp(gw_ota_stage_name(GW_OTA_STAGE_COUNT), "unknown") == 0);
    {
        int32_t code;

        CHECK(strcmp(gw_ota_error_name(GW_OTA_ERR_TRUNCATED), "truncated") == 0);
        CHECK(strcmp(gw_ota_error_name(GW_OTA_ERR_BOARD), "wrong_board") == 0);
        CHECK(strcmp(gw_ota_error_name(GW_OTA_ERR_CHECKSUM), "checksum") == 0);
        CHECK(strcmp(gw_ota_error_name(GW_OTA_ERR_CHANGED), "file_changed") == 0);
        CHECK(strcmp(gw_ota_error_name(1), "unknown") == 0);
        CHECK(strcmp(gw_ota_error_name(-13), "unknown") == 0);
        /* Every code has its own name. */
        for (code = GW_OTA_ERR_PREPARE; code <= GW_OTA_ERR_SHORT; ++code) {
            int32_t other;

            if (code < GW_OTA_ERR_READ && code > GW_OTA_ERR_HTTP)
                continue;
            CHECK(strcmp(gw_ota_error_name(code), "unknown") != 0);
            for (other = code + 1; other <= GW_OTA_ERR_SHORT; ++other)
                if (!(other < GW_OTA_ERR_READ && other > GW_OTA_ERR_HTTP))
                    CHECK(strcmp(gw_ota_error_name(code), gw_ota_error_name(other)) != 0);
        }
    }
}

int main(void)
{
    build_image(old_img, OLD_LEN, 0x10, 1);
    successes();
    header_rejects();
    http_rejects();
    head_parser();
    body_failures();
    every_cut(GW_OTA_SLOT_A);
    every_cut(GW_OTA_SLOT_B);
    http_request();
    status_text();
    printf("ota_writer: 9 groups, %u checks\n", checks);
    return 0;
}
