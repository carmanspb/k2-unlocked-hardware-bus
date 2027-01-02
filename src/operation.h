// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
//
// This file may be distributed under the terms of the GNU General Public
// License version 3 or later.
//
// Part of K2 Unlocked Hardware Bus.
// Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

#ifndef K2_OPERATION_H
#define K2_OPERATION_H
#include "cfs_ops.h"
#include "motor.h"
#include "safety.h"
#include "recovery_policy.h"

enum k2_family { FAMILY_MOTOR, FAMILY_CFS };
enum k2_response { RESPONSE_SINGLE, RESPONSE_COLLECTION, RESPONSE_SILENT,
                   RESPONSE_OPTIONAL };
struct k2_work {
    enum k2_family family;
    enum k2_response response;
    enum k2_safety_kind safety;
    bool critical, mutation, retry_safe, blocks_event_verification;
    enum recovery_class recovery_class;
    /* Absolute cutoff assigned once by daemon, never by client. */
    uint64_t readiness_deadline;
    struct k2_request request;
    union { struct k2_motor_op motor; struct cfs_wire_op cfs; } device;
};
bool k2_work_describe(const struct k2_request *, struct k2_work *);
enum cfs_reply_result k2_work_match(const struct k2_work *,
                                    const struct k2_frame *);
/* Adapter-owned eligibility and observations, not transport policy. */
enum k2_readiness k2_work_readiness(const struct k2_work *,const struct k2_frame *);
bool k2_work_recovery_healthy(const struct k2_work *,const struct k2_frame *);
bool k2_work_recovery_scope(const struct k2_work *,const struct k2_context *,const struct k2_context *);
bool k2_work_recovery_identity(const struct k2_work *,const struct k2_frame *,
                               uint8_t,const struct k2_identity *);
enum recovery_foreign { RECOVERY_FOREIGN_UNKNOWN, RECOVERY_FOREIGN_CHATTER,
                        RECOVERY_FOREIGN_EVENT };
enum recovery_foreign k2_recovery_foreign(const struct k2_frame *);
#endif
