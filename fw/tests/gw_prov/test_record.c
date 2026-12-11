#include "gw_prov_record.h"
#include "gw_prov_config.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static uint8_t flash[2][GW_PROV_SECTOR_SIZE];
static uint8_t capacity;
static unsigned operation, fail_at;
static size_t partial;
static int corrupt_verify;

static uint8_t *sector(uint32_t address)
{
    assert(address == GW_PROV_RECORD_A || address == GW_PROV_RECORD_B);
    return flash[address == GW_PROV_RECORD_B];
}

static int read_id(uint8_t id[3])
{
    if (++operation == fail_at)
        return -1;
    id[0] = 0xc2;
    id[1] = 0x20;
    id[2] = capacity;
    return 0;
}

static int fake_read(uint32_t address, void *out, uint32_t n)
{
    assert(n == GW_PROV_RECORD_SIZE);
    if (++operation == fail_at)
        return -1;
    memcpy(out, sector(address), n);
    if (corrupt_verify && operation == 6)
        ((uint8_t *)out)[31] ^= 0x80;
    return 0;
}

static int fake_erase(uint32_t address)
{
    uint8_t *destination = sector(address);

    if (++operation == fail_at) {
        memset(destination, 0xff, partial);
        return -1;
    }
    memset(destination, 0xff, GW_PROV_SECTOR_SIZE);
    return 0;
}

static int fake_write(uint32_t address, const void *input, uint32_t n)
{
    uint8_t *destination = sector(address);
    const uint8_t *bytes = input;
    int fail = ++operation == fail_at;
    size_t i, written = fail && partial < n ? partial : n;

    assert(n == GW_PROV_RECORD_SIZE);
    for (i = 0; i < written; ++i) {
        assert((destination[i] & bytes[i]) == bytes[i]);
        destination[i] &= bytes[i];
    }
    return fail ? -1 : 0;
}

static const struct gw_prov_flash_ops ops = {
    fake_read, fake_erase, fake_write, read_id
};

static void reset(void)
{
    memset(flash, 0xff, sizeof(flash));
    capacity = 0x17;
    operation = 0;
    fail_at = 0;
    partial = 0;
    corrupt_verify = 0;
}

static struct gw_prov_record candidate(unsigned id)
{
    struct gw_prov_record record = { 0 };

    record.ssid_len = 4;
    record.ssid[0] = (uint8_t)id;
    record.ssid[1] = 0;
    record.ssid[2] = '&';
    record.ssid[3] = 0xff;
    record.security = GW_SEC_WPA2_AES;
    record.pass_len = 8;
    memset(record.pass, '!', record.pass_len);
    record.flags = GW_PROV_FLAG_HIDDEN | GW_PROV_FLAG_MANUAL;
    record.channel_hint = 196;
    return record;
}

static struct gw_prov_record loaded(void)
{
    struct gw_prov_record record;

    assert(gw_prov_record_load(&ops, &record) == GW_PROV_RECORD_OK);
    assert(gw_prov_record_validate(&record));
    return record;
}

static void refresh_crc(struct gw_prov_record *record)
{
    record->crc32 = gw_crc32(record, offsetof(struct gw_prov_record, crc32));
}

static void crc_and_fields(void)
{
    struct gw_prov_record in = candidate('a');
    struct gw_prov_record valid, invalid;
    static const uint8_t bytes[] = { 0, 1, 2, 3 };

    assert(gw_crc32(NULL, 0) == 0);
    assert(gw_crc32("123456789", 9) == 0xcbf43926u);
    assert(gw_crc32(bytes, sizeof(bytes)) == 0x8bb98613u);
    reset();
    memset(in.pass + in.pass_len, 0xab, sizeof(in.pass) - in.pass_len);
    assert(gw_prov_record_save(&ops, &in) == 0);
    valid = loaded();
    assert(valid.seq == 1 && valid.ssid_len == 4 && valid.ssid[1] == 0 && valid.ssid[3] == 0xff);
    assert(valid.pass[7] == '!' && valid.pass[8] == 0);
    assert(memcmp(flash[0], "GWP1\1\0\170\0\1\0\0\0", 12) == 0);
    assert(gw_prov_record_validate(NULL) == 0);
    invalid = valid;
    invalid.crc32 ^= 0x100u;
    assert(!gw_prov_record_validate(&invalid));

#define BAD_FIELD(field, value) do { \
    invalid = valid; \
    invalid.field = value; \
    refresh_crc(&invalid); \
    assert(!gw_prov_record_validate(&invalid)); \
} while (0)
    BAD_FIELD(magic, 0);
    BAD_FIELD(version, 2);
    BAD_FIELD(length, 119);
    BAD_FIELD(ssid_len, 0);
    BAD_FIELD(ssid_len, 33);
    BAD_FIELD(pass_len, 7);
    BAD_FIELD(pass_len, 65);
    BAD_FIELD(security, 5);
    BAD_FIELD(security, GW_SEC_OPEN);
    BAD_FIELD(flags, 4);
    BAD_FIELD(channel_hint, 197);
    BAD_FIELD(reserved[2], 1);
    BAD_FIELD(pass[3], 0);
    BAD_FIELD(pass[3], 127);
    BAD_FIELD(pass_len, 64);
#undef BAD_FIELD

    invalid = valid;
    invalid.pass_len = 64;
    memset(invalid.pass, 'F', sizeof(invalid.pass));
    refresh_crc(&invalid);
    assert(gw_prov_record_validate(&invalid));
    invalid.security = GW_SEC_WPA3_SAE;
    refresh_crc(&invalid);
    assert(!gw_prov_record_validate(&invalid));
    invalid.security = GW_SEC_OPEN;
    invalid.pass_len = 0;
    refresh_crc(&invalid);
    assert(gw_prov_record_validate(&invalid));
}

static void selection_and_capacity(void)
{
    struct gw_prov_record a = candidate('a'), b = candidate('b'), current;
    struct gw_prov_flash_ops no_id = ops;
    uint8_t id[] = { 0xc2, 0x20, 0x17 };
    unsigned cap, i;

    reset();
    assert(gw_prov_record_load(&ops, &current) == GW_PROV_RECORD_MISSING);
    memset(flash[0], 0, sizeof(flash[0]));
    for (i = 0; i < sizeof(flash[1]); ++i)
        flash[1][i] = (uint8_t)(i * 197 + 13);
    assert(gw_prov_record_load(&ops, &current) == GW_PROV_RECORD_MISSING);
    assert(gw_prov_record_save(&ops, &a) == 0);
    assert(gw_prov_record_save(&ops, &b) == 0);
    current = loaded();
    assert(current.seq == 2 && current.ssid[0] == 'b');

    current.seq = UINT32_MAX;
    refresh_crc(&current);
    memcpy(flash[1], &current, sizeof(current));
    memset(flash[0], 0xff, sizeof(flash[0]));
    assert(gw_prov_record_save(&ops, &a) == 0);
    current = loaded();
    assert(current.seq == 0 && current.ssid[0] == 'a');
    flash[0][31] ^= 1;
    current = loaded();
    assert(current.seq == UINT32_MAX && current.ssid[0] == 'b');
    assert(gw_prov_record_erase(&ops) == 0);
    assert(gw_prov_record_load(&ops, &current) == GW_PROV_RECORD_MISSING);

    assert(!gw_prov_flash_capacity_ok(NULL) && gw_prov_flash_capacity_ok(id));
    for (cap = 0x15; cap <= 0x16; ++cap) {
        capacity = (uint8_t)cap;
        operation = 0;
        assert(gw_prov_record_save(&ops, &a) == GW_PROV_RECORD_CAPACITY);
        assert(gw_prov_record_load(&ops, &current) == GW_PROV_RECORD_CAPACITY);
        assert(gw_prov_record_erase(&ops) == GW_PROV_RECORD_CAPACITY);
        assert(operation == 3);
    }
    capacity = 0xff;
    assert(gw_prov_record_save(&ops, &a) == GW_PROV_RECORD_CAPACITY);
    capacity = 0x18;
    assert(gw_prov_record_save(&ops, &a) == 0);
    no_id.read_id = NULL;
    assert(gw_prov_record_save(&no_id, &b) == GW_PROV_RECORD_CAPACITY);
    b.ssid_len = 33;
    assert(gw_prov_record_save(&ops, &b) == GW_PROV_RECORD_INVALID);
}

static unsigned cuts(void)
{
    struct gw_prov_record old = candidate('a'), new = candidate('b'), recovered;
    uint8_t previous[GW_PROV_SECTOR_SIZE];
    unsigned op, offset, count = 0;

    for (op = 1; op <= 6; ++op) {
        unsigned last = op == 4 ? GW_PROV_SECTOR_SIZE :
                        op == 5 ? GW_PROV_RECORD_SIZE : 0;

        for (offset = 0; offset <= last; ++offset) {
            reset();
            assert(gw_prov_record_save(&ops, &new) == 0);
            assert(gw_prov_record_save(&ops, &old) == 0);
            memcpy(previous, flash[1], sizeof(previous));
            operation = 0;
            fail_at = op;
            partial = offset;
            assert(gw_prov_record_save(&ops, &new) < 0);
            assert(operation == op);
            assert(memcmp(flash[1], previous, sizeof(previous)) == 0);
            fail_at = 0;
            recovered = loaded();
            if ((op == 5 && offset == GW_PROV_RECORD_SIZE) || op == 6)
                assert(recovered.seq == 3 && recovered.ssid[0] == 'b');
            else
                assert(recovered.seq == 2 && recovered.ssid[0] == 'a');
            ++count;
        }
    }

    /* The older slot is forgotten first. An interrupted forget can be retried. */
    for (op = 1; op <= 5; ++op) {
        reset();
        assert(gw_prov_record_save(&ops, &new) == 0);
        assert(gw_prov_record_save(&ops, &old) == 0);
        operation = 0;
        fail_at = op;
        partial = op == 4 ? GW_PROV_RECORD_SIZE : 0;
        assert(gw_prov_record_erase(&ops) < 0);
        fail_at = 0;
        assert(loaded().ssid[0] == 'a');
        assert(gw_prov_record_erase(&ops) == 0);
        assert(gw_prov_record_load(&ops, &recovered) == GW_PROV_RECORD_MISSING);
        ++count;
    }

    reset();
    assert(gw_prov_record_save(&ops, &old) == 0);
    operation = 0;
    corrupt_verify = 1;
    assert(gw_prov_record_save(&ops, &new) == GW_PROV_RECORD_IO);
    return count;
}

int main(void)
{
    unsigned count;

    crc_and_fields();
    selection_and_capacity();
    count = cuts();
    printf("record: 3 groups, %u flash interruption cases\n", count);
    return 0;
}
