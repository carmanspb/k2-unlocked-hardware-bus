// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
//
// This file may be distributed under the terms of the GNU General Public
// License version 3 or later.
//
// Part of K2 Unlocked Hardware Bus.
// Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

#include "operation.h"
#include <string.h>

static enum k2_safety_kind motor_scope(const struct k2_motor_op *m)
{
    if(m->action==MOTOR_WAKE) return SAFETY_MOTOR_STRAP;
    if(m->action==MOTOR_STARTUP_PROBE) return SAFETY_MOTOR_PROBE;
    if(m->action==MOTOR_SIDE_CACHE_READ) return SAFETY_RFID;
    // Parameter writes required during explicit verified startup use a
    // separate gate. Calibration and belt movement stay idle-terminal.
    if(m->requires_idle && m->action==MOTOR_SERVICE_WRITE &&
       (m->function==0x06 || m->function==0x07)) return SAFETY_MOTOR_SERVICE;
    if(m->requires_idle) return SAFETY_IDLE_MUTATE;
    if(m->mutation || m->action==MOTOR_PROTECTION) return SAFETY_MOTOR_RUNTIME;
    return SAFETY_OBSERVE;
}

static bool describe_motor(struct k2_work *out)
{
    struct k2_request *r=&out->request;
    struct k2_motor_op *m=&out->device.motor;
    if(!k2_motor_describe(r->frame.bytes+1,r->frame.len-2,m)) return false;
    if((r->flags&REQ_COLLECTION) || r->response_ms>m->max_response_ms ||
       r->attempts>m->max_attempts || (!m->silent&&!r->response_ms)) return false;
    if(r->flags&REQ_PERIODIC) {
        if(m->action!=MOTOR_PROTECTION || m->address<0x81 || m->address>0x84 ||
           m->function!=0x0c || r->frame.len!=7 || r->frame.bytes[5]!=11 ||
           r->attempts!=1 || r->token || (r->flags&REQ_IDLE_ONLY)) return false;
    }
    if(r->flags&REQ_EVENT_VERIFY) {
        // Exact event verification from the source's 250 ms response
        // class, not a new time-based wire admission rule or a retry.
        if(m->action!=MOTOR_PROTECTION || m->address<0x81 || m->address>0x84 ||
           m->function!=0x0c || r->frame.len!=7 || r->frame.bytes[5]!=11 ||
           r->attempts!=1 || r->token || r->response_ms>250 ||
           (r->flags&(REQ_IDLE_ONLY|REQ_PERIODIC|REQ_COLLECTION))) return false;
    }
    if(r->flags&REQ_DRIVER_READY) {
        if(m->action!=MOTOR_PROTECTION || m->address<0x81 || m->address>0x82 ||
           m->function!=5 || m->request_opcode!=4 || r->frame.len!=7 ||
           r->attempts!=1 || r->token ||
           (r->flags&~(REQ_DRIVER_READY|REQ_PRIORITY_HINT))) return false;
    }
    out->family=FAMILY_MOTOR;
    out->response=m->silent?RESPONSE_SILENT:RESPONSE_SINGLE;
    out->safety=motor_scope(m);
    if(r->flags&REQ_DRIVER_READY) out->safety=SAFETY_DRIVER_READY;
    out->critical=m->priority_allowed || (r->flags&REQ_DRIVER_READY);
    out->mutation=m->mutation;
    out->retry_safe=m->safe_retry&&!m->mutation;
    if(!out->mutation && out->response==RESPONSE_SINGLE) {
        if(m->action==MOTOR_SIDE_CACHE_READ) out->recovery_class=RECOVERY_SIDE_CACHE;
        else if(m->action==MOTOR_PROTECTION) out->recovery_class=
            (r->flags&REQ_PERIODIC)?RECOVERY_PERIODIC_PROTECTION:RECOVERY_MOTOR_PROTECTION;
        else if(m->action==MOTOR_BELT_READ) out->recovery_class=RECOVERY_BELT_READ;
        else out->recovery_class=RECOVERY_MOTOR_READ;
    }
    return true;
}

static enum k2_safety_kind cfs_scope(const struct cfs_wire_op *c)
{
    switch(c->safety) {
    case CFS_GLOBAL_MUTATION:
    case CFS_TOPOLOGY_MUTATION: return SAFETY_DISCOVER;
    case CFS_POLICY_MUTATION: return SAFETY_CFS_POLICY;
    case CFS_PATH_MUTATION: return SAFETY_CFS_PATH;
    case CFS_READ_ONLY:
        return c->command==CFS_AUTO_DISCOVER ?
            SAFETY_DISCOVER : SAFETY_OBSERVE;
    }
    return SAFETY_DISCOVER;
}

static bool describe_cfs(struct k2_work *out)
{
    struct k2_request *r=&out->request;
    struct cfs_wire_op *c=&out->device.cfs;
    if((r->flags&(REQ_PERIODIC|REQ_EVENT_VERIFY|REQ_DRIVER_READY)) || !cfs_describe_frame(&r->frame,c)) return false;
    bool collect=c->kind==CFS_DISCOVERY_COLLECTION ||
                 c->kind==CFS_ASSIGN_COLLECTION;
    if(r->response_ms>c->max_response_ms ||
       ((r->flags&REQ_COLLECTION)!=0)!=collect ||
       (collect&&r->response_ms!=c->max_response_ms)) return false;
    out->family=FAMILY_CFS;
    out->response=collect?RESPONSE_COLLECTION:
        c->kind==CFS_OPTIONAL_REPLY?RESPONSE_OPTIONAL:RESPONSE_SINGLE;
    out->safety=cfs_scope(c);
    if(c->command==0x04 && r->frame.len==8 &&
       r->frame.bytes[5]==0 && r->frame.bytes[6]==1)
        out->safety=SAFETY_CFS_STOP;
    out->mutation=c->mutation;
    out->blocks_event_verification=c->blocks_event_verification;
    out->retry_safe=!c->mutation&&!collect;
    if(!out->mutation && out->response==RESPONSE_SINGLE) {
        out->recovery_class=c->command==CFS_AUTO_QUERY?RECOVERY_CFS_IDENTITY:
                            c->command==0x0a?RECOVERY_CFS_STATE:RECOVERY_CFS_READ;
    }
    return true;
}

bool k2_work_describe(const struct k2_request *r, struct k2_work *out)
{
    *out=(struct k2_work){.request=*r};
    if(!k2_frame_valid(&r->frame)) return false;
    if(describe_motor(out)) return true;
    return describe_cfs(out);
}

enum cfs_reply_result k2_work_match(const struct k2_work *w,
                                    const struct k2_frame *f)
{
    if(w->family==FAMILY_MOTOR) {
        enum k2_motor_reply_result r=k2_motor_classify_reply(&w->device.motor,f);
        if(r==MOTOR_REPLY_MATCHED && (w->request.flags&REQ_DRIVER_READY) &&
           k2_work_readiness(w,f)==READINESS_INVALID)
            return CFS_REPLY_INVALID;
        return r==MOTOR_REPLY_MATCHED?CFS_REPLY_MATCHED:
               r==MOTOR_REPLY_INVALID?CFS_REPLY_INVALID:CFS_REPLY_UNRELATED;
    }
    struct k2_identity id;
    return cfs_classify_reply(&w->device.cfs,f,&id);
}

enum k2_readiness k2_work_readiness(const struct k2_work *w,const struct k2_frame *f)
{
    if(w->family!=FAMILY_MOTOR || w->safety!=SAFETY_DRIVER_READY) return READINESS_INVALID;
    return k2_motor_driver_readiness(&w->device.motor,f);
}

bool k2_work_recovery_healthy(const struct k2_work *w,const struct k2_frame *f)
{
    if(w->recovery_class==RECOVERY_CFS_STATE)
        return cfs_recovery_healthy(&w->device.cfs,f);
    if(w->recovery_class==RECOVERY_PERIODIC_PROTECTION || w->recovery_class==RECOVERY_SIDE_CACHE)
        return k2_motor_recovery_healthy(&w->device.motor,f);
    return false;
}
bool k2_work_recovery_scope(const struct k2_work *w,const struct k2_context *then,
                             const struct k2_context *now)
{
    if(w->family==FAMILY_CFS)
        return then->identity_epoch==now->identity_epoch &&
               then->operation_epoch==now->operation_epoch && then->path_epoch==now->path_epoch;
    if(w->safety==SAFETY_RFID)return then->revision==now->revision;
    const uint32_t motor_scope=CTX_HOMING|CTX_MOTOR_STARTUP|CTX_MOTOR_TERMINAL|
                               CTX_STRAP_HELD|CTX_STRAP_RESTORED|CTX_SHUTDOWN;
    return (then->flags&motor_scope)==(now->flags&motor_scope);
}
bool k2_work_recovery_identity(const struct k2_work *w,const struct k2_frame *f,
                               uint8_t retained,const struct k2_identity *known)
{
    if(w->recovery_class!=RECOVERY_CFS_IDENTITY)return true;
    unsigned index=w->device.cfs.address-1;
    if(!(retained&(1u<<index)))return true;
    struct k2_identity id;
    return cfs_classify_reply(&w->device.cfs,f,&id)==CFS_REPLY_MATCHED &&
           id.mode==0 && !memcmp(id.uid,known[index].uid,K2_UID_SIZE);
}
enum recovery_foreign k2_recovery_foreign(const struct k2_frame *f)
{
    if(k2_motor_qualified_chatter(f))return RECOVERY_FOREIGN_CHATTER;
    if(k2_motor_recovery_event(f) || cfs_recovery_event(f))return RECOVERY_FOREIGN_EVENT;
    return RECOVERY_FOREIGN_UNKNOWN;
}
