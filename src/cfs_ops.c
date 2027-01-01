// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
//
// This file may be distributed under the terms of the GNU General Public
// License version 3 or later.
//
// Part of K2 Unlocked Hardware Bus.
// Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

#include "cfs_ops.h"
#include <string.h>

enum {
    RFID_RECORDS = 0x02, RFID_REMAINING = 0x03, TRACKING = 0x04,
    BUFFER = 0x05, SLOT_MASK = 0x08, BOX_STATE = 0x0a,
    RFID_CONTROL = 0x0d, ENCODER = 0x0e, LOAD = 0x10, UNLOAD = 0x11,
    SLOT_LIMIT = 0x0f
};

static bool uid_nonzero(const uint8_t *uid)
{
    uint8_t bits = 0;
    for (size_t i = 0; i < K2_UID_SIZE; ++i) bits |= uid[i];
    return bits != 0;
}

static bool uid_equal(const uint8_t *a, const uint8_t *b)
{
    return memcmp(a, b, K2_UID_SIZE) == 0;
}

static bool box_address(uint8_t addr)
{
    return addr >= 1 && addr <= K2_DEVICE_MAX;
}

static bool single_slot(uint8_t mask)
{
    return mask == 1 || mask == 2 || mask == 4 || mask == 8;
}

static void set_scope(struct cfs_wire_op *op, enum cfs_safety_scope safety)
{
    op->safety = safety;
    op->mutation = safety != CFS_READ_ONLY;
    op->global_scope = safety == CFS_GLOBAL_MUTATION;
}

bool cfs_describe_frame(const struct k2_frame *f, struct cfs_wire_op *op)
{
    if (!f || !op || !k2_frame_valid(f)) return false;
    const uint8_t a = f->bytes[1], h = f->bytes[3], cmd = f->bytes[4];
    const size_t n = (size_t)f->len - 6;
    const uint8_t *p = f->bytes + 5;
    *op = (struct cfs_wire_op){
        .address = a, .response_address = a, .command = cmd,
        .kind = CFS_SINGLE, .safety = CFS_READ_ONLY,
        .max_response_ms = 1000, .expected_replies = 1
    };
    if (h == 0) {
        switch (cmd) {
        case CFS_AUTO_QUERY:
            if (!box_address(a) || n) return false;
            op->max_response_ms = 500;
            return true;
        case CFS_AUTO_DISCOVER:
            if (a != 0xfe || n != 2 || p[0] != 0xfe || p[1] != 0xfe)
                return false;
            op->kind = CFS_DISCOVERY_COLLECTION;
            op->expected_replies = 0; /* Count not known before closure. */
            op->max_response_ms = 2000;
            return true;
        case CFS_AUTO_ASSIGN:
            if (a != 0xfe || n != 1 + K2_UID_SIZE ||
                !box_address(p[0]) || !uid_nonzero(p + 1)) return false;
            op->response_address = p[0];
            memcpy(op->uid, p + 1, K2_UID_SIZE);
            op->kind = CFS_ASSIGN_COLLECTION;
            op->expected_replies = CFS_ASSIGN_REPLY_MAX;
            op->max_response_ms = 500;
            set_scope(op, CFS_TOPOLOGY_MUTATION);
            return true;
        case CFS_LOADER_TO_APP:
            if (a != 0xff || n != 1 || p[0] != 1) return false;
            op->kind = CFS_OPTIONAL_REPLY;
            op->expected_replies = 0;
            op->max_response_ms = 50;
            set_scope(op, CFS_GLOBAL_MUTATION);
            return true;
        default: return false;
        }
    }
    if (h != 0xff || !box_address(a)) return false;
    op->verified_address_required = true;
    switch (cmd) {
    case RFID_RECORDS: case RFID_REMAINING:
        if (n != 1 || p[0] > SLOT_LIMIT) return false;
        op->mask = p[0];
        return true;
    case TRACKING:
        if (n != 2 || !((p[0] == 0 && p[1] == 1) ||
                        (single_slot(p[0]) && p[1] == 0))) return false;
        op->mask = p[0];
        set_scope(op, CFS_PATH_MUTATION);
        return true;
    case BUFFER: case BOX_STATE:
        return n == 0;
    case SLOT_MASK:
        if (n != 1 || p[0] > 1) return false;
        op->stage_or_phase = p[0];
        return true;
    case ENCODER:
        return n == 1 && p[0] == 1;
    case RFID_CONTROL:
        if (n != 2 || p[0] > SLOT_LIMIT) return false;
        op->mask = p[0]; op->stage_or_phase = p[1];
        if (p[1] <= 1 && p[0] == 0) {
            set_scope(op, CFS_POLICY_MUTATION);
            return true;
        }
        if (p[1] == 2) {
            uint32_t slots = 0;
            for (unsigned i = 0; i < 4; ++i)
                slots += (p[0] >> i) & 1u;
            op->max_response_ms = slots ? slots * UINT32_C(190000) : 1000;
            op->blocks_event_verification = slots != 0;
            set_scope(op, CFS_PATH_MUTATION);
            return true;
        }
        return false;
    case LOAD:
        if (n != 3 || !single_slot(p[0])) return false;
        op->mask = p[0]; op->stage_or_phase = p[1];
        switch (p[1]) {
        case 0: op->max_response_ms = 45000; op->blocks_event_verification=true; break;
        case 4: case 5: break;
        case 6: op->max_response_ms = 5000; op->blocks_event_verification=true; break;
        case 7: op->max_response_ms = 2000; op->blocks_event_verification=true; break;
        default: return false;
        }
        if (p[2] != (p[1] == 7 ? 3 : 0)) return false;
        set_scope(op, CFS_PATH_MUTATION);
        return true;
    case UNLOAD:
        if (n != 2) return false;
        op->mask = p[0]; op->stage_or_phase = p[1];
        if (p[1] == 0 && p[0] == 0)
            op->max_response_ms = 7000;
        else if (p[1] == 1 && single_slot(p[0]))
            op->max_response_ms = 45000;
        else return false;
        op->blocks_event_verification=true;
        set_scope(op, CFS_PATH_MUTATION);
        return true;
    default: return false;
    }
}

static bool one_of(uint8_t value, const uint8_t *set, size_t count)
{
    for (size_t i = 0; i < count; ++i)
        if (value == set[i]) return true;
    return false;
}

#define IN_SET(v, ...) one_of((v), (const uint8_t[]){__VA_ARGS__}, \
                              sizeof((const uint8_t[]){__VA_ARGS__}))
static bool query_status(uint8_t status)
{
    return status <= 2;
}

static bool path_reply(const struct cfs_wire_op *op, uint8_t status, size_t n)
{
    uint8_t phase = op->stage_or_phase;
    if (op->command == LOAD) {
        switch (phase) {
        case 0:
            if (!IN_SET(status, 0,1,2,3,5,8,9,0x14,0x17,0x19,0x1a))
                return false;
            return status == 1 ? n <= 1 : status == 2 ? n == 0 : n == 1;
        case 4:
            return query_status(status) && n == 0;
        case 5:
            if (!IN_SET(status, 0,1,2,0x0a,0x0b,0x0c)) return false;
            return status == 1 || status == 2 ? n == 0 : n == 4;
        case 6:
            return IN_SET(status, 0,1,2,6,0x0d) && n == 0;
        case 7:
            return IN_SET(status, 0,1,2,0x0e) && n == 0;
        default: return false;
        }
    }
    if (op->command == UNLOAD && phase == 0)
        return IN_SET(status, 0,1,2,3,0x13,0x16,0x18) && n == 0;
    return IN_SET(status, 0,1,2,3,0x14,0x16,0x17,0x18,0x19,0x1a) && n == 0;
}

/* The legacy host decodes the actual fixed 40-character records.  Preserve
 * empty/busy/unknown and unknown material identity; do not impose catalog
 * membership or fabricate tag metadata on the transport. */
static bool records_shape(const uint8_t *p, size_t n)
{
    unsigned slots = 0;
    for (size_t i = 0; i < n; ++i)
        if (p[i] > 0x7f) return false;
    size_t start = 0;
    while (start < n) {
        size_t end = start;
        while (end < n && p[end] != ';') ++end;
        if (end != start) {
            if (end - start < 2 || p[start] < 'A' || p[start] > 'D' ||
                p[start + 1] != ':') return false;
            unsigned bit = 1u << (p[start] - 'A');
            if (slots & bit) return false;
            slots |= bit;
        }
        start = end + 1;
    }
    return true;
}

static bool app_reply(const struct cfs_wire_op *op, const struct k2_frame *f)
{
    size_t n = (size_t)f->len - 6;
    const uint8_t status = f->bytes[3], *p = f->bytes + 5;
    if (op->command == BOX_STATE) {
        struct k2_operation probe = {.op = K2_CFS_STATE,
                                     .address = op->address};
        return k2_state_decode(&probe, f);
    }
    switch (op->command) {
    case RFID_RECORDS:
        return query_status(status) &&
            (status == 0 ? records_shape(p, n) : n == 0);
    case RFID_REMAINING:
        return query_status(status) && (status == 0 ? n == 4 : n == 0);
    case TRACKING:
        return status <= 3 && n == 0;
    case BUFFER: case SLOT_MASK:
        if (!query_status(status) || (status == 0 ? n != 1 : n != 0))
            return false;
        return status != 0 || op->command != SLOT_MASK || p[0] <= SLOT_LIMIT;
    case ENCODER:
        return query_status(status) && (status == 0 ? n == 4 : n == 0);
    case RFID_CONTROL:
        if (op->stage_or_phase == 2) return path_reply(op, status, n);
        return query_status(status) && n == 0;
    case LOAD: case UNLOAD:
        return path_reply(op, status, n);
    default: return false;
    }
}

enum cfs_reply_result cfs_classify_reply(const struct cfs_wire_op *op,
                                        const struct k2_frame *f,
                                        struct k2_identity *identity)
{
    if (!op || !f || f->len < 5 || f->len > K2_FRAME_MAX ||
        f->bytes[4] != op->command) return CFS_REPLY_UNRELATED;
    /* 0xff transition is not a device-state reply. Keep a received frame
     * visible even if its possible sender cannot presently be verified. */
    if (op->kind == CFS_OPTIONAL_REPLY)
        return k2_frame_valid(f) ? CFS_REPLY_UNEXPECTED : CFS_REPLY_INVALID;
    if (f->bytes[1] != op->response_address) return CFS_REPLY_UNRELATED;
    if (!k2_frame_valid(f)) return CFS_REPLY_INVALID;
    switch (op->command) {
    case CFS_AUTO_ASSIGN: case CFS_AUTO_DISCOVER: case CFS_AUTO_QUERY: {
        struct k2_identity found;
        if (f->len != 20 || f->bytes[3] != 0 ||
            f->bytes[5] != 1 || f->bytes[6] > 1 ||
            !uid_nonzero(f->bytes + 7)) return CFS_REPLY_INVALID;
        found.mode = f->bytes[6];
        memcpy(found.uid, f->bytes + 7, K2_UID_SIZE);
        if (op->command == CFS_AUTO_ASSIGN &&
            !uid_equal(found.uid, op->uid)) return CFS_REPLY_INVALID;
        if (identity) *identity = found;
        return CFS_REPLY_MATCHED;
    }
    default:
        return app_reply(op, f) ? CFS_REPLY_MATCHED : CFS_REPLY_INVALID;
    }
}

/* More than one occupied downstream lane is the legacy Klipper
 * path-conflict condition, even when the firmware reports status OK. */
static bool downstream_conflict(const struct k2_frame *f)
{
    const uint8_t mask = f->bytes[9] & SLOT_LIMIT;
    return mask && !single_slot(mask);
}

bool cfs_recovery_healthy(const struct cfs_wire_op *op,
                          const struct k2_frame *f)
{
    return op && f && op->command == BOX_STATE &&
           op->kind == CFS_SINGLE && !op->mutation &&
           op->safety == CFS_READ_ONLY &&
           box_address(op->address) &&
           op->response_address == op->address &&
           f->len == 12 && f->bytes[3] == 0 &&
           !(f->bytes[7] & 0x80) && !downstream_conflict(f) &&
           (f->bytes[8] == 0 || f->bytes[8] == 2) &&
           cfs_classify_reply(op, f, NULL) == CFS_REPLY_MATCHED;
}

bool cfs_recovery_event(const struct k2_frame *f)
{
    if (!f || f->len < 6 || !box_address(f->bytes[1]) ||
        f->bytes[4] != BOX_STATE)
        return false;
    struct k2_operation probe = {
        .op = K2_CFS_STATE, .address = f->bytes[1]
    };
    if (!k2_state_decode(&probe, f)) return false;
    return f->bytes[3] != 0 ||
           (f->len == 12 &&
            ((f->bytes[7] & 0x80) || f->bytes[8] == 4 ||
             downstream_conflict(f)));
}

static size_t assigned_count(const struct cfs_assignment *plan)
{
    size_t count = 0;
    for (size_t i = 0; i < K2_DEVICE_MAX; ++i) count += plan->entries[i].valid;
    return count;
}

static bool has_identity(const struct cfs_assignment *plan,
                         const uint8_t *uid)
{
    for (size_t i = 0; i < K2_DEVICE_MAX; ++i)
        if (plan->entries[i].valid && uid_equal(plan->entries[i].identity.uid, uid))
            return true;
    return false;
}

bool cfs_known_addresses_valid(const struct cfs_known_address *known)
{
    if(!known) return true;
    for(size_t i=0;i<K2_DEVICE_MAX;++i) {
        if(!known[i].valid) {
            if(uid_nonzero(known[i].uid)) return false;
            continue;
        }
        if(!uid_nonzero(known[i].uid)) return false;
        for(size_t j=0;j<i;++j)
            if(known[j].valid && uid_equal(known[j].uid,known[i].uid))
                return false;
    }
    return true;
}

static int vacant_address(const struct cfs_assignment *plan, const uint8_t *uid)
{
    for (size_t i = 0; i < K2_DEVICE_MAX; ++i)
        if (!plan->entries[i].valid &&
            (plan->closed_not_observed & (1u << i)) &&
            plan->known[i].valid && uid_equal(plan->known[i].uid, uid))
            return (int)i;
    for (size_t i = 0; i < K2_DEVICE_MAX; ++i)
        if (!plan->entries[i].valid && (plan->closed_not_observed & (1u << i)))
            return (int)i;
    return -1;
}

static bool import_inventory(struct cfs_assignment *plan,
                             const struct inventory *inv,
                             uint8_t closed_not_observed)
{
    if (!inv || inv->phase != INV_COMPLETE || inv->overflow || inv->conflict ||
        inv->target != plan->target || inv->count > K2_DEVICE_MAX ||
        (closed_not_observed & (uint8_t)~SLOT_LIMIT)) return false;
    plan->closed_not_observed = closed_not_observed;
    for (size_t i = 0; i < K2_DEVICE_MAX; ++i) {
        enum inv_status state = inv->addressed[i].status;
        if (closed_not_observed & (1u << i)) {
            if (state != INV_NOT_OBSERVED) return false;
        }
        if (state != INV_VERIFIED && state != INV_LOADER) continue;
        struct k2_identity id = inv->addressed[i].identity;
        if (!uid_nonzero(id.uid) || has_identity(plan, id.uid) ||
            id.mode != (state == INV_LOADER)) return false;
        plan->entries[i] = (struct cfs_assign_entry){
            .valid = true, .addressed = true, .verified = state == INV_VERIFIED,
            .identity = id
        };
        if (id.mode) plan->transition_required = true;
    }
    if (assigned_count(plan) + inv->count > plan->target) return false;
    for (size_t i = 0; i < inv->count; ++i) {
        struct k2_identity id = inv->unassigned[i];
        if (!uid_nonzero(id.uid) || id.mode > 1 || has_identity(plan, id.uid))
            return false;
        int address = vacant_address(plan, id.uid);
        if (address < 0) return false;
        plan->entries[address] = (struct cfs_assign_entry){
            .valid = true, .identity = id, .discovery_order = (uint8_t)(i + 1)
        };
        if (id.mode) plan->transition_required = true;
    }
    return true;
}

bool cfs_assignment_init(struct cfs_assignment *plan,
                         const struct inventory *inv,
                         const struct cfs_known_address *known,
                         uint64_t epoch, uint64_t inv_generation,
                         uint64_t safety_generation,
                         uint8_t closed_not_observed, bool complete_inventory)
{
    if (!plan) return false;
    *plan = (struct cfs_assignment){.state = CFS_ASSIGN_FAILED};
    if (!inv || !complete_inventory || !epoch || !inv_generation ||
        !safety_generation || inv->target < 1 || inv->target > K2_DEVICE_MAX ||
        !cfs_known_addresses_valid(known))
        return false;
    plan->epoch = epoch;
    plan->inventory_generation = inv_generation;
    plan->safety_generation = safety_generation;
    plan->target = inv->target;
    if (known) memcpy(plan->known, known, sizeof(plan->known));
    if (!import_inventory(plan, inv, closed_not_observed)) return false;
    plan->state = CFS_ASSIGN_READY;
    return true;
}

static bool live_context(const struct cfs_assignment *plan, uint64_t epoch,
                         uint64_t generation, uint64_t safety_generation, bool safe)
{
    return safe && epoch == plan->epoch && generation == plan->inventory_generation
        && safety_generation == plan->safety_generation;
}

enum cfs_assign_action cfs_assignment_next(struct cfs_assignment *plan,
                                           uint64_t epoch,
                                           uint64_t generation,
                                           uint64_t safety_generation,
                                           bool safe,
                                           struct k2_frame *request)
{
    if (!plan || !request) return CFS_ASSIGN_NONE;
    if (plan->state == CFS_ASSIGN_REINVENTORY) {
        if (!safe || epoch != plan->epoch ||
            safety_generation != plan->safety_generation) {
            cfs_assignment_cancel(plan);
            return CFS_ASSIGN_NONE;
        }
        return CFS_ASSIGN_SCAN_AGAIN;
    }
    if (plan->state != CFS_ASSIGN_READY) return CFS_ASSIGN_NONE;
    if (!live_context(plan, epoch, generation, safety_generation, safe)) {
        plan->state = CFS_ASSIGN_FAILED;
        return CFS_ASSIGN_NONE;
    }
    /* Before a global transition assign every selected unaddressed loader.
     * App-mode identities wait until verified fresh inventory. Retain
     * arrival order for new devices. Exact closed loader A0 proves allocation,
     * not app readiness: stock loader may not answer A2 until 0xff. */
    size_t next = K2_DEVICE_MAX;
    for (size_t i = 0; i < K2_DEVICE_MAX; ++i) {
        const struct cfs_assign_entry *e = &plan->entries[i];
        if (!e->valid || e->verified ||
            (plan->transition_required && !e->identity.mode)) continue;
        if (e->identity.mode && (e->addressed || e->loader_allocated)) continue;
        if (e->assigned) {
            next = i;
            break;
        }
        if (next == K2_DEVICE_MAX ||
            e->discovery_order < plan->entries[next].discovery_order)
            next = i;
    }
    if (next < K2_DEVICE_MAX) {
        const struct cfs_assign_entry *e = &plan->entries[next];
        plan->cursor = (uint8_t)next;
        uint8_t address = (uint8_t)(next + 1);
        if (!e->addressed && !e->assigned) {
            uint8_t payload[1 + K2_UID_SIZE] = {address};
            memcpy(payload + 1, e->identity.uid, K2_UID_SIZE);
            if (k2_build_frame(0xfe, 0, CFS_AUTO_ASSIGN, payload,
                               sizeof(payload), request)) {
                plan->state = CFS_ASSIGN_A0_PENDING;
                return CFS_ASSIGN_TRANSMIT;
            }
        } else if (e->assigned &&
                   k2_build_frame(address, 0, CFS_AUTO_QUERY, NULL, 0, request)) {
            plan->state = CFS_ASSIGN_A2_PENDING;
            return CFS_ASSIGN_TRANSMIT;
        }
        plan->state = CFS_ASSIGN_FAILED;
        return CFS_ASSIGN_NONE;
    }
    if (plan->transition_required && !plan->global_transmitted) {
        static const uint8_t payload = 1;
        if (!k2_build_frame(0xff, 0, CFS_LOADER_TO_APP, &payload, 1, request)) {
            plan->state = CFS_ASSIGN_FAILED;
            return CFS_ASSIGN_NONE;
        }
        plan->topology_invalidated = true;
        for (size_t i = 0; i < K2_DEVICE_MAX; ++i)
            plan->entries[i].verified = false;
        plan->state = CFS_ASSIGN_GLOBAL_PENDING;
        return CFS_ASSIGN_TRANSMIT;
    }
    for (size_t i = 0; i < K2_DEVICE_MAX; ++i)
        if (plan->entries[i].valid && !plan->entries[i].verified) {
            plan->state = CFS_ASSIGN_FAILED;
            return CFS_ASSIGN_NONE;
        }
    plan->state = CFS_ASSIGN_COMPLETE;
    return CFS_ASSIGN_NONE;
}

bool cfs_assignment_finish(struct cfs_assignment *plan,
                           bool verified, bool closure_proven,
                           const struct k2_identity *identity)
{
    if (!plan) return false;
    if (plan->state != CFS_ASSIGN_A0_PENDING &&
        plan->state != CFS_ASSIGN_A2_PENDING &&
        plan->state != CFS_ASSIGN_GLOBAL_PENDING) return false;
    if (!verified || !closure_proven) {
        plan->state = CFS_ASSIGN_FAILED;
        return false;
    }
    if (plan->state == CFS_ASSIGN_GLOBAL_PENDING) {
        plan->global_transmitted = true;
        plan->state = CFS_ASSIGN_REINVENTORY;
        return true;
    }
    struct cfs_assign_entry *entry = &plan->entries[plan->cursor];
    if (!identity || identity->mode > 1 ||
        !uid_equal(identity->uid, entry->identity.uid) ||
        identity->mode != entry->identity.mode) {
        plan->state = CFS_ASSIGN_FAILED;
        return false;
    }
    if (plan->state == CFS_ASSIGN_A0_PENDING) {
        if (identity->mode) {
            /* A loader ACK grants only the planned allocation fact. No
             * A2 response is assumed, no app capability is established.
             * The global transition and fresh inventory remain mandatory. */
            entry->loader_allocated = true;
        } else {
            entry->assigned = true;
        }
        plan->state = CFS_ASSIGN_READY;
        return true;
    }
    entry->addressed = true;
    entry->assigned = false;
    entry->verified = identity->mode == 0;
    plan->state = CFS_ASSIGN_READY;
    return true;
}

bool cfs_assignment_reconcile(struct cfs_assignment *plan,
                              const struct inventory *inv,
                              uint64_t epoch, uint64_t generation,
                              uint64_t safety_generation,
                              uint8_t closed_not_observed,
                              bool complete_inventory)
{
    if (!plan || plan->state != CFS_ASSIGN_REINVENTORY) return false;
    if (!complete_inventory || epoch != plan->epoch ||
        generation <= plan->inventory_generation ||
        safety_generation != plan->safety_generation) {
        plan->state = CFS_ASSIGN_FAILED;
        return false;
    }
    /* Reuse planned UID reservations, not its prior wire observations. */
    struct cfs_assignment fresh = {
        .state = CFS_ASSIGN_READY, .target = plan->target, .epoch = epoch,
        .inventory_generation = generation, .safety_generation = safety_generation,
        .global_transmitted = true, .topology_invalidated = true
    };
    memcpy(fresh.known, plan->known, sizeof(fresh.known));
    for (size_t i = 0; i < K2_DEVICE_MAX; ++i)
        if (plan->entries[i].valid) {
            fresh.known[i].valid = true;
            memcpy(fresh.known[i].uid, plan->entries[i].identity.uid, K2_UID_SIZE);
        }
    if (!import_inventory(&fresh, inv, closed_not_observed) ||
        fresh.transition_required || assigned_count(&fresh) != assigned_count(plan)) {
        plan->state = CFS_ASSIGN_FAILED;
        return false;
    }
    /* The broadcast affected every previous addressed identity. Require each
     * UID in its original planned slot, even if currently unaddressed. Do
     * not adopt a replacement or use an A0 before verifying fresh inventory. */
    for (size_t i = 0; i < K2_DEVICE_MAX; ++i) {
        const struct cfs_assign_entry *old = &plan->entries[i], *next = &fresh.entries[i];
        if (old->valid != next->valid ||
            (old->valid && !uid_equal(old->identity.uid, next->identity.uid))) {
            plan->state = CFS_ASSIGN_FAILED;
            return false;
        }
    }
    *plan = fresh;
    return true;
}

void cfs_assignment_cancel(struct cfs_assignment *plan)
{
    if (plan) plan->state = CFS_ASSIGN_FAILED;
}
