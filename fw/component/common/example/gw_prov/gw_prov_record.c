#include "gw_prov_record.h"
#include "gw_prov_config.h"
#include "gw_secure.h"

#include <string.h>

#if GW_BOARD_FLASH_MB < 8
#error "Provisioning record sectors require at least 8 MiB board flash"
#endif
#if GW_PROV_RECORD_A % GW_PROV_SECTOR_SIZE || GW_PROV_RECORD_B % GW_PROV_SECTOR_SIZE || \
    GW_PROV_RECORD_A == GW_PROV_RECORD_B || GW_PROV_RECORD_A >= 0x800000u || \
    GW_PROV_RECORD_B >= 0x800000u
#error "Provisioning sectors must be separate, sector-aligned and within 8 MiB"
#endif

typedef char record_has_expected_layout[
    sizeof(struct gw_prov_record) == GW_PROV_RECORD_SIZE &&
    offsetof(struct gw_prov_record, crc32) == 116 ? 1 : -1];

static const uint32_t sectors[] = { GW_PROV_RECORD_A, GW_PROV_RECORD_B };

uint32_t gw_crc32(const void *p, size_t n)
{
    const uint8_t *bytes = p;
    uint32_t crc = UINT32_MAX;

    while (n-- > 0) {
        unsigned bit;

        crc ^= *bytes++;
        for (bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1u) ? 0xedb88320u : 0u);
    }
    return ~crc;
}

static int is_hex(uint8_t c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
}

static int credentials_valid(const struct gw_prov_record *r)
{
    size_t i;

    if (!r->ssid_len || r->ssid_len > sizeof(r->ssid) ||
        r->security > GW_SEC_WPA3_SAE ||
        (r->flags & ~(GW_PROV_FLAG_HIDDEN | GW_PROV_FLAG_MANUAL)) ||
        r->channel_hint > 196)
        return 0;
    if (r->security == GW_SEC_OPEN)
        return r->pass_len == 0;
    if (r->pass_len < 8 || r->pass_len > sizeof(r->pass) ||
        (r->security == GW_SEC_WPA3_SAE && r->pass_len == sizeof(r->pass)))
        return 0;

    for (i = 0; i < r->pass_len; ++i) {
        if (r->pass_len == sizeof(r->pass) ? !is_hex(r->pass[i]) :
            (r->pass[i] < ' ' || r->pass[i] > '~'))
            return 0;
    }
    return 1;
}

static void put_le(uint8_t *dest, uint32_t value, size_t n)
{
    while (n-- > 0) {
        *dest++ = (uint8_t)value;
        value >>= 8;
    }
}

static uint32_t get_le(const uint8_t *src, size_t n)
{
    uint32_t value = 0;

    while (n > 0)
        value = (value << 8) | src[--n];
    return value;
}

static void encode(uint8_t *wire, const struct gw_prov_record *r)
{
    put_le(wire, r->magic, 4);
    put_le(wire + 4, r->version, 2);
    put_le(wire + 6, r->length, 2);
    put_le(wire + 8, r->seq, 4);
    memcpy(wire + 12, (const uint8_t *)r + 12, 104);
    put_le(wire + 116, r->crc32, 4);
}

static void decode(struct gw_prov_record *r, const uint8_t *wire)
{
    r->magic = get_le(wire, 4);
    r->version = (uint16_t)get_le(wire + 4, 2);
    r->length = (uint16_t)get_le(wire + 6, 2);
    r->seq = get_le(wire + 8, 4);
    memcpy((uint8_t *)r + 12, wire + 12, 104);
    r->crc32 = get_le(wire + 116, 4);
}

int gw_prov_record_validate(const struct gw_prov_record *r)
{
    uint8_t wire[GW_PROV_RECORD_SIZE];
    int valid;

    if (!r || r->magic != GW_PROV_MAGIC || r->version != GW_PROV_VERSION ||
        r->length != GW_PROV_RECORD_SIZE ||
        r->reserved[0] || r->reserved[1] || r->reserved[2] ||
        !credentials_valid(r))
        return 0;
    encode(wire, r);
    valid = gw_crc32(wire, offsetof(struct gw_prov_record, crc32)) == r->crc32;
    gw_secure_zero(wire, sizeof(wire));
    return valid;
}

int gw_prov_flash_capacity_ok(const uint8_t jedec_id[3])
{
    return jedec_id && jedec_id[2] >= 0x17 && jedec_id[2] != 0xff;
}

static int check_capacity(const struct gw_prov_flash_ops *f)
{
    uint8_t jedec_id[3] = { 0 };

    if (!f || !f->read_id || f->read_id(jedec_id) != 0 ||
        !gw_prov_flash_capacity_ok(jedec_id))
        return GW_PROV_RECORD_CAPACITY;
    return GW_PROV_RECORD_OK;
}

/* Return the newest valid sector index, or -1 if both records are invalid. */
static int newest(const struct gw_prov_record *records)
{
    int a = gw_prov_record_validate(&records[0]);
    int b = gw_prov_record_validate(&records[1]);
    uint32_t delta = records[1].seq - records[0].seq;

    if (!a)
        return b ? 1 : -1;
    return b && delta != 0 && delta < 0x80000000u ? 1 : 0;
}

static int read_record(const struct gw_prov_flash_ops *f, uint32_t address,
                       struct gw_prov_record *r)
{
    uint8_t wire[GW_PROV_RECORD_SIZE];
    int result = f->read(address, wire, sizeof(wire));

    if (result == 0)
        decode(r, wire);
    gw_secure_zero(wire, sizeof(wire));
    return result;
}

static int read_records(const struct gw_prov_flash_ops *f, struct gw_prov_record *records)
{
    int result = check_capacity(f);

    if (result != GW_PROV_RECORD_OK)
        return result;
    if (!f->read || read_record(f, sectors[0], &records[0]) ||
        read_record(f, sectors[1], &records[1]))
        return GW_PROV_RECORD_IO;
    return GW_PROV_RECORD_OK;
}

int gw_prov_record_load(const struct gw_prov_flash_ops *f, struct gw_prov_record *out)
{
    struct gw_prov_record records[2];
    int result;
    int index;

    if (!out)
        return GW_PROV_RECORD_INVALID;
    gw_secure_zero(out, sizeof(*out));
    result = read_records(f, records);
    if (result == GW_PROV_RECORD_OK) {
        index = newest(records);
        if (index >= 0)
            *out = records[index];
        else
            result = GW_PROV_RECORD_MISSING;
    }
    gw_secure_zero(records, sizeof(records));
    return result;
}

int gw_prov_record_save(const struct gw_prov_flash_ops *f, const struct gw_prov_record *in)
{
    struct gw_prov_record records[2];
    struct gw_prov_record record = { 0 };
    uint8_t wire[GW_PROV_RECORD_SIZE];
    uint32_t address;
    int result;
    int index;

    if (!in || !credentials_valid(in))
        return GW_PROV_RECORD_INVALID;

    result = read_records(f, records);
    if (result == GW_PROV_RECORD_OK) {
        index = newest(records);
        address = sectors[index == 0 ? 1 : 0];
        record.magic = GW_PROV_MAGIC;
        record.version = GW_PROV_VERSION;
        record.length = GW_PROV_RECORD_SIZE;
        record.seq = index < 0 ? 1 : records[index].seq + 1;
        record.ssid_len = in->ssid_len;
        record.pass_len = in->pass_len;
        record.security = in->security;
        record.flags = in->flags;
        record.channel_hint = in->channel_hint;
        memcpy(record.ssid, in->ssid, in->ssid_len);
        memcpy(record.pass, in->pass, in->pass_len);
        encode(wire, &record);
        record.crc32 = gw_crc32(wire, offsetof(struct gw_prov_record, crc32));
        put_le(wire + 116, record.crc32, 4);

        if (!f->erase4k || !f->write || f->erase4k(address) ||
            f->write(address, wire, sizeof(wire)) ||
            read_record(f, address, &records[0]) ||
            !gw_prov_record_validate(&records[0]) ||
            memcmp(&records[0], &record, sizeof(record)) != 0)
            result = GW_PROV_RECORD_IO;
    }

    gw_secure_zero(wire, sizeof(wire));
    gw_secure_zero(&record, sizeof(record));
    gw_secure_zero(records, sizeof(records));
    return result;
}

int gw_prov_record_erase(const struct gw_prov_flash_ops *f)
{
    struct gw_prov_record records[2];
    int result = read_records(f, records);
    int index = result == GW_PROV_RECORD_OK && newest(records) == 0 ? 1 : 0;

    gw_secure_zero(records, sizeof(records));
    if (result != GW_PROV_RECORD_OK)
        return result;
    if (!f->erase4k || f->erase4k(sectors[index]) || f->erase4k(sectors[1 - index]))
        return GW_PROV_RECORD_IO;
    return GW_PROV_RECORD_OK;
}
