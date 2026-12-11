/*
 * TYZB1 boot confirmation glue (see gw_boot.h). The decisions and all
 * flash sequencing are the pure gw_prov_boot.c; this file binds them to the
 * flash_api calls (under the SDK flash lock), to the AmebaD watchdog and to
 * FreeRTOS. Its flash guard admits only: the other OTA slot, the running
 * slot's two reserved sectors (backup + state), and the one 4-byte zero
 * write at the running slot's start (the signature clear of a rollback).
 */
#include "gw_boot.h"

#include <FreeRTOS.h>
#include <task.h>
#include <semphr.h>
#include <platform/platform_stdlib.h>

#include "ameba_soc.h"
#include <device_lock.h>
#include "flash_api.h"
#include "rtl8721d_ota.h"
#include "socket_tcp_trx/gateway_diag.h"

#include "gw_ota.h"
#include "gw_prov.h"
#include "gw_prov_boot.h"
#include "gw_prov_config.h"
#include "gw_prov_ota.h"
#include "gw_prov_sdk.h"

#define BOOT_STACK_WORDS 1024
/* Above the OTA, listener and provisioning tasks (tskIDLE_PRIORITY + 1), so
 * that a busy one of them cannot starve the watchdog feeder; a hang of the
 * scheduler or of this task still resets the chip. */
#define BOOT_PRIORITY (tskIDLE_PRIORITY + 2)
#define BOOT_TICK_MS 1000u
/* Lets the :81 diag task ship the event and the LOG UART drain first. */
#define BOOT_EVENT_FLUSH_MS 1500u

static flash_t s_flash;
static SemaphoreHandle_t s_lock;          /* the record and the work buffer */
static uint8_t s_work[GW_BOOT_WORK_BUFFER];
static struct gw_boot_info s_info;        /* snapshot copies under a critical section */
static uint32_t s_running;
static volatile uint8_t s_wdt_on, s_wdt_stop;

/* ------------------------------------------------------------ flash */

static int span_ok(uint32_t addr, uint32_t len, int erase)
{
    uint32_t other = gw_boot_other(s_running);
    uint32_t other_end = other == GW_OTA_SLOT_A ? GW_OTA_SLOT_A_END : GW_OTA_SLOT_B_END;
    uint32_t reserved = gw_boot_backup_sector(s_running);

    if (!len)
        return 0;
    if (erase && (addr % GW_OTA_SECTOR || len != GW_OTA_SECTOR))
        return 0;
    if (addr >= other && addr < other_end && len <= other_end - addr)
        return 1;
    if (addr >= reserved && addr < reserved + GW_OTA_RESERVED_LEN &&
        len <= reserved + GW_OTA_RESERVED_LEN - addr)
        return 1;
    return 0;
}

static int boot_read(void *ctx, uint32_t addr, uint8_t *out, uint32_t len)
{
    int ok;

    (void)ctx;
    if (!out || !len || addr >= 0x200000u || len > 0x200000u - addr)
        return -1;
    device_mutex_lock(RT_DEV_LOCK_FLASH);
    ok = flash_stream_read(&s_flash, addr, len, out) == 1;
    device_mutex_unlock(RT_DEV_LOCK_FLASH);
    return ok ? 0 : -1;
}

static int boot_erase(void *ctx, uint32_t sector)
{
    (void)ctx;
    if (!span_ok(sector, GW_OTA_SECTOR, 1)) {
        printf("gw_boot: refused erase %x\n", (unsigned)sector);
        return -1;
    }
    device_mutex_lock(RT_DEV_LOCK_FLASH);
    flash_erase_sector(&s_flash, sector);
    device_mutex_unlock(RT_DEV_LOCK_FLASH);
    return 0;
}

static int boot_write(void *ctx, uint32_t addr, const uint8_t *data, uint32_t len)
{
    static const uint8_t zero[4] = { 0, 0, 0, 0 };
    int ok;

    (void)ctx;
    if (!data)
        return -1;
    /* The running slot's signature word may only be cleared, never set. */
    if (!(addr == s_running && len == 4u && memcmp(data, zero, 4) == 0) &&
        !span_ok(addr, len, 0)) {
        printf("gw_boot: refused write %x+%x\n", (unsigned)addr, (unsigned)len);
        return -1;
    }
    device_mutex_lock(RT_DEV_LOCK_FLASH);
    ok = flash_stream_write(&s_flash, addr, len, (uint8_t *)data) == 1;
    device_mutex_unlock(RT_DEV_LOCK_FLASH);
    return ok ? 0 : -1;
}

static const struct gw_boot_flash k_flash = { NULL, boot_read, boot_erase, boot_write };

/* ------------------------------------------------------------ watchdog */

static void watchdog_on(void)
{
    WDG_InitTypeDef init;
    u32 count = 0, divisor = 0;

    WDG_Scalar(GW_BOOT_WDT_MS, &count, &divisor);
    init.CountProcess = count;
    init.DivFacProcess = divisor;
    init.RstAllPERI = 1;   /* a watchdog reset resets every HS peripheral too */
    WDG_Init(&init);
    WDG_Cmd(ENABLE);
    s_wdt_on = 1;
    gateway_diag_event(GW_DIAG_WATCHDOG_ON, GW_BOOT_WDT_MS / 1000u);
    printf("gw_boot: watchdog on, %d s\n", (int)(GW_BOOT_WDT_MS / 1000u));
}

/* ------------------------------------------------------------ state */

static void snapshot(struct gw_boot_info *out)
{
    taskENTER_CRITICAL();
    *out = s_info;
    taskEXIT_CRITICAL();
}

static void publish(const struct gw_boot_info *in)
{
    taskENTER_CRITICAL();
    s_info = *in;
    taskEXIT_CRITICAL();
}

static void report(const struct gw_boot_info *info)
{
    static const enum gateway_diag_event events[GW_BOOT_STATE_COUNT] = {
        GW_DIAG_EVENT_COUNT,          /* starting */
        GW_DIAG_BOOT_UNMANAGED,
        GW_DIAG_BOOT_CONFIRMED,
        GW_DIAG_BOOT_PENDING,
        GW_DIAG_BOOT_NO_FALLBACK,
        GW_DIAG_BOOT_ROLLBACK,
    };
    char line[160];

    if (info->state < GW_BOOT_STATE_COUNT && events[info->state] != GW_DIAG_EVENT_COUNT)
        gateway_diag_event(events[info->state],
                           info->state == GW_BOOT_NO_FALLBACK ? (unsigned long)-info->error :
                                                                (unsigned long)info->boots);
    if (gw_boot_format(line, sizeof(line), info) > 0)
        printf("gw_boot: %s", line);
}

static void reset_now(const char *why)
{
    printf("gw_boot: %s, resetting\n", why);
    vTaskDelay(pdMS_TO_TICKS(BOOT_EVENT_FLUSH_MS));
    ota_platform_reset();
    for (;;)
        vTaskDelay(pdMS_TO_TICKS(1000));
}

static void decide(void)
{
    struct gw_boot_info info;

    s_running = ota_get_cur_index() == OTA_INDEX_1 ? GW_OTA_SLOT_A : GW_OTA_SLOT_B;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    gw_boot_start(&k_flash, s_running, s_work, sizeof(s_work), &info);
    xSemaphoreGive(s_lock);
    publish(&info);
    report(&info);
    if (info.legacy)
        printf("gw_boot: installed by an older writer, fallback recorded\n");
    if (info.rolled_back)
        gateway_diag_event(GW_DIAG_BOOT_ROLLED_BACK, 0);
    if (info.cut_hit) {
        /* Rollback interruption test: reset at once, without the event
         * flush delay, right after step cut_hit. Only the UART LOG line can
         * leave in time; the :81 event is queued for the record only. */
        gateway_diag_event(GW_DIAG_BOOT_CUT, info.cut_hit);
        printf("gw_boot: rollback test cut after step %d, resetting now\n", (int)info.cut_hit);
        ota_platform_reset();
        for (;;)
            vTaskDelay(pdMS_TO_TICKS(1000));
    }
    if (info.state == GW_BOOT_ROLLBACK)
        reset_now("rolled back to the previous image");
}

static void confirm(void)
{
    struct gw_boot_info info;
    int e;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    e = gw_boot_confirm(&k_flash, s_running);
    xSemaphoreGive(s_lock);
    snapshot(&info);
    if (e != GW_BOOT_OK) {
        /* Not confirmed: the trial goes on and ends in a reboot. */
        printf("gw_boot: confirm failed (%d)\n", e);
        return;
    }
    info.state = GW_BOOT_CONFIRMED;
    publish(&info);
    report(&info);
}

static void boot_task(void *arg)
{
    struct gw_boot_monitor monitor;

    (void)arg;
    decide();
    watchdog_on();
    gw_boot_monitor_init(&monitor, gw_now_ms());
    for (;;) {
        struct gw_boot_info info;
        int healthy = gw_prov_sta_ip() != 0 && gw_ota_listening();

        if (s_wdt_on && !s_wdt_stop)
            WDG_Refresh();
        snapshot(&info);
        switch (gw_boot_monitor_tick(&monitor, gw_now_ms(), info.state, info.test, healthy)) {
        case GW_BOOT_DO_CONFIRM:
            confirm();
            break;
        case GW_BOOT_DO_REBOOT:
            gateway_diag_event(GW_DIAG_BOOT_TRIAL_TIMEOUT, info.boots);
            reset_now(info.test ? "rollback test: trial boot ends unconfirmed" :
                                  "trial boot not confirmed in time");
            break;
        default:
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(BOOT_TICK_MS));
    }
}

/* ------------------------------------------------------------ API */

void gw_boot_begin(void)
{
    s_info.state = GW_BOOT_STARTING;
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock ||
        xTaskCreate(boot_task, "gw_boot", BOOT_STACK_WORDS, NULL, BOOT_PRIORITY, NULL) != pdPASS)
        printf("gw_boot: task create failed, no confirmation or watchdog\n");
}

int gw_boot_ota_allowed(void)
{
    struct gw_boot_info info;

    snapshot(&info);
    return gw_boot_is_final(info.state);
}

int gw_boot_version_text(char *out, size_t cap)
{
    struct gw_boot_info info;
    char digits[4];
    size_t n = 0, d = 0;
    unsigned v;
    const char *head;

    snapshot(&info);
    head = info.state == GW_BOOT_CONFIRMED || info.state == GW_BOOT_UNMANAGED ?
        "confirmed=1 boots=" : "confirmed=0 boots=";
    v = info.boots;
    do {
        digits[d++] = (char)('0' + v % 10u);
        v /= 10u;
    } while (v && d < sizeof(digits));
    if (!out || cap < strlen(head) + d + 1u)
        return -1;
    memcpy(out, head, strlen(head));
    n = strlen(head);
    while (d)
        out[n++] = digits[--d];
    out[n] = '\0';
    return (int)n;
}

int gw_boot_status_text(char *out, size_t cap)
{
    struct gw_boot_info info;

    snapshot(&info);
    return gw_boot_format(out, cap, &info);
}

int gw_boot_prepare(uint32_t running, uint32_t target, uint32_t image_len, int rollback_test,
                    unsigned cut)
{
    int e;

    if (!s_lock || running != s_running)
        return -1;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    e = gw_boot_prepare_install(&k_flash, running, target, image_len,
                                gw_boot_install_flags(rollback_test, cut), s_work, sizeof(s_work));
    xSemaphoreGive(s_lock);
    if (e != GW_BOOT_OK) {
        printf("gw_boot: install record failed (%d)\n", e);
        return -1;
    }
    printf("gw_boot: install recorded%s, cut after rollback step %d\n",
           rollback_test ? " (rollback test)" : "", (int)cut);
    return 0;
}

int gw_boot_arm_rollback_test(void)
{
    struct gw_boot_info info;
    int e;

    snapshot(&info);
    if (info.state != GW_BOOT_PENDING)
        return -1;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    e = gw_boot_arm_test(&k_flash, s_running);
    xSemaphoreGive(s_lock);
    if (e != GW_BOOT_OK)
        return -1;
    taskENTER_CRITICAL();
    s_info.test = 1;
    taskEXIT_CRITICAL();
    gateway_diag_event(GW_DIAG_BOOT_TEST_ARMED, info.boots);
    printf("gw_boot: rollback test armed\n");
    return 0;
}

int gw_boot_watchdog_test(void)
{
    if (!s_wdt_on)
        return -1;
    s_wdt_stop = 1;
    gateway_diag_event(GW_DIAG_WATCHDOG_TEST, GW_BOOT_WDT_MS / 1000u);
    printf("gw_boot: watchdog test, feeding stopped\n");
    return 0;
}
