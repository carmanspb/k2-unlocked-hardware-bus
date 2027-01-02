// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
//
// This file may be distributed under the terms of the GNU General Public
// License version 3 or later.
//
// Part of K2 Unlocked Hardware Bus.
// Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

#include "internal.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#ifndef TIOCSERGETLSR
#define TIOCSERGETLSR 0x5459
#define TIOCSER_TEMT 1
#endif

static bool closed_periodic_silence(const struct bus *s);

static void finish_job(struct bus *s, unsigned i)
{
    struct client *c = &s->clients[i];
    if (c->job == JOB_INVENTORY) {
        inventory_packet(s,i,s->inventory.phase == INV_COMPLETE ? IPC_OK : IPC_AMBIGUOUS);
    } else {
        struct ipc_packet p = {.kind=IPC_COMPLETE, .id=s->lease.generic?s->lease.id:c->request_id};
        p.result = closed_periodic_silence(s) ? IPC_PERIODIC_CLOSED_SILENCE :
                   s->lease.outcome == PROBE_OK ? IPC_OK :
                   s->lease.outcome == PROBE_TIMEOUT &&
                   !(s->lease.generic && s->lease.work.mutation) ? IPC_TIMEOUT :
                   s->lease.outcome == PROBE_CANCELLED ? IPC_CANCELLED : IPC_AMBIGUOUS;
        if (p.result == IPC_OK) {
            if(s->lease.generic && s->lease.work.response==RESPONSE_COLLECTION) {
                p.size=2;
                k2_put_le(p.payload,s->lease.collection_count,2);
                for(unsigned j=0;j<s->lease.collection_count;j++) {
                    struct k2_frame *f=&s->lease.collection[j];
                    k2_put_le(p.payload+p.size,f->len,2);
                    p.size+=2;
                    memcpy(p.payload+p.size,f->bytes,f->len);
                    p.size+=f->len;
                }
            } else {
                p.size = s->lease.response.len;
                memcpy(p.payload,s->lease.response.bytes,p.size);
            }
        }
        if(!s->lease.generic) c->job=JOB_NONE;
        trace_completion(s,p.id,(enum ipc_status)p.result);
        reply(s,i,&p);
    }
}

static bool context_still_valid(const struct bus *s)
{
    const struct lease *l=&s->lease;
    const struct k2_context *then=&l->admitted_context;
    const struct k2_context *now=&s->clients[l->owner].context;
    const struct k2_work *w=&l->work;
    if(!owner_live(s) || !k2_context_allows(now,l->generation,now->revision,w->safety))
        return false;
    if(w->family==FAMILY_CFS && then->cfs_generation!=now->cfs_generation)
        return false;
    if(w->mutation && w->family==FAMILY_CFS &&
       (then->operation_epoch!=now->operation_epoch ||
        then->path_epoch!=now->path_epoch ||
        then->identity_epoch!=now->identity_epoch))
        return false;
    if(w->family==FAMILY_MOTOR && then->motor_generation!=now->motor_generation)
        return false;
    if(w->safety==SAFETY_DRIVER_READY &&
       (then->operation_epoch!=now->operation_epoch || then->path_epoch!=now->path_epoch ||
       ((then->flags^now->flags)&(CTX_MOTOR_STARTUP|CTX_MOTOR_TERMINAL|CTX_MOTOR_READY|CTX_HOMING|
          CTX_STRAP_RESTORED|CTX_PRINTING|CTX_CFS_PATH|CTX_SHUTDOWN)))) return false;
    if(w->safety==SAFETY_RFID && then->revision!=now->revision)
        return false; // preserve current consumer's fresh notification intent
    if(w->mutation && w->request.token &&
       (s->session_token!=w->request.token || s->session_owner!=l->generation))
        return false;
    if(w->safety==SAFETY_CFS_STOP &&
       (then->flags&CTX_RELEASE_MASK)!=(now->flags&CTX_RELEASE_MASK))
        return false;
    return true;
}

static bool recovery_scope_live(const struct bus *s)
{
    if(!context_still_valid(s)) return false;
    const struct lease *l=&s->lease;
    const struct k2_context *then=&l->admitted_context;
    const struct k2_context *now=&s->clients[l->owner].context;
    return k2_work_recovery_scope(&l->work,then,now);
}

/* Only exact periodic silence with committed quiet closure is eligible for
 * an application-side controlled pause. This does not clear the read fence
 * or imply remote motor position, driver or protection health. */
static bool closed_periodic_silence(const struct bus *s)
{
    const struct lease *l=&s->lease;
    if(!s->healthy || !l->generic || l->outcome!=PROBE_TIMEOUT ||
       !(l->work.request.flags&REQ_PERIODIC) || l->got_reply || l->malformed ||
       l->rx_corruption || l->cancelled || l->diagnostics.first_rx ||
       l->diagnostics.overflow || l->diagnostics.reasons ||
       l->written!=l->tx.len || (!l->tx_verified&&!s->synthetic_pty) ||
       (!s->journal.record&&!s->synthetic_pty) || s->global_transition_pending ||
       s->session_token || !recovery_scope_live(s) ||
       work_fence_status(s,&l->work)!=IPC_READ_FENCED) return false;
    const uint32_t required=CTX_PRINTING|CTX_MOTOR_READY|CTX_MOTOR_TERMINAL;
    const uint32_t excluded=CTX_HOMING|CTX_CFS_PATH|CTX_PAUSED|CTX_SHUTDOWN;
    const uint32_t before=l->admitted_context.flags;
    const uint32_t now=s->clients[l->owner].context.flags;
    if((before&required)!=required || (now&required)!=required ||
       ((before|now)&excluded)) return false;
    for(unsigned k=0;k<OBS_COUNT;k++)
        if(l->diagnostics.counts[k])return false;
    return true;
}

static bool persist_closed(struct bus *s)
{
    struct lease *l=&s->lease;
    if(!s->journal.record) return true;
    if((!l->tx_verified && !s->synthetic_pty) ||
       (l->journal_scope==JOURNAL_GLOBAL && (l->malformed || l->cancelled ||
        (l->lifecycle && s->cfs.task.wire.mutation && l->outcome!=PROBE_OK &&
         s->cfs.task.wire.kind!=CFS_OPTIONAL_REPLY)))) {
        bus_fault(s,FAULT_UNCLOSED_WIRE);
        return false;
    }
    if(l->lifecycle && (l->malformed ||
       (l->journal_scope==JOURNAL_MUTATION && (l->cancelled || l->outcome!=PROBE_OK)))) {
        struct wire_key k={.address=s->cfs.task.wire.response_address,
            .function=l->journal_scope==JOURNAL_MUTATION?
                      JOURNAL_WILDCARD_FUNCTION:s->cfs.task.wire.command};
        quarantine_key(s,k);
    }
    if(!l->generic && !l->lifecycle && (l->outcome!=PROBE_OK || l->cancelled)) {
        quarantine_key(s,(struct wire_key){.address=l->tx.bytes[1],
                                           .function=l->tx.bytes[4]});
    }
    if(s->global_transition_pending) return s->healthy;
    if(!s->healthy || !journal_store(&s->journal,JOURNAL_CLEAN,0,0,
                                     s->quarantine,s->quarantine_count)) {
        bus_fault(s,FAULT_INTERNAL);
        return false;
    }
    return true;
}

static bool same_frame(const struct k2_frame *a,const struct k2_frame *b)
{
    return a->len==b->len && !memcmp(a->bytes,b->bytes,a->len);
}

static void observe_match(struct lease *l,uint64_t observed)
{
    // Reuse the reactor's existing batch/expiry timestamp. Diagnostics
    // must not insert a fresh clock read ahead of a response predicate.
    if(!l->diagnostics.first_match) l->diagnostics.first_match=observed;
}

static bool continue_readiness(struct bus *s,unsigned i)
{
    struct lease *l=&s->lease;
    struct client *c=&s->clients[i];
    if(l->work.safety!=SAFETY_DRIVER_READY || l->outcome!=PROBE_OK ||
       l->cancelled || !owner_live(s)) return false;
    uint64_t now=mono_ns();
    enum k2_readiness readiness=k2_work_readiness(&l->work,&l->response);
    if(readiness==READINESS_READY && now<=l->work.readiness_deadline) {
        trace_readiness(s,l->id,l->generation,l->work.readiness_deadline,"driver",l->op.address,IPC_OK);
        return false;
    }
    if(now>=l->work.readiness_deadline) {
        trace_readiness(s,l->id,l->generation,l->work.readiness_deadline,"driver",l->op.address,IPC_NOT_READY);
        trace_completion(s,l->id,IPC_NOT_READY);
        simple(s,i,l->id,IPC_NOT_READY);
        return true;
    }
    /* Only a fully verified, closed, explicit not-ready observation may
     * continue. No malformed, duplicated, unmatched or uncertain reply. */
    if(readiness!=READINESS_PENDING) return false;
    struct k2_work w=l->work;
    w.request.revision=c->context.revision;
    if(!work_allowed(s,c,&w)) {
        simple(s,i,l->id,IPC_INVALID);
        return true;
    }
    for(unsigned j=0;j<CRITICAL_SLOTS;j++) {
        if(c->pending[j].used) continue;
        c->pending[j]=(struct pending_work){.used=true,.id=l->id,
            .sequence=++s->work_sequence,.enqueued_ns=now,.expiry_ns=w.readiness_deadline,
            .work=w,.context=c->context};
        return true;
    }
    simple(s,i,l->id,IPC_DEFERRED);
    return true;
}

static bool lifecycle_cutoff(struct bus *s,uint64_t now)
{
    if(!s->cfs_active || !s->cfs_deadline || now<s->cfs_deadline) return false;
    bool verified_terminal=s->cfs.phase==CFS_LIFE_SETTLED;
    enum cfs_expiry_result result=cfs_lifecycle_expire(&s->cfs);
    if(result==CFS_EXPIRY_WAIT_CLOSURE)return true;
    if(result==CFS_EXPIRY_UNCERTAIN) {
        /* Unverified assigned topology is a global restart fence. Never
         * replace a dirty wire record with clean on this failure. */
        if(!journal_store(&s->journal,JOURNAL_GLOBAL,0xff,0,s->quarantine,s->quarantine_count))
            bus_fault(s,FAULT_INTERNAL);
        else bus_fault(s,FAULT_CFS_TOPOLOGY_UNCERTAIN);
        return true;
    }
    if(result==CFS_EXPIRY_CLOSED) {
        /* A late but fully settled topology may prove physical closure;
         * it cannot publish ready facts after the original deadline. */
        if(verified_terminal) s->global_transition_pending=false;
        trace_readiness(s,s->cfs_request_id,s->cfs_owner_generation,s->cfs_deadline,"cfs_topology",0,IPC_NOT_READY);
        if(!s->cfs.reclaim_mode) s->cfs_verified_mask=0;
        lifecycle_progress(s);
    }
    lifecycle_reply(s);
    return true;
}

static void close_lease(struct bus *s)
{
    unsigned i = s->lease.owner;
    struct lease *l = &s->lease;
    uint64_t elapsed=mono_ns()-l->tx_start;
    if(elapsed>s->max_wire_ns) s->max_wire_ns=elapsed;
    trace("lease_close",s);
    if(l->malformed) l->outcome=PROBE_INVALID;
    if(l->lifecycle) {
        struct cfs_lifecycle_context ctx=cfs_context(s);
        if(l->cancelled) {
            l->diagnostics.reasons|=DETAIL_OWNER;
            cfs_lifecycle_cancel(&s->cfs);
        }
        else {
            // In frozen emulator only, the protocol response window and
            // verified driver drain establish a modeled closure boundary.
            // This is not physical firmware or collision qualification.
            bool tx_complete=l->tx_verified || s->synthetic_pty;
            bool closed=tx_complete && !l->malformed;
            if(!l->tx_verified && s->synthetic_pty)
                trace("synthetic_pty_closure_only",s);
            if(!closed) l->diagnostics.reasons|=DETAIL_CLOSURE;
            bool finished=cfs_lifecycle_finish(&s->cfs,l->lifecycle_id,&ctx,l->outcome,
                                               closed,tx_complete);
            if(!finished) l->diagnostics.reasons|=DETAIL_LIFECYCLE_REJECT;
            if(s->cfs.phase==CFS_LIFE_IDENTITY_CHANGED) l->diagnostics.reasons|=DETAIL_IDENTITY;
            if((!finished || !ctx.assign) && s->trace_enabled && s->diagnostic_trace) {
                // Bounded nonblocking structured diagnosis: distinguish
                // completed evidence, policy denial, and actual wire failure.
                char event[336];
                int n=snprintf(event,sizeof(event),
                    "k2-bus event=lifecycle_completion mono_ns=%llu phase=%u fn=%u outcome=%u "
                    "closed=%u tx=%u malformed=%u replies=%u accepted=%u "
                    "observe=%u discover=%u assign=%u policy=%u global=%u rev=%llu cfsgen=%llu\n",
                    (unsigned long long)mono_ns(),(unsigned)s->cfs.phase,
                    (unsigned)s->cfs.task.wire.command,(unsigned)l->outcome,
                    (unsigned)closed,(unsigned)tx_complete,(unsigned)l->malformed,
                    (unsigned)s->cfs.response_count,(unsigned)finished,
                    (unsigned)ctx.observe,(unsigned)ctx.discover,(unsigned)ctx.assign,
                    (unsigned)ctx.policy,(unsigned)ctx.global_reclaim,
                    (unsigned long long)ctx.revision,(unsigned long long)ctx.cfs_generation);
                if(n>0 && n<(int)sizeof(event)) {
                    trace_diagnostic_bytes(s,event,(size_t)n);
                }
            }
        }
        if(l->outcome!=PROBE_OK || l->cancelled)trace("lease_problem",s);
        if(!persist_closed(s)) return;
        if(l->outcome!=PROBE_OK || l->cancelled || l->diagnostics.reasons ||
           (s->cfs.got_reply && s->cfs.task.kind>=CFS_TASK_POLICY &&
            s->cfs.first_reply.bytes[3]!=0))
            trace_lease_detail(s,true);
        l->state=WIRE_IDLE;
        if(lifecycle_cutoff(s,mono_ns())) return;
        lifecycle_progress(s);
        if(cfs_lifecycle_terminal(&s->cfs)) lifecycle_reply(s);
        return;
    }
    if(l->generic && (!context_still_valid(s) ||
       ((l->rx_corruption || l->held_for_unrelated) && !recovery_scope_live(s)))) {
        l->diagnostics.reasons|=DETAIL_SCOPE;
        l->outcome=PROBE_INVALID;
    }
    if(l->rx_corruption && l->outcome==PROBE_OK &&
       !l->tx_verified && !s->synthetic_pty) {
        l->diagnostics.reasons|=DETAIL_CLOSURE;
        l->outcome=PROBE_INVALID;
    }
    if((l->rx_corruption || l->held_for_unrelated) &&
       l->post_reply_unverified_event) {
        l->diagnostics.reasons|=DETAIL_FOREIGN_RECOVERY_BLOCKED;
        l->outcome=PROBE_INVALID;
    }
    if(l->rx_corruption && l->outcome==PROBE_OK &&
       !k2_work_recovery_identity(&l->work,&l->response,s->cfs_retained_mask,s->cfs_verified)) {
        l->diagnostics.reasons|=DETAIL_IDENTITY;
        l->outcome=PROBE_INVALID;
    }
    // Complete trailing CRC noise is a distinct, single-frame policy.
    // Any other post-reply observation or expired original window makes it
    // ambiguous; never use this recovery to extend physical closure.
    if(l->post_reply_crc_noise && (!l->reply_within_deadline ||
       l->post_reply_unknown || l->post_reply_unrelated ||
       l->post_reply_unverified_event || s->last_activity+s->quiet_ns>l->deadline))
        l->outcome=PROBE_INVALID;
    if(l->generic && l->work.safety==SAFETY_DRIVER_READY && l->outcome==PROBE_OK) {
        for(unsigned k=0;k<OBS_COUNT;k++)
            if(l->diagnostics.counts[k]) l->outcome=PROBE_INVALID;
    }
    if (l->generic && (l->outcome!=PROBE_OK || l->cancelled)) {
        trace("lease_problem",s);
        quarantine(s,&l->work);
    } // never attribute a late reply to a reused key
    if(l->generic && l->work.family==FAMILY_MOTOR &&
       l->work.device.motor.action==MOTOR_STARTUP_PROBE) {
        unsigned bit=1u<<(l->work.device.motor.address-0x81);
        s->verified_motors &= (uint8_t)~bit;
        // Presence proof only, not a fault-free or motion-ready assertion.
        if(!l->cancelled && l->outcome==PROBE_OK && owner_live(s))
            s->verified_motors |= (uint8_t)bit;
    }
    if(l->generic && l->work.family==FAMILY_MOTOR &&
       l->work.device.motor.action==MOTOR_BELT_READ &&
       l->work.device.motor.function==0x00) {
        unsigned bit=1u<<(l->work.device.motor.address-0x21);
        s->verified_belts &= (uint8_t)~bit;
        if((s->expected_belts&bit) && !l->cancelled && l->outcome==PROBE_OK &&
           owner_live(s) && l->response.len==10 && l->response.bytes[3]==0)
            s->verified_belts|=(uint8_t)bit;
    }
    if(l->generic && l->work.family==FAMILY_CFS &&
       l->work.device.cfs.command==CFS_AUTO_QUERY) {
        unsigned index=l->work.device.cfs.address-1;
        struct k2_identity identity;
        s->cfs_verified_mask &= (uint8_t)~(1u<<index);
        if(!l->cancelled && l->outcome==PROBE_OK &&
           cfs_classify_reply(&l->work.device.cfs,&l->response,&identity)==CFS_REPLY_MATCHED &&
           identity.mode==0) {
            // The legacy typed query is observation only in model-scoped
            // integration; native lifecycle owns identity adoption.
            if(!s->expected_motors ||
               ((s->cfs_retained_mask&(1u<<index)) &&
                !memcmp(s->cfs_verified[index].uid,identity.uid,K2_UID_SIZE))) {
                s->cfs_verified[index]=identity;
                s->cfs_verified_mask |= (uint8_t)(1u<<index);
            }
        }
    }
    if (l->op.op == K2_A2 && l->outcome!=PROBE_OK)
        s->quarantined_a2 |= (uint8_t)(1u<<(l->op.address-1));
    if (l->op.op == K2_CFS_STATE && l->outcome != PROBE_OK)
        s->quarantined_state |= (uint8_t)(1u<<(l->op.address-1));
    if (l->cancelled || !owner_live(s)) {
        l->diagnostics.reasons|=DETAIL_OWNER;
        if (l->op.op == K2_A1) s->quarantined_a1=true;
        l->outcome=PROBE_CANCELLED;
    }
    if(!persist_closed(s)) return;
    if(l->rx_corruption && l->outcome==PROBE_OK && !l->cancelled && owner_live(s)) {
        ++s->read_recovered;
        if(l->post_reply_crc_noise)++s->trailing_crc_closed;
        if(l->work.request.flags&REQ_PERIODIC) ++s->periodic_recovered;
        trace(l->post_reply_crc_noise?"read_recovered_complete_trailing_crc":"read_recovered_in_owned_lease",s);
    }
    if(l->held_for_unrelated && l->outcome==PROBE_OK && owner_live(s)) {
        ++s->finite_chatter_closed;
        trace("read_chatter_closed_before_original_deadline",s);
    }
    // An admitted physical CFS path mutation with no verified outcome
    // cannot safely resume or try a same-key stage6 cleanup. Preserve
    // quarantine and report a distinct protective fail-stop; this does
    // not assert that the remote feeder mechanically stopped.
    if(l->generic && l->work.family==FAMILY_CFS && l->work.mutation &&
       l->work.device.cfs.safety==CFS_PATH_MUTATION &&
       l->work.device.cfs.command!=0x0d && l->outcome!=PROBE_OK) {
        bus_fault(s,FAULT_CFS_MOTION_UNCERTAIN);
        return;
    }
    if(l->outcome!=PROBE_OK || l->cancelled ||
       trace_recovery_selected(s))
        trace_lease_detail(s,true);
    if (owner_live(s)) {
        struct client *c=&s->clients[i];
        if (!l->generic && c->job==JOB_INVENTORY) {
            inventory_finish(&s->inventory,&l->op,l->outcome);
            if (s->inventory.phase>=INV_COMPLETE) {
                if (s->inventory.rounds) s->quarantined_a1=true;
                if (l->outcome == PROBE_CANCELLED) inventory_packet(s,i,IPC_CANCELLED);
                else finish_job(s,i);
            }
        } else if(!continue_readiness(s,i)) finish_job(s,i);
    } else if (s->inventory_owner==(int)i) {
        s->inventory_owner=-1;
        s->inventory_current=false;
    }
    l->state=WIRE_IDLE;
}

static bool revalidate_work(const struct bus *s,const struct client *c,
                            struct k2_work *w,const struct k2_context *then)
{
    if(w->safety==SAFETY_DRIVER_READY &&
       (then->motor_generation!=c->context.motor_generation ||
        then->operation_epoch!=c->context.operation_epoch || then->path_epoch!=c->context.path_epoch ||
        ((then->flags^c->context.flags)&(CTX_MOTOR_STARTUP|CTX_MOTOR_TERMINAL|CTX_MOTOR_READY|
           CTX_HOMING|CTX_STRAP_RESTORED|CTX_PRINTING|CTX_CFS_PATH|CTX_SHUTDOWN))))
        return false;
    if(work_allowed(s,c,w)) return true;
    // A CFS/topology update must not starve an already submitted, verified
    // motor protection read. Only this independent observation can bind
    // a newer context revision; all mutations remain generation-exact.
    if(w->family!=FAMILY_MOTOR || w->mutation || !w->critical ||
       w->device.motor.action!=MOTOR_PROTECTION ||
       then->motor_generation!=c->context.motor_generation ||
       then->client_generation!=c->context.client_generation) return false;
    struct k2_work refreshed=*w;
    refreshed.request.revision=c->context.revision;
    if(!work_allowed(s,c,&refreshed)) return false;
    *w=refreshed;
    return true;
}

static bool tx_authority_live(struct bus *s)
{
    struct lease *l=&s->lease;
    if(!s->healthy || l->cancelled || l->owner>=MAX_CLIENTS) return false;
    const struct client *c=&s->clients[l->owner];
    if(c->fd<0 || c->generation!=l->generation) return false;
    if(l->generic) return revalidate_work(s,c,&l->work,&l->admitted_context);
    if(l->lifecycle) {
        struct cfs_lifecycle_context k=cfs_context(s);
        const struct cfs_lifecycle_task *t=&s->cfs.task;
        if(!c->klipper || !s->cfs_active || l->owner!=s->cfs_owner ||
           l->generation!=s->cfs_owner_generation ||
           !s->cfs.admitted || l->lifecycle_id!=t->id ||
           k.cfs_generation!=s->cfs.cfs_generation ||
           k.cfs_generation!=t->cfs_generation || !k.observe) return false;
        if(t->wire.mutation &&
           (k.operation_epoch!=s->cfs.admitted_operation_epoch ||
            k.path_epoch!=s->cfs.admitted_path_epoch ||
            k.identity_epoch!=s->cfs.admitted_identity_epoch)) return false;
        if(t->wire.global_scope) return k.discover && k.assign && k.global_reclaim;
        if(t->wire.mutation && t->kind==CFS_TASK_ASSIGNMENT) return k.assign;
        if(t->wire.mutation && t->kind==CFS_TASK_POLICY) return k.policy;
        if(t->wire.kind==CFS_DISCOVERY_COLLECTION ||
           (t->kind==CFS_TASK_ASSIGNMENT && t->wire.command==CFS_AUTO_QUERY))
            return k.discover;
        return true;
    }
    return !s->protocol_mode && !c->klipper && owner_live(s);
}

void tx_progress(struct bus *s, uint64_t now)
{
    struct lease *l = &s->lease;
    if (l->state != WIRE_TX || !s->healthy) return;
    if(!tx_authority_live(s)) {l->diagnostics.reasons|=DETAIL_AUTHORITY;bus_fault(s,FAULT_CONTROL);return;}
    ssize_t n = write(s->uart, l->tx.bytes+l->written, l->tx.len-l->written);
    if (n < 0 && (errno==EAGAIN || errno==EINTR)) return;
    if (n <= 0) { bus_fault(s,FAULT_UART_TX); return; }
    l->written+=(size_t)n;
    if (l->written == l->tx.len) {
        // Conservative estimate from final enqueue; the real driver TEMT
        // will refine this on supported serial hardware.
        l->estimated_end=now+(uint64_t)l->tx.len*UINT64_C(10000000000)/230400;
        l->deadline=l->estimated_end+TX_DRAIN_NS;
        l->state=WIRE_DRAIN;
        s->tx_count++;
        if (!watch(s,s->uart,EPOLLIN|EPOLLERR|EPOLLHUP,EVENT_UART,EPOLL_CTL_MOD))
            bus_fault(s,FAULT_INTERNAL);
        trace("tx_end_queued",s);
    }
}

static void begin_close(struct bus *s,struct lease *l, uint64_t now)
{
    l->state=WIRE_CLOSING;
    // An incomplete/noisy line cannot hold the scheduler forever.
    // This is a fault deadline, not a pacing/settling wait.
    l->close_deadline=now+BUS_IDLE_FAULT_NS;
    trace("wire_closing",s);
}

static void tx_drain(struct bus *s, uint64_t now)
{
    struct lease *l=&s->lease;
    if (l->state!=WIRE_DRAIN) return;
    int flags=0;
    int r=ioctl(s->uart,TIOCSERGETLSR,&flags);
    if (r<0 && (s->strict_temt || (errno!=ENOTTY && errno!=EOPNOTSUPP && errno!=EINVAL))) {
        bus_fault(s,FAULT_UART_TX); return;
    }
    bool empty=r==0 ? (flags&TIOCSER_TEMT)!=0 : now>=l->estimated_end;
    if (!empty && now>=l->deadline) { bus_fault(s,FAULT_TX_DEADLINE); return; }
    if (!empty) return;
    l->tx_verified=r==0;
    l->state=WIRE_RX; l->rx_start=now;
    if(now>s->last_activity) s->last_activity=now;
    l->deadline=now+(uint64_t)l->op.response_ms*NS_MS;
    if(l->generic && l->work.readiness_deadline && l->deadline>l->work.readiness_deadline)
        l->deadline=l->work.readiness_deadline;
    trace("tx_closed",s);
    if(r<0) trace("tx_closure_estimated_lab_only",s);
    if(l->generic && l->work.response==RESPONSE_SILENT) {
        // Historical no-ACK commands have a 50 ms observation window.
        // Keep it as explicit prototype diagnostic closure horizon until
        // actual controller traces prove a shorter safe boundary.
        l->deadline=now+(uint64_t)l->work.device.motor.max_response_ms*NS_MS;
        return;
    }
    if (!l->op.collection && l->got_reply) {
        l->outcome=l->malformed?PROBE_INVALID:PROBE_OK; begin_close(s,l,now);
    }
}

static bool match(const struct lease *l,const struct k2_frame *f)
{
    uint8_t fn=l->op.op==K2_A2?0xa2:l->op.op==K2_A1?0xa1:0x0a;
    return f->bytes[1]==l->op.address && f->bytes[4]==fn;
}

/* Generic transport predicates. Adapter supplies request class and the
 * semantic health/foreign-frame observations; startup policy supplies flags. */
static bool healthy_owned_read(const struct lease *l)
{
    const struct k2_work *w=&l->work;
    return l->generic && !w->mutation && w->response==RESPONSE_SINGLE &&
           !w->request.token && l->got_reply && l->reply_within_deadline &&
           !l->malformed && k2_work_recovery_healthy(w,&l->response);
}
static bool healthy_reply_for_chatter(const struct bus *s)
{
    const struct lease *l=&s->lease;
    return recovery_enabled(&s->recovery,l->work.recovery_class,RECOVERY_FINITE_CHATTER) &&
           healthy_owned_read(l) && !l->rx_corruption;
}

static void handle_work_frame(struct bus *s,const struct k2_frame *f,uint64_t observed)
{
    struct lease *l=&s->lease;
    enum cfs_reply_result match_result=k2_work_match(&l->work,f);
    if(match_result==CFS_REPLY_UNRELATED) {
        s->unmatched_count++;
        observe_lease(l,OBS_UNMATCHED);
        enum recovery_foreign foreign=k2_recovery_foreign(f);
        // Recognized safety/path evidence blocks a recovery exception at
        // either side of the owning valid response. It is not a general
        // unsolicited-event decoder for otherwise ordinary reads.
        if(foreign==RECOVERY_FOREIGN_EVENT) {
            observe_lease(l,OBS_FOREIGN_EVENT);
            l->post_reply_unverified_event=true;
        }
        if(l->got_reply) {
            if(foreign==RECOVERY_FOREIGN_CHATTER) l->post_reply_unrelated=true;
            else {
                l->post_reply_unknown=true;

            }
            // Narrow extension safety: if the candidate for a finite
            // modeled chatter hold also sees an unverified protection
            // or path event, do not use a healthy local reply to recover.
            // Ordinary unmatched handling outside this candidate and
            // the independent actual GPIO/confirmed-fault path are not
            // redefined as a general unsolicited-event decoder.
            if(l->post_reply_unrelated && l->post_reply_unverified_event &&
               !s->session_token && healthy_reply_for_chatter(s)) {
                l->diagnostics.reasons|=DETAIL_FOREIGN_RECOVERY_BLOCKED;
                bus_fault(s,FAULT_UNVERIFIED_TRAILING_EVENT);
            }
        }
        return;
    }
    bool repeated=l->got_reply && same_frame(&l->response,f);
    if(repeated) observe_lease(l,OBS_DUPLICATE);
    bool conflict=match_result==CFS_REPLY_MATCHED &&
                  l->work.response==RESPONSE_SINGLE && l->got_reply && !repeated;
    if(conflict) observe_lease(l,OBS_CONFLICT);
    if(l->work.response==RESPONSE_SILENT && match_result==CFS_REPLY_MATCHED) {
        // Preserve a real unexpected response for the existing Klipper
        // command guard; never present it as an expected acknowledgement.
        if(l->got_reply && (l->response.len!=f->len ||
                           memcmp(l->response.bytes,f->bytes,f->len))) {
            observe_lease(l,OBS_REJECTED);
            l->malformed=true;
            l->outcome=PROBE_INVALID;
            return;
        }
        observe_match(l,observed);
        l->got_reply=true;
        l->response=*f;
        return;
    }
    bool late=false;
    if(match_result!=CFS_REPLY_MATCHED || l->state==WIRE_CLOSING ||
       (l->work.response==RESPONSE_SINGLE && l->got_reply) ||
       (l->state==WIRE_RX && (late=mono_ns()>=l->deadline))) {
        if(match_result!=CFS_REPLY_MATCHED || conflict) observe_lease(l,OBS_REJECTED);
        if(l->state==WIRE_CLOSING) observe_lease(l,OBS_POST_CLOSE);
        else if(late) observe_lease(l,OBS_LATE);
        l->malformed=true;
        l->outcome=PROBE_INVALID;
        return;
    }
    if(l->work.response==RESPONSE_COLLECTION) {
        // A1 is a set of identities, repeated identical frames don't
        // increase inventory. A0's explicit duplicate ACK count is different.
        if(l->work.family==FAMILY_CFS &&
           l->work.device.cfs.kind==CFS_DISCOVERY_COLLECTION) {
            for(unsigned j=0;j<l->collection_count;j++)
                if(l->collection[j].len==f->len &&
                   !memcmp(l->collection[j].bytes,f->bytes,f->len)) {
                    if(!same_frame(&l->response,f)) observe_lease(l,OBS_DUPLICATE);
                    return;
                }
        }
        if(l->collection_count>=K2_DEVICE_MAX) {observe_lease(l,OBS_REJECTED);l->malformed=true;return;}
        l->collection[l->collection_count++]=*f;
    }
    observe_match(l,observed);
    l->got_reply=true;
    l->reply_within_deadline=l->state==WIRE_DRAIN || mono_ns()<l->deadline;
    l->response=*f;
    if(!l->op.collection && l->state==WIRE_RX) {
        l->outcome=l->malformed?PROBE_INVALID:PROBE_OK;
        begin_close(s,l,mono_ns());
    }
}

static void handle_frame(struct bus *s,const struct k2_frame *f,uint64_t observed)
{
    struct lease *l=&s->lease;
    s->rx_count++;
    if(l->lifecycle && (l->state==WIRE_RX || l->state==WIRE_DRAIN ||
                         l->state==WIRE_CLOSING)) {
        if(l->state==WIRE_RX && mono_ns()>=l->deadline) {
            struct k2_identity ignored;
            enum cfs_reply_result late=cfs_classify_reply(&s->cfs.task.wire,f,&ignored);
            if(late==CFS_REPLY_UNRELATED) {++s->unmatched_count;observe_lease(l,OBS_UNMATCHED);}
            else {observe_lease(l,OBS_LATE);l->malformed=true;l->outcome=PROBE_INVALID;}
            return;
        }
        if(s->cfs.got_reply && s->cfs.task.wire.kind!=CFS_DISCOVERY_COLLECTION &&
           same_frame(&s->cfs.first_reply,f)) observe_lease(l,OBS_DUPLICATE);
        enum cfs_reply_result result=cfs_lifecycle_observe(&s->cfs,l->lifecycle_id,f);
        if(result==CFS_REPLY_UNRELATED) {s->unmatched_count++;observe_lease(l,OBS_UNMATCHED);}
        else if(result!=CFS_REPLY_MATCHED) {observe_lease(l,OBS_REJECTED);l->malformed=true;}
        else {
            observe_match(l,observed);
            l->got_reply=true;
            trace("lifecycle_response",s);
            if(!l->op.collection&&l->state==WIRE_RX) {
                l->outcome=l->malformed?PROBE_INVALID:PROBE_OK;
                begin_close(s,l,mono_ns());
            }
        }
        return;
    }
    if(l->generic && (l->state==WIRE_RX || l->state==WIRE_DRAIN ||
                      l->state==WIRE_CLOSING)) {
        handle_work_frame(s,f,observed);
        return;
    }
    if ((l->state!=WIRE_RX && l->state!=WIRE_DRAIN &&
         l->state!=WIRE_CLOSING) || !match(l,f)) {
        s->unmatched_count++; observe_lease(l,OBS_UNMATCHED); return;
    }
    if (l->got_reply && !l->op.collection) {
        if(same_frame(&l->response,f)) observe_lease(l,OBS_DUPLICATE);
        else {
            observe_lease(l,OBS_REJECTED);
            l->malformed = true;
            l->outcome = PROBE_INVALID;
        }
        return;
    }
    if (l->state == WIRE_CLOSING ||
        (l->state==WIRE_RX && mono_ns()>=l->deadline)) {
        observe_lease(l,l->state==WIRE_CLOSING?OBS_POST_CLOSE:OBS_LATE);
        l->outcome = PROBE_INVALID;
        l->malformed = true;
        return;
    }
    bool valid=false;
    if (l->op.op==K2_CFS_STATE) {
        valid=k2_state_decode(&l->op,f);
    } else {
        struct k2_identity id;
        valid=k2_identity_decode(&l->op,f,&id) &&
              inventory_observe(&s->inventory,&l->op,&id);
    }
    if (!valid) { observe_lease(l,OBS_REJECTED);l->malformed=true; return; }
    observe_match(l,observed);
    l->got_reply=true;
    l->response=*f;
    if (!l->op.collection && l->state==WIRE_RX) {
        l->outcome=l->malformed?PROBE_INVALID:PROBE_OK;
        begin_close(s,l,mono_ns());
    }
}

/* A bad parser candidate before the first good reply is evidence of
 * interference, not evidence that a later independently valid reply to
 * this same still-owned read is wrong. Never soften a correlated
 * malformed frame, mutation, collection, lifecycle or post-reply tail.
 * Admission already excludes unresolved prior same-key operations.
 * This does not authorize reissuing a failed read. */
static bool recoverable_rx_corruption(const struct bus *s)
{
    const struct lease *l=&s->lease;
    return recovery_enabled(&s->recovery,l->work.recovery_class,RECOVERY_PREVALID) && l->generic && !l->work.mutation &&
           l->work.response==RESPONSE_SINGLE && !l->got_reply &&
           (l->state==WIRE_RX || l->state==WIRE_DRAIN);
}

static void parsed(struct bus *s, enum k2_parse_result r, struct k2_frame *f,
                   enum lease_observation invalid_kind,uint64_t observed)
{
    while (r != K2_RX_NONE) {
        if (r == K2_RX_FRAME) handle_frame(s,f,observed);
        else {
            s->invalid_count++;
            if(s->lease.state!=WIRE_IDLE) {
                struct lease_diagnostics *d=&s->lease.diagnostics;
                if(!d->first_bad)d->first_bad=observed;
                d->last_bad=observed;
            }
            observe_lease(&s->lease,r==K2_RX_BAD_CRC?OBS_CRC:invalid_kind);
            if (s->lease.state==WIRE_RX || s->lease.state==WIRE_DRAIN ||
                s->lease.state==WIRE_CLOSING) {
                struct lease *l=&s->lease;
                if(recoverable_rx_corruption(s) && !s->parser.partial.len)
                    l->rx_corruption=true;
                else if(r==K2_RX_BAD_CRC && !s->parser.partial.len &&
                        recovery_enabled(&s->recovery,l->work.recovery_class,RECOVERY_TRAILING_CRC) &&
                        healthy_owned_read(l) && !s->session_token && !l->rx_corruption &&
                        !l->post_reply_unknown && !l->post_reply_unrelated &&
                        (l->state==WIRE_CLOSING || l->state==WIRE_DRAIN) &&
                        mono_ns()<l->deadline && recovery_scope_live(s)) {
                    l->post_reply_crc_noise=true;
                    l->rx_corruption=true;
                } else {
                    s->lease.malformed=true;
                    s->lease.outcome=PROBE_INVALID;
                }
            }
        }
        if(!s->healthy)return;
        r=k2_pull(&s->parser,f);
        invalid_kind=OBS_FRAMING;
    }
}

void read_uart(struct bus *s, uint64_t now)
{
    uint8_t buf[512];
    ssize_t n=read(s->uart,buf,sizeof(buf));
    if (n<0 && (errno==EAGAIN || errno==EINTR)) return;
    if (n<=0) { bus_fault(s,FAULT_UART_RX); return; }
    s->last_activity=now;
    if(s->lease.state!=WIRE_IDLE) {
        struct lease_diagnostics *d=&s->lease.diagnostics;
        if(!d->first_rx) d->first_rx=now;
        d->last_rx=now;
    }
    for (ssize_t i=0;i<n && s->healthy;i++) {
        struct k2_frame f;
        bool noise=!s->parser.partial.len && buf[i]!=0xf7;
        enum k2_parse_result r=k2_feed(&s->parser,buf[i],now,&f);
        // The shared parser ignores isolated non-start bytes. The bus
        // lease must still observe them so a trailing corruption cannot
        // produce a false closed success.
        parsed(s,noise?K2_RX_INVALID:r,&f,noise?OBS_NOISE:OBS_FRAMING,now);
    }
}

static bool uart_empty(struct bus *s)
{
    int pending=0;
    if(ioctl(s->uart,FIONREAD,&pending)<0) {bus_fault(s,FAULT_UART_RX);return false;}
    return pending==0;
}

static void start_tx(struct bus *s,uint64_t now)
{
    struct lease *l=&s->lease;
    if(!tx_authority_live(s)) {l->diagnostics.reasons|=DETAIL_AUTHORITY;bus_fault(s,FAULT_CONTROL);return;}
    if(s->strict_temt) {
        int flags=0;
        if(ioctl(s->uart,TIOCSERGETLSR,&flags)<0 || !(flags&TIOCSER_TEMT)) {
            bus_fault(s,FAULT_UART_TX);
            return;
        }
    }
    uint8_t address=l->tx.bytes[1], function=l->tx.bytes[4];
    bool mutation=l->generic?l->work.mutation:
        l->lifecycle?s->cfs.task.wire.mutation:false;
    l->journal_scope=address==0xfe||address==0xff?JOURNAL_GLOBAL:
                     mutation?JOURNAL_MUTATION:JOURNAL_READ;
    if(l->lifecycle && mutation && l->journal_scope==JOURNAL_GLOBAL)
        s->global_transition_pending=true;
    if(!journal_store(&s->journal,s->global_transition_pending?JOURNAL_GLOBAL:l->journal_scope,address,function,
                      s->quarantine,s->quarantine_count)) {
        bus_fault(s,FAULT_INTERNAL);
        return;
    }
    trace("lease_admit",s);
    if(!watch(s,s->uart,EPOLLIN|EPOLLOUT|EPOLLERR|EPOLLHUP,EVENT_UART,EPOLL_CTL_MOD)) {
        bus_fault(s,FAULT_INTERNAL);
        return;
    }
    tx_progress(s,now);
}

static void start_generic(struct bus *s,unsigned owner,uint64_t id,
                          const struct k2_work *work,uint64_t now,uint64_t enqueued)
{
    struct k2_work w=*work;
    if(w.readiness_deadline && mono_ns()>=w.readiness_deadline) {
        trace_readiness(s,id,s->clients[owner].generation,w.readiness_deadline,"driver",w.device.motor.address,IPC_NOT_READY);
        simple(s,owner,id,IPC_NOT_READY);
        return;
    }
    s->lease=(struct lease){.state=WIRE_TX,.owner=owner,
        .generation=s->clients[owner].generation,.id=id,.generic=true,
        .op={.address=w.request.frame.bytes[1],.response_ms=w.request.response_ms,
             .collection=w.response==RESPONSE_COLLECTION},
        .deadline=now+TX_TIMEOUT_NS,.tx_start=now,.work=w,.tx=w.request.frame,
        .admitted_context=s->clients[owner].context};
    uint64_t age=now-enqueued;
    uint64_t *max_age=w.critical?&s->max_critical_queue_ns:&s->max_ordinary_queue_ns;
    if(age>*max_age) *max_age=age;
    start_tx(s,now);
}

bool admit_idle_work(struct bus *s,unsigned owner,uint64_t id,const struct k2_work *w)
{
    uint64_t now=mono_ns();
    if(s->lease.state!=WIRE_IDLE || s->parser.partial.len || !uart_empty(s) ||
       now-s->last_activity<s->quiet_ns || s->session_token ||
       s->waiting_session_id || s->cfs_active || any_pending(s)) return false;
    for(unsigned i=0;i<MAX_CLIENTS;i++)
        if(s->clients[i].fd>=0 && s->clients[i].job!=JOB_NONE) return false;
    start_generic(s,owner,id,w,now,now);
    return true;
}

static bool admit_work(struct bus *s,uint64_t now,bool critical_only)
{
    // Scan a bounded queue and choose earliest queued request within critical
    // then ordinary class. Session exclusion and fresh safety checked first.
    struct pending_work *chosen=NULL;
    unsigned owner=0;
    for(unsigned i=0;i<MAX_CLIENTS;i++) {
        struct client *c=&s->clients[i];
        if(c->fd<0) continue;
        for(unsigned j=0;j<WORK_SLOTS;j++) {
            struct pending_work *p=&c->pending[j];
            if(!p->used || (critical_only && !p->work.critical)) continue;
            if(s->session_token && p->work.request.token!=s->session_token)
                continue;
            if(!revalidate_work(s,c,&p->work,&p->context)) {
                enum ipc_status fenced=work_fence_status(s,&p->work);
                p->used=false;
                if(fenced==IPC_READ_FENCED) {
                    ++s->read_fenced;
                    trace_request("read_fenced",s,p->id,&p->work,(unsigned)fenced,s->read_fenced);
                }
                trace_refusal(s,i,p->id,&p->work,fenced==IPC_OK?IPC_INVALID:fenced,REFUSAL_QUEUED_SCOPE_OR_FENCE,now);
                simple(s,i,p->id,fenced==IPC_OK?IPC_INVALID:fenced);
                if(c->fd<0) break;
                continue;
            }
            if(!chosen || (p->work.critical&&!chosen->work.critical) ||
               (p->work.critical==chosen->work.critical && p->sequence<chosen->sequence)) {
                chosen=p;
                owner=i;
            }
        }
    }
    if(!chosen || s->clients[owner].fd<0 || !chosen->used) return false;
    struct pending_work work=*chosen;
    chosen->used=false;
    start_generic(s,owner,work.id,&work.work,now,work.enqueued_ns);
    return true;
}

static bool admit_lifecycle(struct bus *s,uint64_t now)
{
    if(!s->cfs_active || s->session_token || lifecycle_cutoff(s,now)) return false;
    struct cfs_lifecycle_context ctx=cfs_context(s);
    struct cfs_lifecycle_task task;
    bool found=false;
    // Process immediate internal state transitions, without sleeping or
    // polling a blocked external dependency.
    for(unsigned j=0;j<8;j++) {
        uint64_t sequence=s->cfs.event_sequence;
        if(cfs_lifecycle_next(&s->cfs,&ctx,&task)) {found=true;break;}
        if(cfs_lifecycle_terminal(&s->cfs)) {
            if(!lifecycle_cutoff(s,mono_ns())) lifecycle_reply(s);
            return false;
        }
        if(s->cfs.event_sequence==sequence) return false;
    }
    if(!found) {bus_fault(s,FAULT_INTERNAL);return false;}
    struct wire_key key={.address=task.wire.response_address,.function=task.wire.command};
    if(blocked_key(s,key)) {
        cfs_lifecycle_cancel(&s->cfs);
        lifecycle_reply(s);
        return false;
    }
    if(task.wire.global_scope) {
        for(unsigned i=0;i<s->quarantine_count;i++)
            if(s->quarantine[i].function==JOURNAL_WILDCARD_FUNCTION) {
                cfs_lifecycle_cancel(&s->cfs);
                lifecycle_reply(s);
                return false;
            }
    }
    if(lifecycle_cutoff(s,mono_ns()) || !cfs_lifecycle_admit(&s->cfs,task.id,&ctx)) return false;
    if(task.wire.global_scope) {
        s->cfs_verified_mask=0;
        lifecycle_progress(s);
        if(!s->healthy || s->clients[s->cfs_owner].fd<0) return false;
    }
    bool collect=task.wire.kind==CFS_DISCOVERY_COLLECTION ||
                 task.wire.kind==CFS_ASSIGN_COLLECTION ||
                 task.wire.kind==CFS_OPTIONAL_REPLY;
    struct client *c=&s->clients[s->cfs_owner];
    s->lease=(struct lease){.state=WIRE_TX,.owner=s->cfs_owner,
        .generation=c->generation,.id=s->cfs_request_id,.lifecycle=true,
        .lifecycle_id=task.id,.tx=task.request,.deadline=now+TX_TIMEOUT_NS,
        .tx_start=now,.op={.address=task.wire.address,.response_ms=task.wire.max_response_ms,
                          .collection=collect}};
    start_tx(s,now);
    return true;
}

static void admit(struct bus *s,uint64_t now)
{
    if (!s->healthy || s->lease.state!=WIRE_IDLE || s->parser.partial.len ||
        !uart_empty(s) || now-s->last_activity<s->quiet_ns) return;
    if(admit_work(s,now,true) || !s->healthy) return;
    if(admit_waiting_session(s) || !s->healthy) return;
    // Round-robin legal ordinary source ownership; lifecycle uses actual
    // completion events, not polling or a global startup sleep.
    if(s->prefer_lifecycle && admit_lifecycle(s,now)) {
        s->prefer_lifecycle=false;
        return;
    }
    if(!s->healthy) return;
    if(admit_work(s,now,false)) {
        s->prefer_lifecycle=true;
        return;
    }
    if(!s->healthy) return;
    if(admit_lifecycle(s,now)) {
        s->prefer_lifecycle=false;
        return;
    }
    if(!s->healthy) return;
    for(unsigned n=0;n<MAX_CLIENTS;n++) {
        unsigned i=(s->next_client+n)%MAX_CLIENTS;
        struct client *c=&s->clients[i];
        if(c->fd<0||c->job==JOB_NONE) continue;
        if(s->session_token && s->session_owner!=c->generation) continue;
        if(c->cancelled) {
            if(c->job==JOB_INVENTORY) inventory_packet(s,i,IPC_CANCELLED);
            else {c->job=JOB_NONE;simple(s,i,c->request_id,IPC_CANCELLED);}
            continue;
        }
        if (c->job == JOB_STATE &&
            (s->inventory.addressed[c->address-1].status != INV_VERIFIED ||
             (!s->inventory_current && s->inventory_owner < 0) ||
             (s->quarantined_state & (1u<<(c->address-1))))) {
            c->job=JOB_NONE; simple(s,i,c->request_id,IPC_AMBIGUOUS); continue;
        }
        struct k2_operation op;
        bool ok=c->job==JOB_INVENTORY?inventory_next(&s->inventory,&op):
            k2_adapter_for(K2_CFS_STATE)->describe(K2_CFS_STATE,c->address,&op);
        if(!ok) {bus_fault(s,FAULT_INTERNAL);return;}
        s->lease=(struct lease){.state=WIRE_TX,.owner=i,.generation=c->generation,
            .id=c->request_id,.op=op,.deadline=now+TX_TIMEOUT_NS,.tx_start=now};
        if(!k2_adapter_for(op.op)->request(&op,&s->lease.tx)) {
            bus_fault(s,FAULT_INTERNAL);return;
        }
        s->next_client=(i+1)%MAX_CLIENTS;
        start_tx(s,now);
        return;
    }
}

static bool has_jobs(const struct bus *s)
{
    if(s->waiting_session_id && !s->session_token) return true;
    if(any_pending(s) && !s->session_token) return true;
    if(s->session_token) {
        for(unsigned i=0;i<MAX_CLIENTS;i++)
            for(unsigned j=0;j<WORK_SLOTS;j++)
                if(s->clients[i].fd>=0 && s->clients[i].pending[j].used &&
                   s->clients[i].pending[j].work.request.token==s->session_token)
                    return true;
    }
    for(unsigned i=0;i<MAX_CLIENTS;i++)
        if(s->clients[i].fd>=0&&s->clients[i].job!=JOB_NONE &&
           (!s->session_token||s->session_owner==s->clients[i].generation))
            return true;
    return false;
}

static uint64_t defer_idle_line_busy(struct bus *s,uint64_t now)
{
    if(s->lease.state!=WIRE_IDLE || s->session_token ||
       (!s->parser.partial.len && uart_empty(s) &&
        now-s->last_activity>=s->quiet_ns)) {
        s->idle_busy_since=0;
        return 0;
    }
    if(!s->healthy) return 0;
    if(!s->idle_busy_since) s->idle_busy_since=now;
    uint64_t next=0;
    /* No lease was granted; no UART mutation or prior reply uncertainty
     * was introduced by these pending requests. Existing priority and
     * session work keep their own original bounds. */
    for(unsigned i=0;i<MAX_CLIENTS;i++) {
        struct client *c=&s->clients[i];
        if(c->fd<0)continue;
        for(unsigned j=0;j<WORK_SLOTS;j++) {
            struct pending_work *p=&c->pending[j];
            if(!p->used || p->work.critical || p->work.request.token)continue;
            uint64_t busy_start=p->enqueued_ns>s->idle_busy_since?
                                p->enqueued_ns:s->idle_busy_since;
            uint64_t limit=busy_start+BUS_IDLE_FAULT_NS;
            if(now<limit) {
                if(!next || limit<next) next=limit;
                continue;
            }
            p->used=false;
            ++s->pre_tx_deferred;
            trace_request("pre_tx_deferred",s,p->id,&p->work,IPC_DEFERRED,s->pre_tx_deferred);
            trace_refusal(s,i,p->id,&p->work,IPC_DEFERRED,REFUSAL_IDLE_LINE_BUSY,now);
            simple(s,i,p->id,IPC_DEFERRED);
            if(!s->healthy || c->fd<0)break;
        }
        if(!s->healthy)return 0;
    }
    return next;
}

static bool active_blocks_event_verification(const struct bus *s)
{
    const struct lease *l=&s->lease;
    // No speculation about ordinary queued work, bus quiet or a protected
    // session by itself. Only an actually transmitted, still unresolved
    // adapter-declared extended operation can block urgent verification.
    return l->generic && l->work.blocks_event_verification && l->written &&
        !l->got_reply && (l->state==WIRE_TX || l->state==WIRE_DRAIN ||
                         l->state==WIRE_RX);
}

static void reject_stale_event(struct bus *s,unsigned owner,struct pending_work *p,uint64_t now)
{
    enum ipc_status fenced=work_fence_status(s,&p->work);
    p->used=false;
    if(fenced==IPC_READ_FENCED) {
        ++s->read_fenced;
        trace_request("read_fenced",s,p->id,&p->work,(unsigned)fenced,s->read_fenced);
    }
    trace_refusal(s,owner,p->id,&p->work,fenced==IPC_OK?IPC_INVALID:fenced,REFUSAL_STALE_OR_FENCED_EVENT,now);
    simple(s,owner,p->id,fenced==IPC_OK?IPC_INVALID:fenced);
}

static void resolve_event_conflicts(struct bus *s,uint64_t now)
{
    if(!active_blocks_event_verification(s)) return;
    for(unsigned i=0;i<MAX_CLIENTS;i++) {
        struct client *c=&s->clients[i];
        if(c->fd<0) continue;
        for(unsigned j=0;j<WORK_SLOTS;j++) {
            struct pending_work *p=&c->pending[j];
            if(!p->used || !(p->work.request.flags&REQ_EVENT_VERIFY)) continue;
            // The existing bounded RX dispatch precedes this decision.
            // More readable bytes are not terminal proof: never let a
            // stream of unrelated or unparsed bytes defer protection.
            // A valid terminal beyond that batch is unknown, not absent.
            if(!revalidate_work(s,c,&p->work,&p->context)) {
                reject_stale_event(s,i,p,now);
                if(!s->healthy) return;
                if(c->fd<0) break;
                continue;
            }
            p->used=false;
            ++s->event_conflicts;
            trace_event_conflict(s,c,p,now);
            simple(s,i,p->id,IPC_LEASE_CONFLICT);
            if(!s->healthy) return;
            if(c->fd<0) break;
        }
    }
}

static uint64_t expire_pending(struct bus *s,uint64_t now)
{
    uint64_t next=0;
    for(unsigned i=0;i<MAX_CLIENTS;i++) {
        struct client *c=&s->clients[i];
        if(c->fd<0) continue;
        for(unsigned j=0;j<WORK_SLOTS;j++) {
            struct pending_work *p=&c->pending[j];
            if(!p->used) continue;
            if(p->work.safety==SAFETY_DRIVER_READY &&
               !revalidate_work(s,c,&p->work,&p->context)) {
                enum ipc_status fenced=work_fence_status(s,&p->work);
                p->used=false;
                simple(s,i,p->id,fenced==IPC_OK?IPC_INVALID:fenced);
                if(c->fd<0) break;
                continue;
            }
            if((p->work.request.flags&REQ_EVENT_VERIFY) &&
               !revalidate_work(s,c,&p->work,&p->context)) {
                reject_stale_event(s,i,p,now);
                if(!s->healthy) return 0;
                if(c->fd<0) break;
                continue;
            }
            if(now>=p->expiry_ns) {
                if(p->work.readiness_deadline) {
                    trace_readiness(s,p->id,c->generation,p->work.readiness_deadline,"driver",p->work.device.motor.address,IPC_NOT_READY);
                    p->used=false;
                    simple(s,i,p->id,IPC_NOT_READY);
                    if(c->fd<0) break;
                    continue;
                }
                if(p->work.critical) {
                    trace_refusal(s,i,p->id,&p->work,IPC_FAULT,REFUSAL_CRITICAL_QUEUE_DEADLINE,now);
                    bus_fault(s,FAULT_CRITICAL_DEADLINE);return 0;
                }
                p->used=false;
                s->queue_expiries++;
                ++s->pre_tx_deferred;
                trace_request("pre_tx_deferred",s,p->id,&p->work,IPC_DEFERRED,s->pre_tx_deferred);
                trace_refusal(s,i,p->id,&p->work,IPC_DEFERRED,REFUSAL_QUEUE_EXPIRED,now);
                simple(s,i,p->id,IPC_DEFERRED);
                if(c->fd<0) break;
            } else if(!next || p->expiry_ns<next) next=p->expiry_ns;
        }
    }
    return next;
}

/* No new grace period: an already verified, healthy normal read may
 * hold the existing exclusive lease for finite complete unrelated
 * chatter, but only inside its immutable original post-TX response
 * budget. A queued critical request takes precedence over this hold.
 * Do not defer delivery of signaled/confirmed faults or state events. */
static bool critical_waiting_before(const struct bus *s,uint64_t cutoff)
{
    if(s->waiting_session_id && s->waiting_session_priority &&
       s->waiting_session_deadline>=LAB_CRITICAL_LIMIT_NS &&
       s->waiting_session_deadline-LAB_CRITICAL_LIMIT_NS<cutoff) return true;
    for(unsigned i=0;i<MAX_CLIENTS;i++) {
        const struct client *c=&s->clients[i];
        if(c->fd<0) continue;
        for(unsigned j=0;j<WORK_SLOTS;j++)
            if(c->pending[j].used && c->pending[j].work.critical &&
               c->pending[j].enqueued_ns<cutoff) return true;
    }
    return false;
}

static bool healthy_chatter_read(const struct bus *s)
{
    const struct lease *l=&s->lease;
    return healthy_reply_for_chatter(s) && !s->session_token &&
           l->post_reply_unrelated && !l->post_reply_unknown &&
           l->outcome==PROBE_OK && !l->cancelled &&
           (l->tx_verified || s->synthetic_pty) &&
           !s->parser.partial.len && recovery_scope_live(s);
}

static uint64_t closure_limit(const struct bus *s,bool drained)
{
    const struct lease *l=&s->lease;
    return drained && l->deadline>l->close_deadline && healthy_chatter_read(s) &&
           !critical_waiting_before(s,UINT64_MAX)?
           l->deadline:l->close_deadline;
}

void tick(struct bus *s,uint64_t now)
{
    struct lease *l=&s->lease;
    uint64_t queue_deadline=expire_pending(s,now);
    (void)expire_output(s,now);
    if(!s->healthy) return;
    if(s->waiting_session_id && now>=s->waiting_session_deadline) {
        unsigned owner=s->waiting_session_owner;
        uint64_t id=s->waiting_session_id;
        s->waiting_session_id=0;
        simple(s,owner,id,IPC_CANCELLED);
    }
    // An expired reservation must never start another transaction. Do not
    // pretend the active transaction was aborted remotely; a transport
    // fault leaves the dirty journal to block unsafe restart/replay.
    if(s->session_token && now>=s->session_deadline) {
        bus_fault(s,FAULT_CRITICAL_DEADLINE);
        return;
    }
    if(!uart_empty(s) && s->healthy) read_uart(s,now);
    if(!s->healthy) return;
    struct k2_frame recovered;
    while (k2_expire_partial(&s->parser,now,PARTIAL_NS)) {
        if(l->state==WIRE_RX || l->state==WIRE_DRAIN || l->state==WIRE_CLOSING)
            l->malformed=true;
        parsed(s,K2_RX_INVALID,&recovered,OBS_PARTIAL,now);
    }
    if(l->state==WIRE_TX && now>=l->deadline) bus_fault(s,FAULT_TX_DEADLINE);
    tx_drain(s,now);
    if(l->state==WIRE_RX && now>=l->deadline) {
        l->outcome=(l->malformed || (l->rx_corruption && !l->got_reply))?PROBE_INVALID:
            l->got_reply||(l->generic && (l->op.collection ||
            l->work.response==RESPONSE_SILENT))?PROBE_OK:PROBE_TIMEOUT;
        begin_close(s,l,now);
    }
    uint64_t close_limit=0;
    if(l->state==WIRE_CLOSING) {
        bool drained=!s->parser.partial.len && uart_empty(s);
        if(!s->healthy)return;
        close_limit=closure_limit(s,drained);
        bool quiet=drained && now-s->last_activity>=s->quiet_ns;
        uint64_t quiet_at=s->last_activity+s->quiet_ns;
        // A delayed dispatch alone is not an occupied wire. For the
        // narrow extended hold the observed quiet boundary itself must
        // still fall inside the original immutable response deadline.
        if(l->held_for_unrelated && !recovery_scope_live(s)) {
            l->diagnostics.reasons|=DETAIL_SCOPE|DETAIL_AUTHORITY;
            bus_fault(s,FAULT_CONTROL);
            return;
        }
        if(quiet) {
            /* Actual quiet predates a newly queued critical request:
             * release immediately, then scheduler admits critical first.
             * A critical already waiting before quiet cannot authorize
             * an overdue hold. All applicable boundaries are immutable.
             */
            uint64_t limit=l->close_deadline;
            if(l->deadline>limit && healthy_chatter_read(s) &&
               !critical_waiting_before(s,quiet_at)) limit=l->deadline;
            if(quiet_at>limit) {
                bus_fault(s,FAULT_UNCLOSED_WIRE);
                return;
            }
            if(quiet_at>l->close_deadline) l->held_for_unrelated=true;
            close_lease(s);
        } else if(now>=close_limit) {
            bus_fault(s,FAULT_UNCLOSED_WIRE);
            return;
        } else if(now>=l->close_deadline && close_limit>l->close_deadline) {
            l->held_for_unrelated=true;
        }
    }
    if(!s->healthy) return;
    (void)lifecycle_cutoff(s,now);
    if(!s->healthy)return;
    resolve_event_conflicts(s,now);
    if(!s->healthy) return;
    uint64_t busy_deadline=defer_idle_line_busy(s,now);
    if(!s->healthy) return;
    admit(s,now);
    uint64_t next=0;
    if(l->state==WIRE_TX||l->state==WIRE_RX) next=l->deadline;
    if(l->state==WIRE_DRAIN) next=now+TX_CHECK_NS;
    if(l->state==WIRE_CLOSING|| (l->state==WIRE_IDLE&&
       (has_jobs(s) || (s->cfs_active && now-s->last_activity<s->quiet_ns))))
        next=s->last_activity+s->quiet_ns;
    if(l->state==WIRE_CLOSING && (!next || next>close_limit))
        next=close_limit;
    if(l->state==WIRE_CLOSING && now<l->close_deadline &&
       (!next || next>l->close_deadline)) next=l->close_deadline;
    if(s->parser.partial.len) {
        uint64_t partial_end=s->parser.started+PARTIAL_NS;
        if(!next || partial_end<next || next<=now) next=partial_end;
        if(l->state==WIRE_CLOSING && next>close_limit)
            next=close_limit;
    }
    if(busy_deadline && (!next || busy_deadline<next)) next=busy_deadline;
    if(queue_deadline && (!next || queue_deadline<next)) next=queue_deadline;
    uint64_t output_deadline=expire_output(s,mono_ns());
    if(!s->healthy) return;
    if(output_deadline && (!next || output_deadline<next)) next=output_deadline;
    if(s->session_token && (!next || s->session_deadline<next))
        next=s->session_deadline;
    if(s->waiting_session_id && (!next || s->waiting_session_deadline<next))
        next=s->waiting_session_deadline;
    if(s->cfs_active && s->cfs_deadline>now &&
       (!next || s->cfs_deadline<next)) next=s->cfs_deadline;
    if(next&&next<=now) next=now+1;
    set_timer(s,next);
}
