/*
 * Host tests for boot confirmation and rollback (gw_prov_boot.c) against a
 * fake NOR flash (erase -> FF, program -> AND) and a model of the KM0
 * bootloader (lib_bootloader_lp.a BOOT_FLASH_Image1: OTA2 if its KM0 and KM4
 * image2 headers carry "81958711", else OTA1, else no boot; a valid KM0
 * header followed by an invalid KM4 header hangs the loader).
 *
 * Power cuts: every erase and program of a rollback is cut in turn, either
 * before it changes anything or half-way (half the bytes programmed, half
 * the sector erased); after each cut the chip must still boot something,
 * and the next boots must finish the rollback.
 */
#include "gw_prov_boot.h"
#include "gw_prov_config.h"
#include "gw_prov_ota.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static unsigned checks;
#define CHECK(x) do { assert(x); ++checks; } while (0)

#define FLASH_LEN 0x200000u
#define LEN_A 0x20000u
#define LEN_B 0x22000u

/* ------------------------------------------------------------ fake flash */

static uint8_t flash[FLASH_LEN];
static unsigned mutations;    /* erase + write calls */
static unsigned cut_at;       /* power cut on this mutation (1-based), 0 = none */
static int cut_half;          /* 1: the cut operation is half done */
static int powered = 1;       /* 0 after a cut: every later op fails */
static unsigned read_fail_at, reads;
static uint32_t lo_ok[4], hi_ok[4];
static unsigned ranges;

static void allow(uint32_t lo, uint32_t hi)
{
    lo_ok[ranges] = lo;
    hi_ok[ranges++] = hi;
}

static void check_range(uint32_t addr, uint32_t len)
{
    unsigned i;

    for (i = 0; i < ranges; ++i) {
        if (addr >= lo_ok[i] && addr + len <= hi_ok[i])
            return;
    }
    fprintf(stderr, "write outside the allowed ranges: %#x+%#x\n", (unsigned)addr, (unsigned)len);
    assert(0);
}

static int cut_now(void)
{
    if (!powered)
        return 1;
    ++mutations;
    if (cut_at && mutations == cut_at) {
        powered = 0;
        return 1;
    }
    return 0;
}

static int f_erase(void *ctx, uint32_t sector)
{
    (void)ctx;
    assert(sector % GW_OTA_SECTOR == 0 && sector < FLASH_LEN);
    check_range(sector, GW_OTA_SECTOR);
    if (cut_now()) {
        if (cut_half && powered == 0)
            memset(flash + sector, 0xFF, GW_OTA_SECTOR / 2u);
        return -1;
    }
    memset(flash + sector, 0xFF, GW_OTA_SECTOR);
    return 0;
}

static int f_write(void *ctx, uint32_t addr, const uint8_t *data, uint32_t len)
{
    uint32_t i, n = len;

    (void)ctx;
    assert(len && addr < FLASH_LEN && len <= FLASH_LEN - addr && len <= 4096u);
    check_range(addr, len);
    if (cut_now()) {
        if (!(cut_half && powered == 0))
            return -1;
        n = len / 2u;
        for (i = 0; i < n; ++i)
            flash[addr + i] &= data[i];
        return -1;
    }
    for (i = 0; i < n; ++i)
        flash[addr + i] &= data[i];
    return 0;
}

static int f_read(void *ctx, uint32_t addr, uint8_t *out, uint32_t len)
{
    (void)ctx;
    assert(len && addr < FLASH_LEN && len <= FLASH_LEN - addr);
    if (!powered)
        return -1;
    if (read_fail_at && ++reads == read_fail_at)
        return -1;
    memcpy(out, flash + addr, len);
    return 0;
}

static const struct gw_boot_flash fl = { NULL, f_read, f_erase, f_write };

/* Writes allowed while `running` runs: the other slot's window, the running
 * slot's reserved sectors and its signature word. */
static void allow_running(uint32_t running)
{
    uint32_t other = gw_boot_other(running);

    ranges = 0;
    allow(other, other == GW_OTA_SLOT_A ? GW_OTA_SLOT_A_END : GW_OTA_SLOT_B_END);
    allow(gw_boot_backup_sector(running), gw_boot_backup_sector(running) + GW_OTA_RESERVED_LEN);
    allow(running, running + 4u);
}

static void power_on(void)
{
    powered = 1;
    cut_at = 0;
    cut_half = 0;
    mutations = 0;
    read_fail_at = 0;
    reads = 0;
}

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
    uint32_t i;

    memcpy(img + at, "81958711", 8);
    put32(img + at + 8, size);
    put32(img + at + 12, address);
    memset(img + at + 16, 0xFF, 16);
    for (i = 0; i < size; ++i)
        img[at + 32 + i] = (uint8_t)(fill + i * 13u);
    return at + 32 + size;
}

/* Same layout as test_ota_writer.c: gw_ota_check_image() accepts it. */
static void build_image(uint8_t *img, uint32_t len, uint8_t fill)
{
    const uint32_t km4 = 0x4000u;
    uint32_t p, xip = len - km4 - 3u * 32u - 0x400u - 0x3000u - 16u;

    memset(img, 0xFF, len);
    p = segment(img, 0, 0x0C000020u, 0x3000u, fill);
    p = segment(img, p, 0x00084000u, 0x200u, (uint8_t)(fill + 1));
    assert(((p + 0xFFFu) & ~0xFFFu) == km4);
    p = segment(img, km4, 0x0E000020u, xip, (uint8_t)(fill + 2));
    memcpy(img + km4 + 32 + 77, GW_BOARD_ID, sizeof(GW_BOARD_ID) - 1);
    p = segment(img, p, 0x10005000u, 0x400u, (uint8_t)(fill + 3));
    p = segment(img, p, 0x02000020u, 0x3000u, (uint8_t)(fill + 4));
    assert(((p + 0xFFFu) & ~0xFFFu) == len);
}

static uint8_t img_a[LEN_A], img_b[LEN_B], img_c[LEN_A];
static uint8_t work[GW_BOOT_WORK_BUFFER];

/* ------------------------------------------------------------ bootloader */

enum boot { BOOT_NONE, BOOT_OTA1, BOOT_OTA2, BOOT_HANG };

static int slot_ok(uint32_t slot, int *hang)
{
    uint32_t ls;

    *hang = 0;
    if (memcmp(flash + slot, "81958711", 8) != 0)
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

static uint32_t booted_slot(void)
{
    enum boot b = boot_choice();

    CHECK(b == BOOT_OTA1 || b == BOOT_OTA2);
    return b == BOOT_OTA1 ? GW_OTA_SLOT_A : GW_OTA_SLOT_B;
}

/* Boots whatever the loader picks and runs the boot decision there. */
static uint32_t boot(struct gw_boot_info *info)
{
    uint32_t slot = booted_slot();

    allow_running(slot);
    gw_boot_start(&fl, slot, work, sizeof(work), info);
    CHECK(info->running == slot && info->state != GW_BOOT_STARTING);
    return slot;
}

/* ------------------------------------------------------------ scenarios */

/* Fresh chip: `first` image in slot A (signed), slot B erased header, both
 * reserved areas holding stale bytes. */
static void blank(void)
{
    uint32_t i;

    for (i = 0; i < FLASH_LEN; ++i)
        flash[i] = (uint8_t)(i * 31u + 7u);
    memset(flash + GW_OTA_SLOT_B, 0xFF, GW_OTA_SECTOR);
    memcpy(flash + GW_OTA_SLOT_A, img_a, LEN_A);
    power_on();
}

/* What gw_prov_ota_writer.c does once the image passed every check. */
static void install(uint32_t running, const uint8_t *img, uint32_t len, uint32_t flags,
                    int clear_old)
{
    uint32_t target = gw_boot_other(running);

    allow_running(running);
    memset(flash + target, 0xFF, len);
    memcpy(flash + target + 8, img + 8, len - 8);
    CHECK(gw_boot_prepare_install(&fl, running, target, len, flags, work, sizeof(work)) ==
          GW_BOOT_OK);
    memcpy(flash + target, img, 8);
    if (clear_old)
        memset(flash + running, 0, 4);
}

/* ota2's writer: no record, both directions clear the old signature. */
static void install_legacy(uint32_t running, const uint8_t *img, uint32_t len)
{
    uint32_t target = gw_boot_other(running);

    memset(flash + target, 0xFF, len);
    memcpy(flash + target, img, len);
    memset(flash + running, 0, 4);
}

static int slot_holds(uint32_t slot, const uint8_t *img, uint32_t len)
{
    return memcmp(flash + slot, img, len) == 0;
}

/* Boots and expects slot, state and (boots >= 0) the trial count. */
#define decide(info, slot, state, boots) decide_at(__LINE__, info, slot, state, boots)
static void decide_at(int line, struct gw_boot_info *info, uint32_t slot, int state, int boots)
{
    uint32_t got = boot(info);

    if (got != slot || info->state != state || (boots >= 0 && info->boots != boots))
        fprintf(stderr, "test_boot.c:%d: slot %#x state %s boots %d error %d\n", line,
                (unsigned)got, gw_boot_state_name(info->state), info->boots, (int)info->error);
    CHECK(got == slot);
    CHECK(info->state == state);
    if (boots >= 0)
        CHECK(info->boots == boots);
}

/* A -> B update that never confirms rolls back to A after MAX_TRIES boots. */
static void rollback_case(uint32_t first, const uint8_t *old_img, uint32_t old_len,
                          const uint8_t *new_img, uint32_t new_len, int legacy_old)
{
    struct gw_boot_info info;
    uint32_t second = gw_boot_other(first);
    unsigned i;

    blank();
    if (first == GW_OTA_SLOT_B) {
        /* Get old_img into B through an install from A first. */
        memcpy(flash + GW_OTA_SLOT_A, img_c, LEN_A);
        install(GW_OTA_SLOT_A, old_img, old_len, 0, 0);
        decide(&info, GW_OTA_SLOT_B, GW_BOOT_PENDING, 1);
        CHECK(gw_boot_confirm(&fl, GW_OTA_SLOT_B) == GW_BOOT_OK);
    } else {
        memcpy(flash + GW_OTA_SLOT_A, old_img, old_len);
    }
    decide(&info, first, first == GW_OTA_SLOT_A ? GW_BOOT_UNMANAGED : GW_BOOT_CONFIRMED, -1);
    if (legacy_old)
        install_legacy(first, new_img, new_len);
    else
        install(first, new_img, new_len, 0, second == GW_OTA_SLOT_A);
    for (i = 1; i <= GW_BOOT_MAX_TRIES; ++i) {
        decide(&info, second, GW_BOOT_PENDING, (int)i);
        CHECK(info.prev == first && info.legacy == (legacy_old && i == 1));
        CHECK(!gw_boot_is_final(info.state));
    }
    decide(&info, second, GW_BOOT_ROLLBACK, GW_BOOT_MAX_TRIES);
    /* The old image is back, byte for byte, and it is what boots. */
    CHECK(booted_slot() == first);
    CHECK(slot_holds(first, old_img, old_len));
    decide(&info, first, first == GW_OTA_SLOT_A ? GW_BOOT_UNMANAGED : GW_BOOT_CONFIRMED, -1);
    CHECK(info.rolled_back == 1);
    /* It stays there. */
    decide(&info, first, info.state, -1);
}

static void rollbacks(void)
{
    /* Both directions, with the ota3 switch and with ota2's legacy one. */
    rollback_case(GW_OTA_SLOT_A, img_a, LEN_A, img_b, LEN_B, 0);
    rollback_case(GW_OTA_SLOT_A, img_a, LEN_A, img_b, LEN_B, 1);
    rollback_case(GW_OTA_SLOT_B, img_b, LEN_B, img_a, LEN_A, 0);
    rollback_case(GW_OTA_SLOT_B, img_b, LEN_B, img_a, LEN_A, 1);
}

static void confirmed_never_rolls_back(void)
{
    struct gw_boot_info info;
    unsigned i;

    blank();
    install(GW_OTA_SLOT_A, img_b, LEN_B, 0, 0);
    decide(&info, GW_OTA_SLOT_B, GW_BOOT_PENDING, 1);
    CHECK(gw_boot_confirm(&fl, GW_OTA_SLOT_B) == GW_BOOT_OK);
    CHECK(gw_boot_confirm(&fl, GW_OTA_SLOT_B) == GW_BOOT_OK); /* idempotent */
    for (i = 0; i < 2u * GW_BOOT_COUNTER_WORDS; ++i) {
        decide(&info, GW_OTA_SLOT_B, GW_BOOT_CONFIRMED, 1);
        CHECK(gw_boot_is_final(info.state));
    }
    /* B -> A, confirmed on the second trial boot; then rebooted forever. */
    install(GW_OTA_SLOT_B, img_c, LEN_A, 0, 1);
    decide(&info, GW_OTA_SLOT_A, GW_BOOT_PENDING, 1);
    decide(&info, GW_OTA_SLOT_A, GW_BOOT_PENDING, 2);
    CHECK(gw_boot_confirm(&fl, GW_OTA_SLOT_A) == GW_BOOT_OK);
    for (i = 0; i < 2u * GW_BOOT_COUNTER_WORDS; ++i)
        decide(&info, GW_OTA_SLOT_A, GW_BOOT_CONFIRMED, 2);
    CHECK(slot_holds(GW_OTA_SLOT_A, img_c, LEN_A));
}

/* Every erase/program of the rollback cut, before and half-way. */
static void cut_case(uint32_t first, int legacy_old, unsigned cut, int half, int *finished)
{
    struct gw_boot_info info;
    const uint8_t *old_img = first == GW_OTA_SLOT_A ? img_a : img_b;
    uint32_t old_len = first == GW_OTA_SLOT_A ? LEN_A : LEN_B;
    uint32_t second = gw_boot_other(first);
    unsigned i, guard;

    /* The rollback_case() situation up to the exhausted trial count. */
    blank();
    if (first == GW_OTA_SLOT_B) {
        memcpy(flash + GW_OTA_SLOT_A, img_c, LEN_A);
        install(GW_OTA_SLOT_A, old_img, old_len, 0, 0);
        decide(&info, GW_OTA_SLOT_B, GW_BOOT_PENDING, 1);
        CHECK(gw_boot_confirm(&fl, GW_OTA_SLOT_B) == GW_BOOT_OK);
    } else {
        memcpy(flash + GW_OTA_SLOT_A, old_img, old_len);
    }
    if (legacy_old)
        install_legacy(first, first == GW_OTA_SLOT_A ? img_b : img_a,
                       first == GW_OTA_SLOT_A ? LEN_B : LEN_A);
    else
        install(first, first == GW_OTA_SLOT_A ? img_b : img_a,
                first == GW_OTA_SLOT_A ? LEN_B : LEN_A, 0, second == GW_OTA_SLOT_A);
    for (i = 1; i <= GW_BOOT_MAX_TRIES; ++i)
        decide(&info, second, GW_BOOT_PENDING, (int)i);
    power_on();
    cut_at = cut;
    cut_half = half;
    CHECK(boot(&info) == second);
    if (powered) {
        /* Fewer mutations than the cut index: the rollback ran to its end. */
        CHECK(info.state == GW_BOOT_ROLLBACK);
        *finished = 1;
    }
    power_on();
    /* Power back: the chip always boots, and within a few boots the old
     * image runs, intact. */
    CHECK(boot_choice() == BOOT_OTA1 || boot_choice() == BOOT_OTA2);
    for (guard = 0; guard < 4u && booted_slot() == second; ++guard) {
        CHECK(boot(&info) == second);
        CHECK(info.state == GW_BOOT_ROLLBACK);
    }
    CHECK(booted_slot() == first);
    CHECK(slot_holds(first, old_img, old_len));
    CHECK(boot(&info) == first && gw_boot_is_final(info.state));
}

static void power_cuts(void)
{
    static const uint32_t firsts[2] = { GW_OTA_SLOT_A, GW_OTA_SLOT_B };
    unsigned f, legacy, half, cut, cuts = 0;

    for (f = 0; f < 2; ++f) {
        for (legacy = 0; legacy < 2; ++legacy) {
            for (half = 0; half < 2; ++half) {
                int finished = 0;

                for (cut = 1; !finished && cut < 40; ++cut, ++cuts)
                    cut_case(firsts[f], (int)legacy, cut, (int)half, &finished);
                CHECK(finished);
            }
        }
    }
    printf("boot: %u rollback power cuts\n", cuts);
}


/* tyzb1-v1.0 rollback interruption test: an image installed with
 * /ota?rollback_test=1&cut=K resets right after rollback step K, once; the
 * next boots finish the rollback from there. Both directions, K = 1..5. */
static void rollback_cut_case(uint32_t first, unsigned k)
{
    struct gw_boot_info info;
    const uint8_t *old_img = first == GW_OTA_SLOT_A ? img_a : img_b;
    const uint8_t *new_img = first == GW_OTA_SLOT_A ? img_b : img_a;
    uint32_t old_len = first == GW_OTA_SLOT_A ? LEN_A : LEN_B;
    uint32_t new_len = first == GW_OTA_SLOT_A ? LEN_B : LEN_A;
    uint32_t second = gw_boot_other(first);
    unsigned i, guard, hits = 0;
    char text[160];

    blank();
    if (first == GW_OTA_SLOT_B) {
        memcpy(flash + GW_OTA_SLOT_A, img_c, LEN_A);
        install(GW_OTA_SLOT_A, old_img, old_len, 0, 0);
        decide(&info, GW_OTA_SLOT_B, GW_BOOT_PENDING, 1);
        CHECK(gw_boot_confirm(&fl, GW_OTA_SLOT_B) == GW_BOOT_OK);
    } else {
        memcpy(flash + GW_OTA_SLOT_A, old_img, old_len);
    }
    install(first, new_img, new_len, gw_boot_install_flags(1, k), second == GW_OTA_SLOT_A);
    for (i = 1; i <= GW_BOOT_MAX_TRIES; ++i) {
        decide(&info, second, GW_BOOT_PENDING, (int)i);
        CHECK(info.test == 1 && info.cut == k && info.cut_done == 0 && info.cut_hit == 0);
    }
    CHECK(gw_boot_format(text, sizeof(text), &info) > 0);
    CHECK(strstr(text, " error=0 cut=") && text[strlen(text) - 13] == (char)('0' + k));
    CHECK(strcmp(text + strlen(text) - 12, " cut_done=0\n") == 0);
    /* The rolling-back boot stops right after step k. */
    power_on();
    CHECK(boot(&info) == second);
    CHECK(info.state == GW_BOOT_ROLLBACK && info.cut_hit == k && info.cut_done == 1);
    ++hits;
    /* What step k left behind. */
    CHECK(boot_choice() == BOOT_OTA1 || boot_choice() == BOOT_OTA2);
    if (k <= 2u)
        CHECK(booted_slot() == second);     /* nothing of P or C changed */
    if (k == 5u)
        CHECK(booted_slot() == first);      /* C cleared: P boots */
    if (k <= 4u && second == GW_OTA_SLOT_B)
        CHECK(booted_slot() == second);     /* the loader prefers a signed OTA2 */
    /* The next boots finish the rollback; the cut never repeats. */
    for (guard = 0; guard < 4u && booted_slot() == second; ++guard) {
        power_on();
        CHECK(boot(&info) == second);
        CHECK(info.state == GW_BOOT_ROLLBACK && info.cut_hit == 0 && info.cut_done == 1);
        CHECK(info.cut == k);
        hits += info.cut_hit != 0;
    }
    CHECK(guard <= 1u);
    CHECK(hits == 1u);
    CHECK(booted_slot() == first);
    CHECK(slot_holds(first, old_img, old_len));
    CHECK(boot(&info) == first && gw_boot_is_final(info.state) && info.rolled_back == 1);
    CHECK(info.cut == 0 && info.cut_hit == 0);
    decide(&info, first, info.state, -1);
}

static void rollback_cuts(void)
{
    struct gw_boot_info info;
    unsigned k;
    char text[160];

    CHECK(GW_BOOT_ROLLBACK_STEPS == 5u && GW_BOOT_ROLLBACK_STEPS == GW_OTA_CUT_STEPS);
    CHECK(gw_boot_install_flags(0, 0) == 0);
    CHECK(gw_boot_install_flags(1, 0) == GW_BOOT_FLAG_TEST);
    CHECK(gw_boot_install_flags(1, 3) == (GW_BOOT_FLAG_TEST | (3u << GW_BOOT_FLAG_CUT_SHIFT)));
    for (k = 1; k <= GW_BOOT_ROLLBACK_STEPS; ++k) {
        rollback_cut_case(GW_OTA_SLOT_A, k);
        rollback_cut_case(GW_OTA_SLOT_B, k);
    }
    /* prepare refuses a cut without the test flag, a step above 5 and
     * unknown flag bits; nothing is recorded then. */
    blank();
    allow_running(GW_OTA_SLOT_A);
    CHECK(gw_boot_prepare_install(&fl, GW_OTA_SLOT_A, GW_OTA_SLOT_B, LEN_B,
                                  gw_boot_install_flags(0, 2), work, sizeof(work)) ==
          GW_BOOT_ERR_ARGS);
    CHECK(gw_boot_prepare_install(&fl, GW_OTA_SLOT_A, GW_OTA_SLOT_B, LEN_B,
                                  gw_boot_install_flags(1, 6), work, sizeof(work)) ==
          GW_BOOT_ERR_ARGS);
    CHECK(gw_boot_prepare_install(&fl, GW_OTA_SLOT_A, GW_OTA_SLOT_B, LEN_B,
                                  gw_boot_install_flags(1, 15), work, sizeof(work)) ==
          GW_BOOT_ERR_ARGS);
    CHECK(gw_boot_prepare_install(&fl, GW_OTA_SLOT_A, GW_OTA_SLOT_B, LEN_B,
                                  GW_BOOT_FLAG_TEST | 2u, work, sizeof(work)) == GW_BOOT_ERR_ARGS);
    CHECK(gw_boot_prepare_install(&fl, GW_OTA_SLOT_A, GW_OTA_SLOT_B, LEN_B,
                                  GW_BOOT_FLAG_TEST | 0x10000u, work, sizeof(work)) ==
          GW_BOOT_ERR_ARGS);
    CHECK(mutations == 0);
    /* A test image without a cut rolls back in one go, no cut fields. */
    blank();
    install(GW_OTA_SLOT_A, img_b, LEN_B, gw_boot_install_flags(1, 0), 0);
    for (k = 1; k <= GW_BOOT_MAX_TRIES; ++k)
        decide(&info, GW_OTA_SLOT_B, GW_BOOT_PENDING, (int)k);
    CHECK(info.cut == 0 && info.cut_done == 0);
    CHECK(gw_boot_format(text, sizeof(text), &info) > 0 && !strstr(text, "cut"));
    decide(&info, GW_OTA_SLOT_B, GW_BOOT_ROLLBACK, GW_BOOT_MAX_TRIES);
    CHECK(info.cut_hit == 0);
    CHECK(booted_slot() == GW_OTA_SLOT_A);
    /* A cut armed and done reads cut_done=1. */
    memset(&info, 0, sizeof(info));
    info.cut = 4;
    info.cut_done = 1;
    CHECK(gw_boot_format(text, sizeof(text), &info) > 0);
    CHECK(strstr(text, " error=0 cut=4 cut_done=1\n") != NULL);
    /* A real power cut during the armed rollback (before the CUT_DONE mark
     * or after it): the chip boots, the old image comes back. */
    for (k = 1; k <= 3u; ++k) {
        unsigned i;

        blank();
        install(GW_OTA_SLOT_A, img_b, LEN_B, gw_boot_install_flags(1, 5), 0);
        for (i = 1; i <= GW_BOOT_MAX_TRIES; ++i)
            decide(&info, GW_OTA_SLOT_B, GW_BOOT_PENDING, (int)i);
        power_on();
        cut_at = k;
        CHECK(boot(&info) == GW_OTA_SLOT_B);
        power_on();
        for (i = 0; i < 4u && booted_slot() == GW_OTA_SLOT_B; ++i)
            CHECK(boot(&info) == GW_OTA_SLOT_B && info.state == GW_BOOT_ROLLBACK);
        CHECK(booted_slot() == GW_OTA_SLOT_A && slot_holds(GW_OTA_SLOT_A, img_a, LEN_A));
    }
    printf("boot: rollback test cuts K=1..%u in both directions\n", GW_BOOT_ROLLBACK_STEPS);
}

/* Rollback impossible: nothing changes in P, C keeps running, no loop. */
static void no_fallback_case(uint32_t corrupt_at, int expected_error)
{
    struct gw_boot_info info;
    unsigned i;

    blank();
    install(GW_OTA_SLOT_A, img_b, LEN_B, 0, 0);
    decide(&info, GW_OTA_SLOT_B, GW_BOOT_PENDING, 1);
    CHECK(gw_boot_confirm(&fl, GW_OTA_SLOT_B) == GW_BOOT_OK);
    install(GW_OTA_SLOT_B, img_c, LEN_A, 0, 1);
    for (i = 1; i <= GW_BOOT_MAX_TRIES; ++i)
        decide(&info, GW_OTA_SLOT_A, GW_BOOT_PENDING, (int)i);
    flash[corrupt_at] ^= 0x01u;
    {
        static uint8_t snapshot[FLASH_LEN];

        memcpy(snapshot, flash, FLASH_LEN);
        decide(&info, GW_OTA_SLOT_A, GW_BOOT_NO_FALLBACK, GW_BOOT_MAX_TRIES);
        CHECK(info.error == expected_error);
        /* Only the no-fallback marker (and the informational one) changed. */
        snapshot[gw_boot_state_sector(GW_OTA_SLOT_A) + GW_BOOT_MARK_NO_FALLBACK] = 0;
        snapshot[gw_boot_state_sector(GW_OTA_SLOT_A) + GW_BOOT_MARK_NO_FALLBACK + 1] = 0;
        snapshot[gw_boot_state_sector(GW_OTA_SLOT_A) + GW_BOOT_MARK_NO_FALLBACK + 2] = 0;
        snapshot[gw_boot_state_sector(GW_OTA_SLOT_A) + GW_BOOT_MARK_NO_FALLBACK + 3] = 0;
        CHECK(memcmp(snapshot, flash, FLASH_LEN) == 0);
    }
    for (i = 0; i < 4; ++i) {
        decide(&info, GW_OTA_SLOT_A, GW_BOOT_NO_FALLBACK, -1);
        CHECK(gw_boot_is_final(info.state));
    }
}

static void no_fallbacks(void)
{
    /* A byte of the previous image (B) changed after the install. */
    no_fallback_case(GW_OTA_SLOT_B + 0x5000u, GW_BOOT_ERR_CRC);
    /* The previous image's first sector backup damaged. */
    no_fallback_case(gw_boot_backup_sector(GW_OTA_SLOT_B) + 100u, GW_BOOT_ERR_BACKUP);
    /* The previous image's KM4 header damaged (would hang the loader). */
    no_fallback_case(GW_OTA_SLOT_B + 0x4000u, GW_BOOT_ERR_IMAGE);
}

static void records(void)
{
    struct gw_boot_record r, back;
    uint8_t raw[GW_BOOT_HEADER_LEN];
    unsigned i;

    memset(&r, 0, sizeof(r));
    r.slot = GW_OTA_SLOT_B;
    r.image_len = 0xA8000u;
    r.image_crc = 0x04189AB4u;
    r.prev_slot = GW_OTA_SLOT_A;
    r.prev_len = 0xA8000u;
    r.prev_crc = 0x123u;
    r.backup_crc = 0xDEADBEEFu;
    r.flags = GW_BOOT_FLAG_TEST;
    gw_boot_encode(&r, raw);
    CHECK(memcmp(raw, "JZBS", 4) == 0 && get32(raw + 4) == GW_BOOT_VERSION);
    CHECK(gw_boot_decode(raw, &back) == 0 && memcmp(&r, &back, sizeof(r)) == 0);
    for (i = 0; i < GW_BOOT_HEADER_LEN; ++i) {
        raw[i] ^= 0x10u;
        CHECK(gw_boot_decode(raw, &back) != 0);
        raw[i] ^= 0x10u;
    }
    r.prev_slot = GW_OTA_SLOT_B; /* previous = itself */
    gw_boot_encode(&r, raw);
    CHECK(gw_boot_decode(raw, &back) != 0);
    r.prev_slot = 0xFFFFFFFFu;
    gw_boot_encode(&r, raw);
    CHECK(gw_boot_decode(raw, &back) == 0);
    r.image_len = 0xA8001u;
    gw_boot_encode(&r, raw);
    CHECK(gw_boot_decode(raw, &back) != 0);
    r.image_len = GW_OTA_MAX_IMAGE_LEN + GW_OTA_SECTOR;
    gw_boot_encode(&r, raw);
    CHECK(gw_boot_decode(raw, &back) != 0);
    r.image_len = 0xA8000u;
    r.slot = 0x007000u;
    gw_boot_encode(&r, raw);
    CHECK(gw_boot_decode(raw, &back) != 0);
    /* Reserved sectors: right below the slot ends, above every image. */
    CHECK(gw_boot_backup_sector(GW_OTA_SLOT_A) == 0x0FA000u);
    CHECK(gw_boot_state_sector(GW_OTA_SLOT_A) == 0x0FB000u);
    CHECK(gw_boot_backup_sector(GW_OTA_SLOT_B) == 0x1FA000u);
    CHECK(gw_boot_state_sector(GW_OTA_SLOT_B) == 0x1FB000u);
    CHECK(GW_OTA_SLOT_A + GW_OTA_MAX_IMAGE_LEN == 0x0FA000u);
    CHECK(GW_OTA_SLOT_B + GW_OTA_MAX_IMAGE_LEN == 0x1FA000u);
    /* tyzb1-v1.0 ends at 0x0AE000 in OTA1 (0x1AE000 in OTA2). */
    CHECK(0x0AE000u <= gw_boot_backup_sector(GW_OTA_SLOT_A));
    CHECK(0x1AE000u <= gw_boot_backup_sector(GW_OTA_SLOT_B));
    CHECK(gw_boot_crc32(0, (const uint8_t *)"123456789", 9) == 0xCBF43926u);
}

static void unmanaged_and_legacy(void)
{
    struct gw_boot_info info;
    static uint8_t snapshot[FLASH_LEN];

    /* UART flash: no record, other slot header erased -> unmanaged, no write. */
    blank();
    memcpy(snapshot, flash, FLASH_LEN);
    decide(&info, GW_OTA_SLOT_A, GW_BOOT_UNMANAGED, 0);
    CHECK(info.error == 0 && memcmp(snapshot, flash, FLASH_LEN) == 0);
    CHECK(gw_boot_is_final(info.state));
    CHECK(gw_boot_confirm(&fl, GW_OTA_SLOT_A) == GW_BOOT_ERR_PREV);
    CHECK(gw_boot_arm_test(&fl, GW_OTA_SLOT_A) == GW_BOOT_ERR_PREV);
    /* A stale record (another image) in the state sector is ignored. */
    install(GW_OTA_SLOT_A, img_b, LEN_B, 0, 0);
    decide(&info, GW_OTA_SLOT_B, GW_BOOT_PENDING, 1);
    memcpy(flash + GW_OTA_SLOT_B + 0x100, img_c + 0x100, 0x100); /* "UART-flashed" other bytes */
    memcpy(snapshot, flash, FLASH_LEN);
    decide(&info, GW_OTA_SLOT_B, GW_BOOT_UNMANAGED, 0);
    CHECK(memcmp(snapshot, flash, FLASH_LEN) == 0);
    /* The other slot cleared, with a bound record naming this slot as its
     * previous image and the rolled-back mark: it rolled back into this
     * image, which is not a legacy child of it. */
    blank();
    install(GW_OTA_SLOT_A, img_b, LEN_B, 0, 0);
    decide(&info, GW_OTA_SLOT_B, GW_BOOT_PENDING, 1);
    memset(flash + GW_OTA_SLOT_B, 0, 4);
    memset(flash + gw_boot_state_sector(GW_OTA_SLOT_B) + GW_BOOT_MARK_ROLLED_BACK, 0, 4);
    memcpy(flash + GW_OTA_SLOT_A, img_a, 4);
    memcpy(snapshot, flash, FLASH_LEN);
    decide(&info, GW_OTA_SLOT_A, GW_BOOT_UNMANAGED, 0);
    CHECK(info.rolled_back == 1 && memcmp(snapshot, flash, FLASH_LEN) == 0);
    /* Same without the mark (ota3 installed ota2 into B, which then installed
     * this image the ota2 way): a legacy child, B is the fallback. */
    memset(flash + GW_OTA_SLOT_A, 0xFF, LEN_A);
    install_legacy(GW_OTA_SLOT_B, img_c, LEN_A);
    memset(flash + gw_boot_state_sector(GW_OTA_SLOT_B) + GW_BOOT_MARK_ROLLED_BACK, 0xFF, 4);
    decide(&info, GW_OTA_SLOT_A, GW_BOOT_PENDING, 1);
    CHECK(info.legacy == 1 && info.prev == GW_OTA_SLOT_B);
    /* Legacy: other slot cleared, no record there -> pending, record created. */
    blank();
    install_legacy(GW_OTA_SLOT_A, img_b, LEN_B);
    decide(&info, GW_OTA_SLOT_B, GW_BOOT_PENDING, 1);
    CHECK(info.legacy == 1 && info.prev == GW_OTA_SLOT_A);
    decide(&info, GW_OTA_SLOT_B, GW_BOOT_PENDING, 2);
    CHECK(info.legacy == 0);
    /* A foreign image in the other slot (no board id) is not a legacy parent. */
    blank();
    memcpy(flash + GW_OTA_SLOT_A + 0x4000 + 32 + 77, "XXXXXXXXX", 9);
    install_legacy(GW_OTA_SLOT_A, img_b, LEN_B);
    decide(&info, GW_OTA_SLOT_B, GW_BOOT_UNMANAGED, 0);
}

static void test_flag(void)
{
    struct gw_boot_info info;
    char text[160];

    blank();
    install(GW_OTA_SLOT_A, img_b, LEN_B, GW_BOOT_FLAG_TEST, 0);
    decide(&info, GW_OTA_SLOT_B, GW_BOOT_PENDING, 1);
    CHECK(info.test == 1);
    CHECK(gw_boot_format(text, sizeof(text), &info) > 0);
    CHECK(strcmp(text, "boot=pending slot=OTA2 prev=OTA1 boots=1 max=3 test=1 legacy=0 "
                       "rolled_back=0 error=0\n") == 0);
    CHECK(gw_boot_format(text, 20, &info) == -1);
    /* Armed over HTTP on a normal pending image. */
    blank();
    install(GW_OTA_SLOT_A, img_b, LEN_B, 0, 0);
    decide(&info, GW_OTA_SLOT_B, GW_BOOT_PENDING, 1);
    CHECK(info.test == 0);
    CHECK(gw_boot_arm_test(&fl, GW_OTA_SLOT_B) == GW_BOOT_OK);
    decide(&info, GW_OTA_SLOT_B, GW_BOOT_PENDING, 2);
    CHECK(info.test == 1);
    info.state = GW_BOOT_NO_FALLBACK;
    info.error = GW_BOOT_ERR_CRC;
    CHECK(gw_boot_format(text, sizeof(text), &info) > 0);
    CHECK(strstr(text, "boot=no_fallback ") && strstr(text, " error=-44\n"));
    CHECK(strcmp(gw_boot_state_name(99), "unknown") == 0);
}

static void io_errors(void)
{
    struct gw_boot_info info;
    unsigned k;

    /* A read error anywhere in a pending boot never yields ROLLBACK early
     * and never leaves the chip without a bootable slot. */
    for (k = 1; k < 3000; k += 37) {
        blank();
        install(GW_OTA_SLOT_A, img_b, LEN_B, 0, 0);
        decide(&info, GW_OTA_SLOT_B, GW_BOOT_PENDING, 1);
        power_on();
        read_fail_at = k;
        allow_running(GW_OTA_SLOT_B);
        gw_boot_start(&fl, GW_OTA_SLOT_B, work, sizeof(work), &info);
        CHECK(info.state != GW_BOOT_ROLLBACK && info.state != GW_BOOT_STARTING);
        CHECK(booted_slot() == GW_OTA_SLOT_B);
    }
    power_on();
    gw_boot_start(&fl, 0x7000u, work, sizeof(work), &info);
    CHECK(info.state == GW_BOOT_UNMANAGED && info.error == GW_BOOT_ERR_ARGS);
    gw_boot_start(&fl, GW_OTA_SLOT_A, work, sizeof(work) - 1u, &info);
    CHECK(info.error == GW_BOOT_ERR_ARGS);
    CHECK(gw_boot_prepare_install(&fl, GW_OTA_SLOT_A, GW_OTA_SLOT_A, LEN_A, 0, work,
                                  sizeof(work)) == GW_BOOT_ERR_ARGS);
    CHECK(gw_boot_prepare_install(&fl, GW_OTA_SLOT_A, GW_OTA_SLOT_B, LEN_A + 1u, 0, work,
                                  sizeof(work)) == GW_BOOT_ERR_ARGS);
    CHECK(gw_boot_prepare_install(&fl, GW_OTA_SLOT_A, GW_OTA_SLOT_B,
                                  GW_OTA_MAX_IMAGE_LEN + GW_OTA_SECTOR, 0, work,
                                  sizeof(work)) == GW_BOOT_ERR_ARGS);
    CHECK(gw_boot_prepare_install(&fl, GW_OTA_SLOT_A, GW_OTA_SLOT_B, LEN_A, 0, work,
                                  sizeof(work) - 1u) == GW_BOOT_ERR_ARGS);
    /* The running image must itself be a valid image to be backed up. */
    blank();
    flash[GW_OTA_SLOT_A + 0x4000] ^= 1u;
    allow_running(GW_OTA_SLOT_A);
    memcpy(flash + GW_OTA_SLOT_B + 8, img_b + 8, LEN_B - 8);
    CHECK(gw_boot_prepare_install(&fl, GW_OTA_SLOT_A, GW_OTA_SLOT_B, LEN_B, 0, work,
                                  sizeof(work)) == GW_BOOT_ERR_IMAGE);
}

static void monitor(void)
{
    struct gw_boot_monitor m;
    uint32_t t;

    /* Confirms exactly GW_BOOT_STABLE_MS after health started, once. */
    gw_boot_monitor_init(&m, 1000u);
    CHECK(gw_boot_monitor_tick(&m, 1000u, GW_BOOT_PENDING, 0, 0) == GW_BOOT_IDLE);
    CHECK(gw_boot_monitor_tick(&m, 20000u, GW_BOOT_PENDING, 0, 1) == GW_BOOT_IDLE);
    CHECK(gw_boot_monitor_tick(&m, 20000u + GW_BOOT_STABLE_MS - 1u, GW_BOOT_PENDING, 0, 1) ==
          GW_BOOT_IDLE);
    CHECK(gw_boot_monitor_tick(&m, 20000u + GW_BOOT_STABLE_MS, GW_BOOT_PENDING, 0, 1) ==
          GW_BOOT_DO_CONFIRM);
    CHECK(gw_boot_monitor_tick(&m, 20001u + GW_BOOT_STABLE_MS, GW_BOOT_PENDING, 0, 1) ==
          GW_BOOT_IDLE);
    /* A health drop restarts the stable period. */
    gw_boot_monitor_init(&m, 0);
    CHECK(gw_boot_monitor_tick(&m, 1000u, GW_BOOT_PENDING, 0, 1) == GW_BOOT_IDLE);
    CHECK(gw_boot_monitor_tick(&m, 1000u + GW_BOOT_STABLE_MS - 1000u, GW_BOOT_PENDING, 0, 0) ==
          GW_BOOT_IDLE);
    CHECK(gw_boot_monitor_tick(&m, 1000u + GW_BOOT_STABLE_MS, GW_BOOT_PENDING, 0, 1) ==
          GW_BOOT_IDLE);
    CHECK(gw_boot_monitor_tick(&m, 1000u + 2u * GW_BOOT_STABLE_MS, GW_BOOT_PENDING, 0, 1) ==
          GW_BOOT_DO_CONFIRM);
    /* Never healthy: reboot at GW_BOOT_TRIAL_MS, once (with tick wrap). */
    t = 0xFFFFF000u;
    gw_boot_monitor_init(&m, t);
    CHECK(gw_boot_monitor_tick(&m, t + GW_BOOT_TRIAL_MS - 1u, GW_BOOT_PENDING, 0, 0) ==
          GW_BOOT_IDLE);
    CHECK(gw_boot_monitor_tick(&m, t + GW_BOOT_TRIAL_MS, GW_BOOT_PENDING, 0, 0) ==
          GW_BOOT_DO_REBOOT);
    CHECK(gw_boot_monitor_tick(&m, t + GW_BOOT_TRIAL_MS + 5u, GW_BOOT_PENDING, 0, 0) ==
          GW_BOOT_IDLE);
    /* Healthy too late: still reboots at the trial end. */
    gw_boot_monitor_init(&m, 0);
    CHECK(gw_boot_monitor_tick(&m, GW_BOOT_TRIAL_MS - 1000u, GW_BOOT_PENDING, 0, 1) ==
          GW_BOOT_IDLE);
    CHECK(gw_boot_monitor_tick(&m, GW_BOOT_TRIAL_MS, GW_BOOT_PENDING, 0, 1) ==
          GW_BOOT_DO_REBOOT);
    /* Rollback test: never confirms, reboots after the short trial. */
    gw_boot_monitor_init(&m, 0);
    for (t = 0; t < GW_BOOT_TEST_TRIAL_MS; t += 1000u)
        CHECK(gw_boot_monitor_tick(&m, t, GW_BOOT_PENDING, 1, 1) == GW_BOOT_IDLE);
    CHECK(gw_boot_monitor_tick(&m, GW_BOOT_TEST_TRIAL_MS, GW_BOOT_PENDING, 1, 1) ==
          GW_BOOT_DO_REBOOT);
    /* Anything but PENDING: nothing, ever. */
    gw_boot_monitor_init(&m, 0);
    for (t = 0; t < 2u * GW_BOOT_TRIAL_MS; t += 5000u) {
        CHECK(gw_boot_monitor_tick(&m, t, GW_BOOT_CONFIRMED, 0, 1) == GW_BOOT_IDLE);
        CHECK(gw_boot_monitor_tick(&m, t, GW_BOOT_UNMANAGED, 1, 0) == GW_BOOT_IDLE);
        CHECK(gw_boot_monitor_tick(&m, t, GW_BOOT_NO_FALLBACK, 0, 0) == GW_BOOT_IDLE);
        CHECK(gw_boot_monitor_tick(&m, t, GW_BOOT_STARTING, 0, 0) == GW_BOOT_IDLE);
    }
    /* Timers from gw_prov_config.h (lead's suggestion: 60-120 s, 5 min). */
    CHECK(GW_BOOT_STABLE_MS == 90000u && GW_BOOT_TRIAL_MS == 300000u);
    CHECK(GW_BOOT_TEST_TRIAL_MS == 45000u && GW_BOOT_MAX_TRIES == 3u);
}

int main(void)
{
    build_image(img_a, LEN_A, 0x11);
    build_image(img_b, LEN_B, 0x22);
    build_image(img_c, LEN_A, 0x33);
    records();
    monitor();
    unmanaged_and_legacy();
    test_flag();
    confirmed_never_rolls_back();
    rollbacks();
    no_fallbacks();
    power_cuts();
    rollback_cuts();
    io_errors();
    printf("boot: 10 groups, %u checks\n", checks);
    return 0;
}
