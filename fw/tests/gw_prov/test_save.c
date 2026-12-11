#include "gw_prov_save.h"

#include <stdio.h>
#include <string.h>

static unsigned checks;
static unsigned failures;

#define CHECK(expr) do { \
    ++checks; \
    if (!(expr)) { \
        ++failures; \
        printf("test_save.c:%d: %s\n", __LINE__, #expr); \
    } \
} while (0)

static void put_record(struct gw_prov_record *r, uint8_t name, uint8_t pass)
{
    memset(r, 0, sizeof(*r));
    r->ssid_len = 1;
    r->ssid[0] = name;
    r->pass_len = 1;
    r->pass[0] = pass;
}

static void lease_holds_one_candidate_until_commit(void)
{
    struct gw_prov_save_slot slot = { 0 };
    struct gw_prov_record first, second, joined, committed;
    uint32_t first_id = 0, second_id = 0;

    put_record(&first, 'A', 'a');
    put_record(&second, 'B', 'b');

    CHECK(gw_prov_save_claim(&slot, &first, &first_id));
    CHECK(first_id != 0 && gw_prov_save_matches(&slot, first_id));
    CHECK(gw_prov_save_copy(&slot, first_id, &joined));
    CHECK(joined.ssid[0] == 'A' && joined.pass[0] == 'a');

    /* A second HTTP submission cannot replace the record under test. */
    CHECK(!gw_prov_save_claim(&slot, &second, &second_id));
    CHECK(gw_prov_save_copy(&slot, first_id, &committed));
    CHECK(committed.ssid[0] == 'A' && committed.pass[0] == 'a');
    CHECK(gw_prov_save_set_channel(&slot, first_id, 11));
    CHECK(gw_prov_save_copy(&slot, first_id, &committed));
    CHECK(committed.ssid[0] == 'A' && committed.pass[0] == 'a' &&
          committed.channel_hint == 11);

    CHECK(gw_prov_save_release(&slot, first_id));
    CHECK(!gw_prov_save_matches(&slot, first_id));
    CHECK(!gw_prov_save_copy(&slot, first_id, &committed));
    CHECK(slot.record.ssid[0] == 0 && slot.record.pass[0] == 0);

    CHECK(gw_prov_save_claim(&slot, &second, &second_id));
    CHECK(second_id != 0 && second_id != first_id);
    CHECK(gw_prov_save_copy(&slot, second_id, &committed));
    CHECK(committed.ssid[0] == 'B' && committed.pass[0] == 'b');
    CHECK(gw_prov_save_release(&slot, second_id));
}

static void cancelled_queue_event_cannot_claim_a_new_candidate(void)
{
    struct gw_prov_save_slot slot = { 0 };
    struct gw_prov_record first, second, out;
    uint32_t stale_id = 0, current_id = 0;

    put_record(&first, 'A', 'a');
    put_record(&second, 'B', 'b');
    CHECK(gw_prov_save_claim(&slot, &first, &stale_id));
    CHECK(gw_prov_save_release(&slot, stale_id)); /* acknowledgement timeout */
    CHECK(gw_prov_save_claim(&slot, &second, &current_id));
    CHECK(stale_id != current_id);
    CHECK(!gw_prov_save_matches(&slot, stale_id));
    CHECK(!gw_prov_save_copy(&slot, stale_id, &out));
    CHECK(!gw_prov_save_set_channel(&slot, stale_id, 11));
    CHECK(gw_prov_save_copy(&slot, current_id, &out));
    CHECK(out.ssid[0] == 'B' && out.pass[0] == 'b' && out.channel_hint == 0);
    CHECK(!gw_prov_save_release(&slot, stale_id));
    CHECK(gw_prov_save_matches(&slot, current_id));
    CHECK(gw_prov_save_release(&slot, current_id));
}

static void identifiers_skip_zero_after_wrap(void)
{
    struct gw_prov_save_slot slot = { 0 };
    struct gw_prov_record record;
    uint32_t id = 0;

    put_record(&record, 'A', 'a');
    slot.next_id = UINT32_MAX;
    CHECK(gw_prov_save_claim(&slot, &record, &id));
    CHECK(id == 1 && gw_prov_save_matches(&slot, id));
    CHECK(gw_prov_save_release(&slot, id));
}

int main(void)
{
    lease_holds_one_candidate_until_commit();
    cancelled_queue_event_cannot_claim_a_new_candidate();
    identifiers_skip_zero_after_wrap();
    printf("save: 3 groups, %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}
