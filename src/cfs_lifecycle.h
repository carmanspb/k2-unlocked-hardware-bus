// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
//
// This file may be distributed under the terms of the GNU General Public
// License version 3 or later.
//
// Part of K2 Unlocked Hardware Bus.
// Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

#ifndef K2_CFS_LIFECYCLE_H
#define K2_CFS_LIFECYCLE_H
#include "cfs_ops.h"

/* Authority is derived by the daemon from a live authenticated Klipper
 * context, never accepted directly from an untrusted requester. The caller
 * must check its current revision at actual wire admission. */
struct cfs_lifecycle_context {
    uint64_t epoch, client_generation, cfs_generation, revision;
    uint64_t operation_epoch, path_epoch, identity_epoch;
    bool observe, discover, policy, assign;
    // Current idle/no active job scope required by global app transition.
    bool global_reclaim;
};
enum cfs_lifecycle_phase {
    CFS_LIFE_INVENTORY, CFS_LIFE_ADDRESSING, CFS_LIFE_REINVENTORY,
    CFS_LIFE_GATHERING, CFS_LIFE_SETTLED, CFS_LIFE_FAILED,
    CFS_LIFE_IDENTITY_CHANGED, CFS_LIFE_AUTHORITY_CANCELLED,
    CFS_LIFE_LOADER_BLOCKED, CFS_LIFE_EXPIRED
};
enum cfs_fact {
    CFS_FACT_UNKNOWN, CFS_FACT_PENDING, CFS_FACT_OBSERVED,
    CFS_FACT_FAILED, CFS_FACT_SKIPPED
};
enum cfs_task_kind {
    CFS_TASK_INVENTORY, CFS_TASK_ASSIGNMENT, CFS_TASK_POLICY,
    CFS_TASK_PRESENCE, CFS_TASK_HUB, CFS_TASK_CACHE
};

struct cfs_device_stage {
    bool wire_verified, driver_bound;
    struct k2_identity identity;
    uint64_t inventory_generation;
    enum cfs_fact policy, presence, hub, cache;
    uint8_t slot_mask, hub_mask, policy_attempts;
    struct k2_frame cache_reply;
    bool error_valid;
    uint8_t error_status;
};

struct cfs_lifecycle_task {
    enum cfs_task_kind kind;
    uint64_t id, epoch, inventory_generation, client_generation, cfs_generation;
    struct k2_frame request;
    struct cfs_wire_op wire;
    struct k2_operation inventory_op;
};

struct cfs_lifecycle {
    enum cfs_lifecycle_phase phase;
    uint64_t epoch, inventory_generation, client_generation, cfs_generation;
    uint64_t last_id, last_revision, admitted_revision, event_sequence;
    uint64_t admitted_operation_epoch, admitted_path_epoch, admitted_identity_epoch;
    bool policy_enabled, startup_metadata, prefer_device, assignment_active;
    bool reclaim_mode, global_started, retained_mode, mutation_started;
    uint8_t lost_mask, reassigned_mask;
    bool pending, admitted, malformed, got_reply;
    uint8_t target, closed_not_observed, response_count, next_device;
    struct cfs_known_address known[K2_DEVICE_MAX];
    struct inventory inventory;
    struct cfs_assignment assignment;
    struct cfs_device_stage devices[K2_DEVICE_MAX];
    struct cfs_lifecycle_task task;
    struct k2_frame first_reply;
    struct k2_identity response_identity;
};

/* Initial topology mutations and policy must be authorized independently.
 * Configuration target is 1–4; zero detected units is a result, not a config. */
bool cfs_lifecycle_init(struct cfs_lifecycle *life, uint8_t target,
                        const struct cfs_known_address *known,
                        const struct cfs_lifecycle_context *context,
                        uint64_t inventory_generation,
                        bool policy_enabled, bool startup_metadata);

/* Active-job transport reconnect: observe only the retained exact addresses,
 * never discover/assign or alter device policy; zero known is valid. */
bool cfs_lifecycle_retained_init(struct cfs_lifecycle *life,
                        const struct cfs_known_address *retained,
                        const struct cfs_lifecycle_context *context,
                        uint64_t inventory_generation);

/* Runtime recovery accepts only daemon-retained identities; the caller must
 * verify the host's lost mask against its authenticated retained map. */
bool cfs_lifecycle_reclaim_init(struct cfs_lifecycle *life,
                        const struct cfs_known_address *retained,
                        uint8_t lost_mask,
                        const struct cfs_lifecycle_context *context,
                        uint64_t inventory_generation);

/* Produce a single eligible work item, or false if waiting for a legal
 * resource/context or terminal. The returned task remains pending until
 * explicitly admitted. Reuse it rather than treating BUSY as a completion.
 * Driver binding/state reads can progress between discovery transactions. */
bool cfs_lifecycle_next(struct cfs_lifecycle *life,
                        const struct cfs_lifecycle_context *context,
                        struct cfs_lifecycle_task *task);
bool cfs_lifecycle_admit(struct cfs_lifecycle *life, uint64_t id,
                         const struct cfs_lifecycle_context *context);
enum cfs_reply_result cfs_lifecycle_observe(struct cfs_lifecycle *life,
                                             uint64_t id,
                                             const struct k2_frame *reply);
/* Complete the actual admitted lease only after physical closure. On-wire
 * timeout never implies a free address by itself. 'tx_complete' is used for
 * the broadcast that has no verified ACK contract. */
bool cfs_lifecycle_finish(struct cfs_lifecycle *life, uint64_t id,
                          const struct cfs_lifecycle_context *context,
                          enum probe_result outcome,
                          bool closure_proven, bool tx_complete);
/* Called by the reactor after the immutable overall topology cutoff.
 * Never release an admitted wire lease: finish its legal closure first.
 * An expired topology is not a ready device map. Unverified allocation or
 * global transition remains a transport-level protective fault. */
enum cfs_expiry_result {
    CFS_EXPIRY_ALREADY_TERMINAL, CFS_EXPIRY_WAIT_CLOSURE,
    CFS_EXPIRY_CLOSED, CFS_EXPIRY_UNCERTAIN
};
enum cfs_expiry_result cfs_lifecycle_expire(struct cfs_lifecycle *life);
void cfs_lifecycle_cancel(struct cfs_lifecycle *life);
bool cfs_lifecycle_terminal(const struct cfs_lifecycle *life);

#endif
