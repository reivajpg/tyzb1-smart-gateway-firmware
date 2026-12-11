#include "gw_prov_button.h"
#include "gw_prov_config.h"

#include <string.h>

void gw_prov_button_init(struct gw_prov_button *button, uint32_t now_ms, int down)
{
    memset(button, 0, sizeof(*button));
    button->boot_at = now_ms;
    button->press_at = now_ms;
    button->down = down != 0;
    button->initial_hold = button->down;
}

enum gw_prov_event gw_prov_button_classify(uint32_t held_ms)
{
    if (held_ms >= GW_PROV_FORGET_HOLD_MS)
        return GWE_BUTTON_FORGET;
    if (held_ms >= GW_PROV_OTA_MIN_MS && held_ms <= GW_PROV_OTA_MAX_MS)
        return GWE_BUTTON_OTA;
    if (held_ms >= GW_PROV_SHORT_MIN_MS && held_ms <= GW_PROV_SHORT_MAX_MS)
        return GWE_BUTTON_SHORT;
    return GWE_TICK;
}

static enum gw_prov_event release_action(const struct gw_prov_button *button, uint32_t held)
{
    enum gw_prov_event action = gw_prov_button_classify(held);

    if (!button->boot_done || button->consumed >= 2)
        return GWE_TICK;
    if (button->consumed && action != GWE_BUTTON_FORGET)
        return GWE_TICK;
    return action;
}

enum gw_prov_event gw_prov_button_pending(const struct gw_prov_button *button, uint32_t now_ms)
{
    if (!button || !button->down)
        return GWE_TICK;
    return release_action(button, now_ms - button->press_at);
}

enum gw_prov_event gw_prov_button_sample(struct gw_prov_button *button, uint32_t now_ms, int down)
{
    uint32_t since_boot = now_ms - button->boot_at;
    uint32_t held;

    down = down != 0;
    if (down && !button->down) {
        button->press_at = now_ms;
        button->down = 1;
        button->consumed = 0;
    }
    held = now_ms - button->press_at;
    if (!down && button->down) {
        enum gw_prov_event action = release_action(button, held);

        button->down = 0;
        button->initial_hold = 0;
        if (action != GWE_TICK)
            return action;
    }

    if (down && !button->forced && !button->boot_done &&
        held >= FORCE_AP_HOLD_MS && since_boot <= BOOT_BUTTON_WINDOW_MS) {
        button->forced = 1;
        button->boot_done = 1;
        button->consumed = 1;
        return GWE_BUTTON_HOLD_BOOT3;
    }
    if (GW_PROV_EMERGENCY_ENABLED && down && button->initial_hold && !button->emergency &&
        held >= GW_PROV_BOOT_EMERGENCY_HOLD_MS) {
        button->emergency = 1;
        button->boot_done = 1;
        button->consumed = 2;
        return GWE_BUTTON_HOLD_BOOT10;
    }
    /* Resolve the window even if the button is (stuck) down since power-up. */
    if (!button->boot_done && since_boot >= BOOT_BUTTON_WINDOW_MS) {
        button->boot_done = 1;
        /* A press that began during boot must not trigger SHORT. */
        button->consumed = button->down;
        return GWE_BOOT_DONE;
    }
    return GWE_TICK;
}
