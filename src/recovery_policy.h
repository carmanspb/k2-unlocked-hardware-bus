// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
//
// This file may be distributed under the terms of the GNU General Public
// License version 3 or later.
//
// Part of K2 Unlocked Hardware Bus.
// Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

#ifndef K2_RECOVERY_POLICY_H
#define K2_RECOVERY_POLICY_H
#include <stdbool.h>
#include <stdint.h>

enum recovery_class {
    RECOVERY_NONE, RECOVERY_MOTOR_READ, RECOVERY_MOTOR_PROTECTION,
    RECOVERY_PERIODIC_PROTECTION, RECOVERY_BELT_READ, RECOVERY_SIDE_CACHE,
    RECOVERY_CFS_READ, RECOVERY_CFS_STATE, RECOVERY_CFS_IDENTITY,
    RECOVERY_CLASS_COUNT
};
enum recovery_flag {
    RECOVERY_PREVALID=1, RECOVERY_TRAILING_CRC=2, RECOVERY_FINITE_CHATTER=4
};
struct recovery_policy { uint8_t flags[RECOVERY_CLASS_COUNT]; uint64_t fingerprint; };
bool readiness_policy_load(const char *path,uint32_t *motor_xy_driver_ready_ms,uint32_t *cfs_topology_ready_ms);
bool recovery_policy_load(const char *path,struct recovery_policy *out);
static inline bool recovery_enabled(const struct recovery_policy *p,
                                    enum recovery_class c,enum recovery_flag f)
{
    return c>RECOVERY_NONE && c<RECOVERY_CLASS_COUNT && (p->flags[c]&f)!=0;
}
#endif
