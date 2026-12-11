#include "gw_prov_config.h"
#include "gw_prov_ota.h"
#include "gw_prov_record.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static unsigned checks;
#define CHECK(x) do { assert(x); ++checks; } while (0)

static void identity(void)
{
    const char *pw = GW_PROV_AP_PASSWORD;
    size_t i;

    CHECK(strcmp(GW_BOARD_ID, "TYZB1") == 0);
    CHECK(strcmp(GW_PROV_FW_VERSION, "tyzb1-v1.0") == 0);
    CHECK(strcmp(GW_PROV_HOSTNAME, "smart-gateway") == 0);
    CHECK(strcmp(GW_PROV_AP_SSID_PREFIX, "SmartGateway-") == 0);
    CHECK(strlen(GW_PROV_AP_SSID_PREFIX) + 4 <= 32);
    /* Fixed WPA2 password: 8..63 printable ASCII, default smartgateway. */
    CHECK(strcmp(pw, "smartgateway") == 0);
    CHECK(strlen(pw) >= 8 && strlen(pw) <= 63);
    for (i = 0; pw[i]; ++i)
        CHECK(pw[i] >= 0x20 && pw[i] <= 0x7e);
    CHECK(GW_PROV_EMERGENCY_ENABLED == 0);
    CHECK(strcmp(GW_PROV_AP_HOST, "192.168.43.1") == 0);
}

static void buttons_and_timers(void)
{
    static const unsigned long backoff[] = { RETRY_BACKOFF_MS };

    CHECK(GW_PROV_SHORT_MIN_MS == 60u && GW_PROV_SHORT_MAX_MS == 1200u);
    CHECK(GW_PROV_FORGET_HOLD_MS == 10000u);
    CHECK(GW_PROV_SHORT_MAX_MS < GW_PROV_FORGET_HOLD_MS);
    /* 4-6 s hold requests OTA from the configured build-time host. */
    CHECK(GW_PROV_OTA_MIN_MS == 4000u && GW_PROV_OTA_MAX_MS == 6000u);
    CHECK(GW_PROV_SHORT_MAX_MS < GW_PROV_OTA_MIN_MS && GW_PROV_OTA_MAX_MS < GW_PROV_FORGET_HOLD_MS);
    CHECK(GW_OTA_HOST[0] == '\0' && GW_OTA_PORT == 8000u);
    CHECK(strcmp(GW_OTA_RESOURCE, "OTA_All.bin") == 0 && GW_OTA_LISTEN_PORT == 8080u);
    CHECK(GW_OTA_DEFAULT_PORT == GW_OTA_PORT);
    CHECK(OFFLINE_AP_DELAY_MS == 300000u);     /* setup AP after 5 min offline */
    CHECK(BOOT_BUTTON_WINDOW_MS == 5000u && FORCE_AP_HOLD_MS == 3000u);
    CHECK(FORCE_AP_HOLD_MS < BOOT_BUTTON_WINDOW_MS);
    CHECK(BOOT_JOIN_ATTEMPTS == 3u && BOOT_JOIN_GAP_MS == 3000u);
    CHECK(sizeof(backoff) / sizeof(backoff[0]) == 6 && backoff[0] == 2000u && backoff[5] == 60000u);
    CHECK(FALLBACK_RETRY_MS == 60000u && AP_CLIENT_QUIET_MS == 120000u);
    CHECK(AP_CLOSE_GRACE_MS == 30000u && AP_IDLE_TIMEOUT_MS == 600000u);
    CHECK(COMMIT_SHOW_MS == 45000u && SAVE_MIN_GAP_MS == 10000u);
    CHECK(SAVE_LOCKOUT_FAILURES == 5u && SAVE_LOCKOUT_MS == 60000u);
    CHECK(AP_MIN_FREE_HEAP == 40960u);
    /* tyzb1-v1.0: OTA receive window 3 segments, page-sized flash
     * programs, test-hook waits. */
    CHECK(GW_OTA_RCV_WND_SEGS == 3u && GW_OTA_WRITE_PIECE == 256u);
    CHECK(GW_PROV_TEST_WAIT_MS == 8000u && GW_PROV_TEST_DROP_DELAY_MS == 1000u);
    /* tyzb1-v1.0: STA receive watch, 1 s probes, rejoin after 4 silent
     * ones, for 45 s after a STA <-> STA+AP switch. */
    CHECK(GW_PROV_RXWATCH_PERIOD_MS == 1000u && GW_PROV_RXWATCH_SILENT == 4u);
    CHECK(GW_PROV_RXWATCH_WINDOW_MS == 45000u);
    /* Every timer fits the FSM's signed-difference clock comparison. */
    CHECK(AP_IDLE_TIMEOUT_MS + OFFLINE_AP_DELAY_MS < 0x80000000u);
}

static void flash_layout(void)
{
    /* hardware-delta.md: record sectors verified FF; 8 MiB part. */
    CHECK(GW_PROV_RECORD_A == 0x260000u && GW_PROV_RECORD_B == 0x261000u);
    CHECK(GW_PROV_SECTOR_SIZE == 4096u && GW_BOARD_FLASH_MB >= 8u);
    CHECK(GW_PROV_RECORD_A >= 0x206000u);       /* above OTA2 0x106000 + 1 MiB */
    CHECK(GW_PROV_RECORD_B + GW_PROV_SECTOR_SIZE <= 0x282000u);  /* below Tuya FTL */
    CHECK(GW_PROV_RECORD_SIZE <= GW_PROV_SECTOR_SIZE);
    /* Runtime OTA stays in the two SDK slots, below 0x200000. */
    CHECK(GW_OTA_SLOT_A == 0x006000u && GW_OTA_SLOT_B == 0x106000u);
    CHECK(GW_OTA_SLOT_A_END == 0x0FC000u && GW_OTA_SLOT_B_END == 0x1FC000u);
    CHECK(GW_OTA_SLOT_B_END <= 0x200000u && GW_OTA_SLOT_B_END <= GW_PROV_RECORD_A);
    /* Images end below the backup and state sectors (gw_prov_boot.h). */
    CHECK(GW_OTA_MAX_IMAGE_LEN == 0xF4000u && GW_OTA_RESERVED_LEN == 0x2000u);
    CHECK(GW_OTA_SLOT_A + GW_OTA_MAX_IMAGE_LEN + GW_OTA_RESERVED_LEN == GW_OTA_SLOT_A_END);
    CHECK(GW_OTA_SLOT_B + GW_OTA_MAX_IMAGE_LEN + GW_OTA_RESERVED_LEN == GW_OTA_SLOT_B_END);
    /* Boot confirmation timers and mDNS identity. */
    CHECK(GW_BOOT_STABLE_MS >= 60000u && GW_BOOT_STABLE_MS <= 120000u);
    CHECK(GW_BOOT_TRIAL_MS == 300000u && GW_BOOT_TEST_TRIAL_MS < GW_BOOT_STABLE_MS);
    CHECK(GW_BOOT_WDT_MS >= 10000u && GW_BOOT_WDT_MS < GW_BOOT_TEST_TRIAL_MS);
    CHECK(strcmp(GW_MDNS_HOSTNAME, "smart-gateway") == 0 && GW_BRIDGE_PORT == 80u);
    CHECK(strcmp(GW_MDNS_RADIO_TYPE, "ezsp") == 0);
}

int main(void)
{
    identity();
    buttons_and_timers();
    flash_layout();
    printf("config: 3 groups, %u checks\n", checks);
    return 0;
}
