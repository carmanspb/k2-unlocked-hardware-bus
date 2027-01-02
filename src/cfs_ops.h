// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
//
// This file may be distributed under the terms of the GNU General Public
// License version 3 or later.
//
// Part of K2 Unlocked Hardware Bus.
// Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

#ifndef K2_CFS_OPS_H
#define K2_CFS_OPS_H

#include "inventory.h"

/* These are wire contracts, not a scheduler.  The caller owns admission,
 * generation-scoped authorization and proven physical closure. */
enum cfs_wire_kind {
    CFS_SINGLE, CFS_DISCOVERY_COLLECTION, CFS_ASSIGN_COLLECTION,
    /* Loader transition has no verified ACK contract.  Its legacy reply
     * window was 50 ms; any response is diagnostic, never app-readiness. */
    CFS_OPTIONAL_REPLY
};
enum cfs_safety_scope {
    CFS_READ_ONLY, CFS_POLICY_MUTATION, CFS_PATH_MUTATION,
    CFS_TOPOLOGY_MUTATION, CFS_GLOBAL_MUTATION
};
enum cfs_reply_result {
    CFS_REPLY_UNRELATED, CFS_REPLY_MATCHED, CFS_REPLY_INVALID,
    CFS_REPLY_UNEXPECTED
};
enum {
    CFS_AUTO_ASSIGN = 0xa0, CFS_AUTO_DISCOVER = 0xa1, CFS_AUTO_QUERY = 0xa2,
    CFS_LOADER_TO_APP = 0x0b, CFS_ASSIGN_REPLY_MAX = 3
};
struct cfs_wire_op {
    uint8_t address, response_address, command, stage_or_phase, mask;
    uint8_t uid[K2_UID_SIZE];
    enum cfs_wire_kind kind;
    enum cfs_safety_scope safety;
    /* Legacy response ceiling, not an added sleep or a new admission rule.
     * Callers may provide shorter operation budgets (except collection
     * closure), after validating actual protocol evidence. */
    uint32_t max_response_ms;
    /* A0 permits one through this many identical correlated ACKs over
     * the full response collection. Readiness additionally requires A2. */
    uint8_t expected_replies;
    bool mutation, global_scope, verified_address_required;
    bool blocks_event_verification;
};

bool cfs_describe_frame(const struct k2_frame *request,
                        struct cfs_wire_op *op);
enum cfs_reply_result cfs_classify_reply(const struct cfs_wire_op *op,
                                        const struct k2_frame *frame,
                                        struct k2_identity *identity);

/* A recovery observation is deliberately narrower than a valid application
 * reply: an exact normal IDLE/PRINT state, no error or stall flag.  A
 * recognized state event is still visible while another request owns the
 * wire; it is never proof of recovery of that request. */
bool cfs_recovery_healthy(const struct cfs_wire_op *op,
                          const struct k2_frame *frame);
bool cfs_recovery_event(const struct k2_frame *frame);

/* Assignment is a separate stage fed by completed inventory evidence.  It
 * never writes the UART, waits, or authorizes itself.  In particular a global
 * app transition requires all previously identified units to be reconciled
 * from a *new* closed inventory scope before more mutations. */
enum cfs_assign_state {
    CFS_ASSIGN_READY, CFS_ASSIGN_A0_PENDING, CFS_ASSIGN_A2_PENDING,
    CFS_ASSIGN_GLOBAL_PENDING, CFS_ASSIGN_REINVENTORY,
    CFS_ASSIGN_COMPLETE, CFS_ASSIGN_FAILED
};
enum cfs_assign_action {
    CFS_ASSIGN_NONE, CFS_ASSIGN_TRANSMIT, CFS_ASSIGN_SCAN_AGAIN
};
struct cfs_known_address {
    bool valid;
    uint8_t uid[K2_UID_SIZE];
};
bool cfs_known_addresses_valid(const struct cfs_known_address *known);
struct cfs_assign_entry {
    bool valid, addressed, verified, assigned, loader_allocated;
    uint8_t discovery_order;
    struct k2_identity identity;
};
struct cfs_assignment {
    enum cfs_assign_state state;
    uint64_t epoch, inventory_generation, safety_generation;
    uint8_t target, cursor;
    bool global_transmitted, transition_required, topology_invalidated;
    struct cfs_assign_entry entries[K2_DEVICE_MAX];
    struct cfs_known_address known[K2_DEVICE_MAX];
    /* Closed applicable A2 negatives are candidate addresses, never
     * assertions that an unprobed address is empty. */
    uint8_t closed_not_observed;
};

/* 'closed_not_observed' is supplied by the physical owner only when the
 * A2 negative is attributable to a completed request with proven closure.
 * 'complete_inventory' proves the applicable A1 collection closed safely.
 * Incomplete/failed scans do not authorize any plan. */
bool cfs_assignment_init(struct cfs_assignment *plan,
                         const struct inventory *inventory,
                         const struct cfs_known_address *known,
                         uint64_t epoch, uint64_t inventory_generation,
                         uint64_t safety_generation,
                         uint8_t closed_not_observed, bool complete_inventory);

/* A caller must use a current, authoritative idle/no-homing/no-operation
 * safety token for each action, rechecking it at dequeue and TX.  'safe'
 * is an externally validated fact, not a client-provided bypass. */
enum cfs_assign_action cfs_assignment_next(struct cfs_assignment *plan,
                                           uint64_t epoch,
                                           uint64_t inventory_generation,
                                           uint64_t safety_generation,
                                           bool safe,
                                           struct k2_frame *request);

/* Feed terminal outcomes only after proven closure of the actual lease.
 * 'verified' is true for a strictly matched response; for A0 requires
 * independently closed duplicate reply collection.  For the global send,
 * verified means TX completed and remote response ambiguity resolved;
 * it does not mean the devices are in App mode. */
bool cfs_assignment_finish(struct cfs_assignment *plan,
                           bool verified, bool closure_proven,
                           const struct k2_identity *identity);

/* Reconcile a fresh, independently closed inventory after 0xFF.
 * No pre-transition A0 or A2 fact is reusable as current evidence. */
bool cfs_assignment_reconcile(struct cfs_assignment *plan,
                              const struct inventory *inventory,
                              uint64_t epoch, uint64_t inventory_generation,
                              uint64_t safety_generation,
                              uint8_t closed_not_observed,
                              bool complete_inventory);
void cfs_assignment_cancel(struct cfs_assignment *plan);

#endif
