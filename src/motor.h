// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
//
// This file may be distributed under the terms of the GNU General Public
// License version 3 or later.
//
// Part of K2 Unlocked Hardware Bus.
// Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

#ifndef K2_MOTOR_WIRE_H
#define K2_MOTOR_WIRE_H

#include "protocol.h"

/* No physical transport lives in this adapter. Safer operation classification
 * precedes dispatch. The transport must separately validate model/identity,
 * current MCU/operation context, lease/closure and authorized client. */
enum k2_motor_action {
    MOTOR_READ, MOTOR_SERVICE_WRITE, MOTOR_PROTECTION,
    MOTOR_SAFETY_CONTROL, MOTOR_STARTUP_PROBE, MOTOR_WAKE,
    MOTOR_BELT_READ, MOTOR_BELT_WRITE, MOTOR_SIDE_CACHE_READ,
};
struct k2_motor_op {
    enum k2_motor_action action;
    uint8_t address, function, request_opcode, param_width;
    bool mutation, requires_idle, priority_allowed, silent, safe_retry;
    uint32_t max_response_ms;
    uint8_t max_attempts;
};
bool k2_motor_describe(const uint8_t *body, size_t n,
                       struct k2_motor_op *out);
bool k2_motor_request(const struct k2_motor_op *op, const uint8_t *body,
                      size_t n, struct k2_frame *out);
/* Distinguish unrelated traffic from a correlated malformed reply. The
 * consumer retains semantic value, calibration and motion decisions. */
enum k2_motor_reply_result {
    MOTOR_REPLY_UNRELATED, MOTOR_REPLY_MATCHED, MOTOR_REPLY_INVALID
};
enum k2_motor_reply_result k2_motor_classify_reply(
    const struct k2_motor_op *op, const struct k2_frame *frame);
bool k2_motor_reply_matches(const struct k2_motor_op *op,
                             const struct k2_frame *frame);
/* Wire-only predicates for policy-controlled same-lease recovery.
 * These do not authorize a lease, replay, or movement. */
bool k2_motor_recovery_healthy(const struct k2_motor_op *op,
                               const struct k2_frame *frame);
bool k2_motor_recovery_event(const struct k2_frame *frame);
/* A fully valid decoded driver observation, separate from wire ownership. */
enum k2_readiness { READINESS_INVALID, READINESS_PENDING, READINESS_READY };
enum k2_readiness k2_motor_driver_readiness(const struct k2_motor_op *,
                                            const struct k2_frame *);
bool k2_motor_qualified_chatter(const struct k2_frame *frame);
#endif
