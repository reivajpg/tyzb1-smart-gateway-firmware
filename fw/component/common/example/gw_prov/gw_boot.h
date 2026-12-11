#ifndef GW_BOOT_H
#define GW_BOOT_H

/*
 * TYZB1 boot confirmation, automatic rollback and hardware watchdog
 * (SDK glue for the pure gw_prov_boot.c; tyzb1-v1.0). See gw_prov_boot.h
 * for the bootloader rule, the record and the rollback ordering.
 *
 * gw_boot_begin() (from gw_prov_start(), before the OTA listener) starts the
 * "gw_boot" task. That task decides the boot first (count a trial boot, roll
 * back after GW_BOOT_MAX_TRIES), enables the watchdog, then once a second
 * feeds it and supervises the trial: confirm after GW_BOOT_STABLE_MS of STA IP
 * plus a bound :8080 listener, reboot when a trial boot has not confirmed
 * after GW_BOOT_TRIAL_MS. Every state change is a printf line on the LOG UART
 * and a boot_* event on :81.
 */
#include <stddef.h>
#include <stdint.h>

void gw_boot_begin(void);

/* 1 once the running image may install another one (confirmed, UART
 * flashed, or no fallback left); 0 while undecided or on trial. */
int gw_boot_ota_allowed(void);
/* "confirmed=0|1 boots=N" for /version (no newline); returns the length or -1. */
int gw_boot_version_text(char *out, size_t cap);
/* The full state line of gw_boot_format() for /boot and /ota/status. */
int gw_boot_status_text(char *out, size_t cap);

/* OTA writer hook (struct gw_ota_io.prepare): records the new image in
 * target and backs up the running image's first sector. cut: 0, or with
 * rollback_test the rollback step 1..5 after which the rolling-back boot
 * resets once (/ota?rollback_test=1&cut=K). 0 on success. */
int gw_boot_prepare(uint32_t running, uint32_t target, uint32_t image_len, int rollback_test,
                    unsigned cut);

/* POST /boot/rollback-test: a pending image will never confirm, so it
 * reboots after GW_BOOT_TEST_TRIAL_MS and rolls back after
 * GW_BOOT_MAX_TRIES boots. 0 if armed, -1 if the image is not pending. */
int gw_boot_arm_rollback_test(void);
/* POST /boot/watchdog-test: stop feeding the watchdog (reset in about
 * GW_BOOT_WDT_MS). 0 if the watchdog runs, -1 otherwise. */
int gw_boot_watchdog_test(void);

#endif
