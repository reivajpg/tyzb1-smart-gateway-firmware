#ifndef GW_PROV_SAVE_H
#define GW_PROV_SAVE_H

#include "gw_prov_record.h"

/* A single candidate remains owned by the save operation through join/commit. */
struct gw_prov_save_slot {
    struct gw_prov_record record;
    uint32_t next_id;
    uint32_t active_id;
    uint8_t active;
};

/* Caller serializes these operations (the SDK glue uses its task lock). */
int gw_prov_save_claim(struct gw_prov_save_slot *slot,
                       const struct gw_prov_record *record, uint32_t *id);
int gw_prov_save_matches(const struct gw_prov_save_slot *slot, uint32_t id);
int gw_prov_save_copy(const struct gw_prov_save_slot *slot, uint32_t id,
                      struct gw_prov_record *record);
int gw_prov_save_set_channel(struct gw_prov_save_slot *slot, uint32_t id,
                             uint8_t channel);
int gw_prov_save_release(struct gw_prov_save_slot *slot, uint32_t id);

#endif
