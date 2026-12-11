#ifndef GW_PROV_FLASH_GUARD_H
#define GW_PROV_FLASH_GUARD_H

/*
 * Hard address guard for every flash operation issued by the provisioning glue.
 *
 * The only writable flash on this board is the two credential record sectors
 * 0x260000 and 0x261000 (documentation/hardware-delta.md: both FF in the
 * original dump, outside the app image, the OTA2 window, Tuya slot B, the FTL
 * and every Tuya data partition). The addresses are literals on purpose: they
 * are not derived from gw_prov_config.h, so a config edit cannot widen them.
 * Pure C, no SDK headers, so the host tests can include it.
 */

#include <stdint.h>

#define GW_FLASH_GUARD_SECTOR_A 0x260000u
#define GW_FLASH_GUARD_SECTOR_B 0x261000u
#define GW_FLASH_GUARD_SECTOR_SIZE 0x1000u

/* 1 if addr is exactly the start of one of the two record sectors. */
static inline int gw_flash_guard_erase_ok(uint32_t addr)
{
    return addr == GW_FLASH_GUARD_SECTOR_A || addr == GW_FLASH_GUARD_SECTOR_B;
}

/* 1 if [addr, addr + len) is non-empty and lies inside one record sector. */
static inline int gw_flash_guard_span_ok(uint32_t addr, uint32_t len)
{
    uint32_t base;

    if (len == 0 || len > GW_FLASH_GUARD_SECTOR_SIZE)
        return 0;
    if (addr >= GW_FLASH_GUARD_SECTOR_A &&
        addr < GW_FLASH_GUARD_SECTOR_A + GW_FLASH_GUARD_SECTOR_SIZE)
        base = GW_FLASH_GUARD_SECTOR_A;
    else if (addr >= GW_FLASH_GUARD_SECTOR_B &&
             addr < GW_FLASH_GUARD_SECTOR_B + GW_FLASH_GUARD_SECTOR_SIZE)
        base = GW_FLASH_GUARD_SECTOR_B;
    else
        return 0;
    return len <= GW_FLASH_GUARD_SECTOR_SIZE - (addr - base);
}

#endif
