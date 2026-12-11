#ifndef GW_PROV_BUTTON_H
#define GW_PROV_BUTTON_H

#include "gw_prov_fsm.h"

/*
 * Release-duration decoder for the single user button (sampled every 50 ms).
 * Classes on release, inclusive edges (gw_prov_config.h):
 *   GW_PROV_SHORT_MIN_MS..GW_PROV_SHORT_MAX_MS  -> GWE_BUTTON_SHORT (setup AP)
 *   GW_PROV_OTA_MIN_MS..GW_PROV_OTA_MAX_MS      -> GWE_BUTTON_OTA (LAN OTA, 4-6 s)
 *   >= GW_PROV_FORGET_HOLD_MS                   -> GWE_BUTTON_FORGET
 *   anything else                               -> GWE_TICK (ignored)
 * During the boot window a hold of FORCE_AP_HOLD_MS gives GWE_BUTTON_HOLD_BOOT3
 * while still held; otherwise GWE_BOOT_DONE resolves the window. A press that
 * overlaps the boot window never produces SHORT or OTA, but a hold of 10 s or more
 * still forgets on release (unless it was used for the emergency AP).
 */
struct gw_prov_button {
    uint32_t boot_at, press_at;
    uint8_t down, boot_done, initial_hold, forced, emergency;
    uint8_t consumed; /* 0 free, 1 no SHORT, 2 no action at all */
};

void gw_prov_button_init(struct gw_prov_button *button, uint32_t now_ms, int down);
/* One event per sample. GWE_TICK means no button action. */
enum gw_prov_event gw_prov_button_sample(struct gw_prov_button *button, uint32_t now_ms, int down);
/* Pure duration classifier used on release. */
enum gw_prov_event gw_prov_button_classify(uint32_t held_ms);
/* What releasing now would produce (GWE_TICK if nothing); for LED feedback. */
enum gw_prov_event gw_prov_button_pending(const struct gw_prov_button *button, uint32_t now_ms);

#endif
