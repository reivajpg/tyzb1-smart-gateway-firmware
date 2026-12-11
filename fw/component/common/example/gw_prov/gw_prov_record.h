#ifndef GW_PROV_RECORD_H
#define GW_PROV_RECORD_H

#include <stddef.h>
#include <stdint.h>

#define GW_PROV_MAGIC 0x31505747u
#define GW_PROV_VERSION 1u
#define GW_PROV_RECORD_SIZE 120u
#define GW_PROV_FLAG_HIDDEN 1u
#define GW_PROV_FLAG_MANUAL 2u

enum gw_prov_security {
    GW_SEC_OPEN, GW_SEC_WPA2_AES, GW_SEC_WPA2_MIXED, GW_SEC_WPA_WPA2,
    GW_SEC_WPA3_SAE
};

struct gw_prov_record {
    uint32_t magic;
    uint16_t version;
    uint16_t length;
    uint32_t seq;
    uint8_t ssid_len;
    uint8_t pass_len;
    uint8_t security;
    uint8_t flags;
    uint8_t ssid[32];
    uint8_t pass[64];
    uint8_t channel_hint;
    uint8_t reserved[3];
    uint32_t crc32;
};

/* Callbacks return zero on success. read_id is required before any sector I/O. */
struct gw_prov_flash_ops {
    int (*read)(uint32_t a, void *b, uint32_t n);
    int (*erase4k)(uint32_t a);
    int (*write)(uint32_t a, const void *b, uint32_t n);
    int (*read_id)(uint8_t jedec_id[3]);
};

enum gw_prov_record_result {
    GW_PROV_RECORD_OK = 0,
    GW_PROV_RECORD_MISSING = 1,
    GW_PROV_RECORD_IO = -1,
    GW_PROV_RECORD_INVALID = -2,
    GW_PROV_RECORD_CAPACITY = -3
};

uint32_t gw_crc32(const void *p, size_t n);
/* Boolean. Save accepts credentials; it supplies metadata, sequence and CRC. */
int gw_prov_record_validate(const struct gw_prov_record *r);
int gw_prov_record_load(const struct gw_prov_flash_ops *f, struct gw_prov_record *out);
int gw_prov_record_save(const struct gw_prov_flash_ops *f, const struct gw_prov_record *in);
int gw_prov_record_erase(const struct gw_prov_flash_ops *f);
int gw_prov_flash_capacity_ok(const uint8_t jedec_id[3]);

#endif
