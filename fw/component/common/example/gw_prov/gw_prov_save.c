#include "gw_prov_save.h"
#include "gw_secure.h"

int gw_prov_save_claim(struct gw_prov_save_slot *slot,
                       const struct gw_prov_record *record, uint32_t *id)
{
    uint32_t next;

    if (!slot || !record || !id || slot->active)
        return 0;
    next = slot->next_id + 1u;
    if (!next)
        next = 1u;
    slot->next_id = next;
    slot->active_id = next;
    slot->record = *record;
    slot->active = 1;
    *id = next;
    return 1;
}

int gw_prov_save_matches(const struct gw_prov_save_slot *slot, uint32_t id)
{
    return slot && slot->active && id && slot->active_id == id;
}

int gw_prov_save_copy(const struct gw_prov_save_slot *slot, uint32_t id,
                      struct gw_prov_record *record)
{
    if (!record || !gw_prov_save_matches(slot, id))
        return 0;
    *record = slot->record;
    return 1;
}

int gw_prov_save_set_channel(struct gw_prov_save_slot *slot, uint32_t id,
                             uint8_t channel)
{
    if (!gw_prov_save_matches(slot, id))
        return 0;
    slot->record.channel_hint = channel;
    return 1;
}

int gw_prov_save_release(struct gw_prov_save_slot *slot, uint32_t id)
{
    if (!gw_prov_save_matches(slot, id))
        return 0;
    gw_secure_zero(&slot->record, sizeof(slot->record));
    slot->active_id = 0;
    slot->active = 0;
    return 1;
}
