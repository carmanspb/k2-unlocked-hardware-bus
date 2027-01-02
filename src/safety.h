// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
//
// This file may be distributed under the terms of the GNU General Public
// License version 3 or later.
//
// Part of K2 Unlocked Hardware Bus.
// Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

#ifndef K2_SAFETY_H
#define K2_SAFETY_H
#include "ipc.h"
#include "inventory.h"

enum k2_context_flag {
    CTX_IDLE = 1u << 0, CTX_PRINTING = 1u << 1,
    CTX_HOMING = 1u << 2, CTX_CFS_PATH = 1u << 3,
    CTX_MOTOR_STARTUP = 1u << 4, CTX_STRAP_HELD = 1u << 5,
    CTX_STRAP_RESTORED = 1u << 6, CTX_SIDE_ELIGIBLE = 1u << 7,
    CTX_STARTUP_TERMINAL = 1u << 8, CTX_SHUTDOWN = 1u << 9, CTX_PAUSED = 1u << 10, CTX_RECLAIM_SAFE = 1u << 11, CTX_RELEASE_MASK = 0xf000u, CTX_MOTOR_TERMINAL = 1u << 16, CTX_MOTOR_READY=1u<<17,
};
enum k2_request_flag { REQ_IDLE_ONLY=1, REQ_PRIORITY_HINT=2, REQ_COLLECTION=4, REQ_PERIODIC=8, REQ_EVENT_VERIFY=16, REQ_DRIVER_READY=32 };
enum k2_safety_kind {
    SAFETY_OBSERVE, SAFETY_IDLE_MUTATE, SAFETY_MOTOR_RUNTIME, SAFETY_DRIVER_READY,
    SAFETY_MOTOR_STRAP, SAFETY_MOTOR_PROBE, SAFETY_MOTOR_SERVICE, SAFETY_CFS_POLICY, SAFETY_CFS_RECLAIM, SAFETY_CFS_STOP, SAFETY_CFS_PATH, SAFETY_RFID, SAFETY_DISCOVER,
};
struct k2_context {
    uint64_t client_generation, revision, motor_generation, cfs_generation;
    uint64_t operation_epoch, path_epoch, identity_epoch;
    uint32_t flags;
};
struct k2_request {
    uint64_t token, revision;
    uint32_t response_ms;
    uint8_t attempts, flags, scope_address, scope_mask;
    uint8_t scope_uid[K2_UID_SIZE];
    struct k2_frame frame;
};
uint64_t k2_get_le(const uint8_t *p, unsigned n);
void k2_put_le(uint8_t *p, uint64_t value, unsigned n);
bool k2_context_decode(const struct ipc_packet *, uint64_t generation,
                       uint64_t prior_revision, struct k2_context *);
bool k2_request_decode(const struct ipc_packet *, struct k2_request *);
bool k2_context_allows(const struct k2_context *, uint64_t owner_generation,
                       uint64_t revision, enum k2_safety_kind kind);
#endif
