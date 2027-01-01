// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
//
// This file may be distributed under the terms of the GNU General Public
// License version 3 or later.
//
// Part of K2 Unlocked Hardware Bus.
// Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

#include "safety.h"
#include <string.h>

uint64_t k2_get_le(const uint8_t *p, unsigned n)
{
    uint64_t value=0;
    for (unsigned i=0;i<n;i++) value|=(uint64_t)p[i]<<(i*8);
    return value;
}

void k2_put_le(uint8_t *p,uint64_t value,unsigned n)
{
    for (unsigned i=0;i<n;i++) p[i]=(uint8_t)(value>>(i*8));
}

bool k2_context_decode(const struct ipc_packet *p, uint64_t generation,
                       uint64_t prior_revision, struct k2_context *out)
{
    if(p->size!=60) return false;
    struct k2_context c={
        .client_generation=k2_get_le(p->payload,8),
        .revision=k2_get_le(p->payload+8,8),
        .flags=(uint32_t)k2_get_le(p->payload+16,4),
        .motor_generation=k2_get_le(p->payload+20,8),
        .cfs_generation=k2_get_le(p->payload+28,8),
        .operation_epoch=k2_get_le(p->payload+36,8),
        .path_epoch=k2_get_le(p->payload+44,8),
        .identity_epoch=k2_get_le(p->payload+52,8),
    };
    if(c.client_generation!=generation || c.revision<=prior_revision ||
       c.flags&~UINT32_C(0x3ffff)) return false;
    if((c.flags&CTX_MOTOR_READY) && (!(c.flags&CTX_MOTOR_TERMINAL) || (c.flags&CTX_MOTOR_STARTUP))) return false;
    uint32_t release=c.flags&CTX_RELEASE_MASK;
    if(release&&(release&(release-1))) return false;
    if((c.flags&CTX_PAUSED) && !(c.flags&CTX_PRINTING)) return false;
    if((c.flags&CTX_RECLAIM_SAFE) &&
       (!(c.flags&(CTX_PAUSED|CTX_IDLE)) || (c.flags&CTX_HOMING))) return false;
    if ((c.flags&CTX_IDLE) && (c.flags&(CTX_PRINTING|CTX_HOMING|CTX_CFS_PATH)))
        return false;
    if ((c.flags&CTX_STRAP_HELD) && (c.flags&CTX_STRAP_RESTORED))
        return false;
    if ((c.flags&CTX_STRAP_HELD) && !(c.flags&CTX_MOTOR_STARTUP))
        return false;
    *out=c;
    return true;
}

bool k2_request_decode(const struct ipc_packet *p, struct k2_request *out)
{
    enum { PREFIX=37, BODY_MIN=4 };
    if(p->size<PREFIX+BODY_MIN || p->size>PREFIX+K2_FRAME_MAX-2)
        return false;
    const uint8_t *b=p->payload+PREFIX;
    size_t n=p->size-PREFIX;
    struct k2_request r={
        .token=k2_get_le(p->payload,8),
        .revision=k2_get_le(p->payload+8,8),
        .response_ms=(uint32_t)k2_get_le(p->payload+16,4),
        .attempts=p->payload[20], .flags=p->payload[21],
        .scope_address=p->payload[23], .scope_mask=p->payload[36],
    };
    memcpy(r.scope_uid,p->payload+24,K2_UID_SIZE);
    if (r.scope_address>4 || r.scope_mask>15 || p->payload[22] || !r.revision || !r.attempts ||
        r.attempts>3 || (r.flags&~63) ||
        b[1]<3 || (size_t)b[1]+1!=n)
        return false;
    if(!k2_build_frame(b[0],b[2],b[3],b+4,n-4,&r.frame))
        return false;
    *out=r;
    return true;
}

bool k2_context_allows(const struct k2_context *c, uint64_t owner_generation,
                       uint64_t revision, enum k2_safety_kind kind)
{
    if(c->client_generation!=owner_generation || !owner_generation ||
       c->revision!=revision || !revision || c->flags&CTX_SHUTDOWN)
        return false;
    uint32_t f=c->flags;
    switch(kind) {
    case SAFETY_OBSERVE: return true;
    case SAFETY_IDLE_MUTATE: return (f&CTX_IDLE) && (f&CTX_STARTUP_TERMINAL);
    case SAFETY_MOTOR_RUNTIME:
        return c->motor_generation && (f&CTX_STRAP_RESTORED) &&
               ((f&CTX_MOTOR_TERMINAL) || (f&CTX_MOTOR_STARTUP));
    case SAFETY_DRIVER_READY:
        return c->motor_generation && (f&CTX_STRAP_RESTORED) &&
               !(f&CTX_CFS_PATH) &&
               (((f&CTX_MOTOR_STARTUP) && (f&CTX_IDLE) &&
                 !(f&(CTX_PRINTING|CTX_HOMING))) ||
                ((f&CTX_MOTOR_READY) && (f&CTX_MOTOR_TERMINAL) && (f&CTX_HOMING) &&
                 !(f&CTX_MOTOR_STARTUP)));
    case SAFETY_MOTOR_SERVICE:
        return c->motor_generation && (f&CTX_STRAP_RESTORED) &&
               (f&CTX_IDLE) && (f&(CTX_MOTOR_STARTUP|CTX_MOTOR_TERMINAL)) &&
               !(f&(CTX_PRINTING|CTX_HOMING|CTX_CFS_PATH));
    case SAFETY_MOTOR_PROBE:
        return c->motor_generation && (f&CTX_MOTOR_STARTUP) &&
               (f&(CTX_STRAP_HELD|CTX_STRAP_RESTORED)) &&
               !(f&(CTX_PRINTING|CTX_HOMING|CTX_CFS_PATH));
    case SAFETY_MOTOR_STRAP:
        return c->motor_generation && (f&CTX_MOTOR_STARTUP) &&
               (f&CTX_STRAP_HELD) && !(f&(CTX_PRINTING|CTX_HOMING|CTX_CFS_PATH));
    case SAFETY_CFS_POLICY:
    case SAFETY_CFS_RECLAIM:
        return c->cfs_generation && (f&CTX_STRAP_RESTORED) &&
               !(f&CTX_HOMING) &&
               (((f&CTX_IDLE) && !(f&(CTX_PRINTING|CTX_CFS_PATH))) ||
                ((f&CTX_PAUSED) && (f&CTX_RECLAIM_SAFE)));
    case SAFETY_CFS_STOP:
        return c->cfs_generation && (f&CTX_STRAP_RESTORED) &&
               (f&CTX_RELEASE_MASK);
    case SAFETY_CFS_PATH:
        return c->cfs_generation && (f&CTX_CFS_PATH) && (f&CTX_STRAP_RESTORED);
    case SAFETY_RFID:
        return (f&CTX_SIDE_ELIGIBLE) && (f&CTX_STRAP_RESTORED);
    case SAFETY_DISCOVER:
        return (f&CTX_STRAP_RESTORED) && !(f&(CTX_PRINTING|CTX_HOMING|CTX_CFS_PATH));
    }
    return false;
}
