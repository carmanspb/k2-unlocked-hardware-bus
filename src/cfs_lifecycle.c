// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
//
// This file may be distributed under the terms of the GNU General Public
// License version 3 or later.
//
// Part of K2 Unlocked Hardware Bus.
// Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

#include "cfs_lifecycle.h"
#include <string.h>

static bool same_identity(const struct k2_identity *a, const struct k2_identity *b)
{
    return a->mode == b->mode && memcmp(a->uid, b->uid, K2_UID_SIZE) == 0;
}

static void changed(struct cfs_lifecycle *l)
{
    if (l->event_sequence != UINT64_MAX) ++l->event_sequence;
    else l->phase = CFS_LIFE_FAILED;
}

static bool current(const struct cfs_lifecycle *l,
                    const struct cfs_lifecycle_context *c)
{
    return c && c->epoch == l->epoch &&
        c->client_generation == l->client_generation &&
        c->cfs_generation == l->cfs_generation &&
        c->revision && c->revision >= l->last_revision;
}

static bool allowed(const struct cfs_lifecycle_task *t,
                    const struct cfs_lifecycle_context *c)
{
    switch (t->kind) {
    case CFS_TASK_INVENTORY:
        return t->inventory_op.op==K2_A2 ? c->observe : c->discover;
    case CFS_TASK_ASSIGNMENT:
        return t->wire.command==CFS_AUTO_QUERY ? c->observe && c->discover : c->assign;
    case CFS_TASK_POLICY: return c->policy;
    case CFS_TASK_PRESENCE: case CFS_TASK_HUB: case CFS_TASK_CACHE:
        return c->observe;
    }
    return false;
}

static void invalidate(struct cfs_lifecycle *l)
{
    for (size_t i=0; i<K2_DEVICE_MAX; ++i)
        l->devices[i] = (struct cfs_device_stage){0};
    changed(l);
}

void cfs_lifecycle_cancel(struct cfs_lifecycle *l)
{
    if (!l) return;
    /* This does not cancel or release an on-wire lease. The owner still
     * resolves its physical closure and invalidates downstream evidence. */
    l->phase = CFS_LIFE_FAILED;
    l->pending = false;
    l->admitted = false;
    cfs_assignment_cancel(&l->assignment);
    invalidate(l);
}

static void cancel_authority(struct cfs_lifecycle *l)
{
    cfs_lifecycle_cancel(l);
    /* A targeted recovery may be interrupted before admitting another
     * transaction. Its lost target stays revoked. Only a global transition
     * or genuinely ambiguous wire identity invalidates unrelated units. */
    if(!l->global_started) l->phase=CFS_LIFE_AUTHORITY_CANCELLED;
}

static void block_loader(struct cfs_lifecycle *l)
{
    cfs_lifecycle_cancel(l);
    // No global transition occurred. Known unaffected devices are retained
    // by the core, but this loader cannot be recovered during the job.
    if(!l->global_started) l->phase=CFS_LIFE_LOADER_BLOCKED;
}

bool cfs_lifecycle_terminal(const struct cfs_lifecycle *l)
{
    return l && (l->phase == CFS_LIFE_SETTLED || l->phase == CFS_LIFE_FAILED ||
                 l->phase == CFS_LIFE_IDENTITY_CHANGED ||
                 l->phase == CFS_LIFE_AUTHORITY_CANCELLED ||
                 l->phase == CFS_LIFE_LOADER_BLOCKED || l->phase == CFS_LIFE_EXPIRED);
}

enum cfs_expiry_result cfs_lifecycle_expire(struct cfs_lifecycle *l)
{
    if(!l)return CFS_EXPIRY_UNCERTAIN;
    if(l->admitted)return CFS_EXPIRY_WAIT_CLOSURE;
    /* A settled result not yet published when the cutoff is reached
     * must not become late success. Its fully settled topology is known
     * (including any global re-inventory), unlike mid-transition expiry. */
    bool settled=l->phase==CFS_LIFE_SETTLED;
    if(!settled && cfs_lifecycle_terminal(l))return CFS_EXPIRY_ALREADY_TERMINAL;
    bool uncertain=l->global_started && !settled;
    for(size_t i=0;i<K2_DEVICE_MAX;++i) {
        const struct cfs_assign_entry *e=&l->assignment.entries[i];
        if(!settled && e->valid && !e->verified &&
           (e->assigned || e->loader_allocated)) uncertain=true;
    }
    cfs_lifecycle_cancel(l);
    if(uncertain)return CFS_EXPIRY_UNCERTAIN;
    l->phase=CFS_LIFE_EXPIRED;
    changed(l);
    return CFS_EXPIRY_CLOSED;
}

bool cfs_lifecycle_init(struct cfs_lifecycle *l, uint8_t target,
                        const struct cfs_known_address *known,
                        const struct cfs_lifecycle_context *c,
                        uint64_t generation, bool policy_enabled,
                        bool startup_metadata)
{
    if (!l) return false;
    *l = (struct cfs_lifecycle){.phase=CFS_LIFE_FAILED};
    if (!c || !c->epoch || !c->client_generation || !c->cfs_generation ||
        !c->revision || !generation || target < 1 || target > K2_DEVICE_MAX ||
        !cfs_known_addresses_valid(known))
        return false;
    l->phase = CFS_LIFE_INVENTORY;
    l->epoch = c->epoch;
    l->inventory_generation = generation;
    l->client_generation = c->client_generation;
    l->cfs_generation = c->cfs_generation;
    l->last_revision = c->revision;
    l->target = target;
    l->policy_enabled = policy_enabled;
    l->startup_metadata = startup_metadata;
    if (known) memcpy(l->known, known, sizeof(l->known));
    inventory_init(&l->inventory,target);
    changed(l);
    return true;
}

bool cfs_lifecycle_retained_init(struct cfs_lifecycle *l,
                        const struct cfs_known_address *retained,
                        const struct cfs_lifecycle_context *c,
                        uint64_t generation)
{
    if(!retained) return false;
    uint8_t count=0;
    for(size_t i=0;i<K2_DEVICE_MAX;++i)
        if(retained[i].valid) ++count;
    if(!cfs_lifecycle_init(l,count?count:1,retained,c,generation,false,false))
        return false;
    l->retained_mode=true;
    if(!count) l->phase=CFS_LIFE_SETTLED;
    return true;
}

bool cfs_lifecycle_reclaim_init(struct cfs_lifecycle *l,
                        const struct cfs_known_address *retained,
                        uint8_t lost_mask,
                        const struct cfs_lifecycle_context *c,
                        uint64_t generation)
{
    if (!retained || !lost_mask || lost_mask > 0x0f) return false;
    uint8_t count=0, known_mask=0;
    for (size_t i=0;i<K2_DEVICE_MAX;++i) {
        if (!retained[i].valid) continue;
        ++count;
        known_mask |= (uint8_t)(1u<<i);
    }
    if ((lost_mask & known_mask)!=lost_mask ||
        !cfs_lifecycle_init(l,count,retained,c,generation,false,false))
        return false;
    l->reclaim_mode=true;
    l->lost_mask=lost_mask;
    return true;
}

static bool reclaim_uid_allowed(const struct cfs_lifecycle *l,
                                const struct k2_identity *id,
                                uint8_t address)
{
    if (!l->reclaim_mode && !l->retained_mode) return true;
    for (size_t i=0;i<K2_DEVICE_MAX;++i) {
        if (!l->known[i].valid || memcmp(l->known[i].uid,id->uid,K2_UID_SIZE))
            continue;
        if (!l->retained_mode && id->mode && !(l->lost_mask & (1u<<i)) && !l->global_started)
            return false;
        if (address==0xfe)
            return l->global_started || (l->lost_mask & (1u<<i));
        return address==i+1;
    }
    return false;
}

static bool bind(struct cfs_lifecycle *l, size_t index,
                 const struct k2_identity *id)
{
    if (id->mode || !reclaim_uid_allowed(l,id,(uint8_t)(index+1))) return false;
    struct cfs_device_stage *d = &l->devices[index];
    if (d->wire_verified) return same_identity(&d->identity,id);
    *d = (struct cfs_device_stage){
        .wire_verified = true, .driver_bound = true, .identity = *id,
        .inventory_generation = l->inventory_generation,
        .policy = (l->reclaim_mode || l->retained_mode) ? CFS_FACT_SKIPPED : CFS_FACT_PENDING,
        .presence = l->reclaim_mode ? CFS_FACT_SKIPPED : CFS_FACT_PENDING,
        .hub = l->startup_metadata ? CFS_FACT_PENDING : CFS_FACT_SKIPPED,
        .cache = l->startup_metadata ? CFS_FACT_PENDING : CFS_FACT_SKIPPED
    };
    /* Persisted identity is a soft reservation, never wire proof. Update it
     * only when the exact UID at this address has verified as App mode. */
    for (size_t j=0; j<K2_DEVICE_MAX; ++j)
        if (j != index && l->known[j].valid &&
            !memcmp(l->known[j].uid,id->uid,K2_UID_SIZE))
            l->known[j].valid = false;
    l->known[index].valid = true;
    memcpy(l->known[index].uid,id->uid,K2_UID_SIZE);
    changed(l);
    return true;
}

static bool bind_inventory(struct cfs_lifecycle *l)
{
    for (size_t i=0; i<K2_DEVICE_MAX; ++i) {
        struct inv_item *item = &l->inventory.addressed[i];
        if (item->status == INV_VERIFIED && !bind(l,i,&item->identity))
            return false;
    }
    return true;
}

static bool bind_assignment(struct cfs_lifecycle *l)
{
    for (size_t i=0; i<K2_DEVICE_MAX; ++i) {
        const struct cfs_assign_entry *entry = &l->assignment.entries[i];
        if (entry->valid && entry->verified && !bind(l,i,&entry->identity))
            return false;
    }
    return true;
}

static bool needs_assignment(const struct inventory *inventory)
{
    if (inventory->count) return true;
    for (size_t i=0; i<K2_DEVICE_MAX; ++i)
        if (inventory->addressed[i].status == INV_LOADER) return true;
    return false;
}

static bool inventory_complete(struct cfs_lifecycle *l)
{
    if (l->inventory.phase == INV_FAILED) {
        cfs_lifecycle_cancel(l);
        return false;
    }
    if (l->inventory.phase != INV_COMPLETE) return true;
    if (l->phase == CFS_LIFE_REINVENTORY) {
        if (!cfs_assignment_reconcile(
                 &l->assignment, &l->inventory, l->epoch,
                 l->inventory_generation,l->cfs_generation,
                 l->closed_not_observed,true) || !bind_assignment(l)) {
            l->phase=CFS_LIFE_FAILED; changed(l); return false;
        }
        l->phase=CFS_LIFE_ADDRESSING;
    } else if (needs_assignment(&l->inventory)) {
        if (!cfs_assignment_init(
                 &l->assignment,&l->inventory,l->known,l->epoch,
                 l->inventory_generation,l->cfs_generation,
                 l->closed_not_observed,true)) {
            l->phase=CFS_LIFE_FAILED; changed(l); return false;
        }
        if (l->reclaim_mode) {
            for (size_t i=0;i<K2_DEVICE_MAX;++i) {
                const struct cfs_assign_entry *entry=&l->assignment.entries[i];
                if(entry->valid && !reclaim_uid_allowed(
                    l,&entry->identity,(uint8_t)(i+1))) {
                    cfs_lifecycle_cancel(l); return false;
                }
            }
        }
        l->assignment_active=true;
        l->phase=CFS_LIFE_ADDRESSING;
    } else {
        l->phase=CFS_LIFE_GATHERING;
    }
    changed(l);
    return true;
}

static bool plan_device(struct cfs_lifecycle *l,
                        const struct cfs_lifecycle_context *c)
{
    /* Broadcast invalidation requires reconciliation before any old device
     * becomes eligible again. */
    if (l->phase == CFS_LIFE_REINVENTORY) return false;
    for (size_t j=0; j<K2_DEVICE_MAX; ++j) {
        size_t i = ((size_t)l->next_device + j) % K2_DEVICE_MAX;
        struct cfs_device_stage *d=&l->devices[i];
        if (!d->wire_verified || !d->driver_bound) continue;
        uint8_t p[2]={0};
        size_t n=0;
        uint8_t command=0;
        if (d->policy == CFS_FACT_PENDING && c->policy) {
            l->task.kind=CFS_TASK_POLICY; command=0x0d;
            p[1]=(uint8_t)l->policy_enabled; n=2;
        } else if ((d->policy != CFS_FACT_OBSERVED &&
                    !(l->retained_mode && d->policy==CFS_FACT_SKIPPED)) ||
                   !c->observe) continue;
        else if (d->presence == CFS_FACT_PENDING) {
            l->task.kind=CFS_TASK_PRESENCE; command=0x08; n=1;
        } else if (d->presence != CFS_FACT_OBSERVED) continue;
        else if (d->hub == CFS_FACT_PENDING) {
            l->task.kind=CFS_TASK_HUB; command=0x08; p[0]=1; n=1;
        } else if (d->cache == CFS_FACT_PENDING) {
            if (d->hub != CFS_FACT_OBSERVED || !d->slot_mask) {
                d->cache=CFS_FACT_SKIPPED; changed(l); continue;
            }
            l->task.kind=CFS_TASK_CACHE; command=0x02; p[0]=d->slot_mask; n=1;
        } else continue;
        l->next_device=(uint8_t)((i+1)%K2_DEVICE_MAX);
        return k2_build_frame((uint8_t)(i+1),0xff,command,p,n,&l->task.request);
    }
    return false;
}

static bool next_topology(struct cfs_lifecycle *l,
                          const struct cfs_lifecycle_context *c)
{
    switch(l->phase) {
    case CFS_LIFE_INVENTORY: case CFS_LIFE_REINVENTORY:
        if (l->retained_mode) {
            while (l->inventory.phase == INV_ADDR &&
                   l->inventory.address <= K2_DEVICE_MAX &&
                   !l->known[l->inventory.address-1].valid)
                ++l->inventory.address;
            if (l->inventory.phase != INV_ADDR ||
                l->inventory.address > K2_DEVICE_MAX) {
                l->phase=CFS_LIFE_GATHERING; changed(l); return false;
            }
        }
        l->task.kind=CFS_TASK_INVENTORY;
        if (!inventory_next(&l->inventory,&l->task.inventory_op)) return false;
        if (!allowed(&l->task,c)) return false;
        return k2_adapter_for(l->task.inventory_op.op)->request(
            &l->task.inventory_op,&l->task.request);
    case CFS_LIFE_ADDRESSING: {
        // After an exact A0 ACK, addressed A2 is read-only verification,
        // not another topology mutation. Motor startup may briefly occupy
        // its independent motion queue without invalidating the CFS identity.
        bool verification_pending=false;
        if(!l->assignment.transition_required && c->observe && c->discover) {
            for(size_t i=0;i<K2_DEVICE_MAX;i++) {
                const struct cfs_assign_entry *e=&l->assignment.entries[i];
                if(e->valid && e->assigned && !e->verified && !e->identity.mode)
                    verification_pending=true;
            }
        }
        if (!c->assign && !verification_pending) return false;
        if (l->assignment.transition_required && !c->global_reclaim) {
            // The loader allocation is useful only with current authority
            // for the global transition. Startup can wait for actual idle;
            // runtime reclaim must stop rather than block a paused job.
            if(l->reclaim_mode) block_loader(l);
            return false;
        }
        enum cfs_assign_action action=cfs_assignment_next(
            &l->assignment,l->epoch,l->inventory_generation,l->cfs_generation,
            true,&l->task.request);
        if (l->assignment.state == CFS_ASSIGN_FAILED) {
            l->phase=CFS_LIFE_FAILED; changed(l); return false;
        }
        if (l->assignment.state == CFS_ASSIGN_COMPLETE) {
            l->phase=CFS_LIFE_GATHERING; changed(l); return false;
        }
        if (action != CFS_ASSIGN_TRANSMIT) return false;
        l->task.kind=CFS_TASK_ASSIGNMENT;
        if (l->task.request.bytes[1]==0xff && !c->global_reclaim) {
            if(l->reclaim_mode) block_loader(l);
            return false;
        }
        return true;
    }
    default: return false;
    }
}

static bool facts_pending(const struct cfs_lifecycle *l)
{
    for (size_t i=0; i<K2_DEVICE_MAX; ++i) {
        const struct cfs_device_stage *d=&l->devices[i];
        if (d->wire_verified && (d->policy==CFS_FACT_PENDING ||
            d->presence==CFS_FACT_PENDING || d->hub==CFS_FACT_PENDING ||
            d->cache==CFS_FACT_PENDING)) return true;
    }
    return false;
}

bool cfs_lifecycle_next(struct cfs_lifecycle *l,
                        const struct cfs_lifecycle_context *c,
                        struct cfs_lifecycle_task *task)
{
    if (!l || !task || cfs_lifecycle_terminal(l)) return false;
    if (!current(l,c)) {
        cfs_lifecycle_cancel(l);
        return false;
    }
    l->last_revision=c->revision;
    if(l->reclaim_mode && !l->admitted && (!c->discover || !c->assign)) {
        cancel_authority(l); return false;
    }
    if (l->pending) {
        if (l->admitted || !allowed(&l->task,c)) return false;
        if(l->task.kind==CFS_TASK_ASSIGNMENT &&
           l->assignment.transition_required && !c->global_reclaim) {
            if(l->reclaim_mode) block_loader(l);
            return false;
        }
        *task=l->task;
        return true;
    }
    l->task=(struct cfs_lifecycle_task){0};
    bool planned=false;
    /* Alternate finite per-device state and topology tasks. This is stage
     * progress ordering only; the physical arbiter can grant higher priority
     * motor or other safe requests before admitting either kind. */
    if (l->prefer_device) planned=plan_device(l,c);
    if (!planned) planned=next_topology(l,c);
    if (!planned && !cfs_lifecycle_terminal(l)) planned=plan_device(l,c);
    if (!planned) {
        if (l->phase==CFS_LIFE_GATHERING && !facts_pending(l)) {
            l->phase=CFS_LIFE_SETTLED; changed(l);
        }
        return false;
    }
    if (l->last_id==UINT64_MAX || !cfs_describe_frame(&l->task.request,&l->task.wire)) {
        cfs_lifecycle_cancel(l);
        return false;
    }
    l->task.id=++l->last_id;
    l->task.epoch=l->epoch;
    l->task.inventory_generation=l->inventory_generation;
    l->task.client_generation=l->client_generation;
    l->task.cfs_generation=l->cfs_generation;
    l->pending=true;
    l->admitted=false;
    l->malformed=false;
    l->got_reply=false;
    l->response_count=0;
    l->first_reply=(struct k2_frame){0};
    l->response_identity=(struct k2_identity){0};
    *task=l->task;
    return true;
}

bool cfs_lifecycle_admit(struct cfs_lifecycle *l,uint64_t id,
                         const struct cfs_lifecycle_context *c)
{
    if (!l || !l->pending || l->admitted || l->task.id!=id ||
        !current(l,c)) return false;
    if(l->reclaim_mode && (!c->discover || !c->assign)) {
        cancel_authority(l); return false;
    }
    if(!allowed(&l->task,c)) return false;
    if (l->task.kind==CFS_TASK_ASSIGNMENT &&
        l->assignment.transition_required && !c->global_reclaim) {
        if(l->reclaim_mode) block_loader(l);
        return false;
    }
    l->last_revision=c->revision;
    l->admitted_revision=c->revision;
    l->admitted_operation_epoch=c->operation_epoch;
    l->admitted_path_epoch=c->path_epoch;
    l->admitted_identity_epoch=c->identity_epoch;
    l->admitted=true;
    if(l->task.wire.mutation) l->mutation_started=true;
    if(l->task.kind==CFS_TASK_POLICY)
        ++l->devices[l->task.wire.address-1].policy_attempts;
    /* The global action must revoke old CFS wire facts before TX. Stage
     * readiness remains unavailable throughout the fresh collection. */
    if (l->task.kind==CFS_TASK_ASSIGNMENT && l->task.wire.global_scope) {
        l->global_started=true;
        invalidate(l);
    }
    changed(l);
    return true;
}

enum cfs_reply_result cfs_lifecycle_observe(struct cfs_lifecycle *l,
                                             uint64_t id,
                                             const struct k2_frame *reply)
{
    if (!l || !l->admitted || !l->pending || id!=l->task.id)
        return CFS_REPLY_UNRELATED;
    struct k2_identity identity={0};
    enum cfs_reply_result result=cfs_classify_reply(&l->task.wire,reply,&identity);
    if (result==CFS_REPLY_INVALID) l->malformed=true;
    if (result!=CFS_REPLY_MATCHED) return result;
    if (l->task.kind==CFS_TASK_INVENTORY &&
        !reclaim_uid_allowed(l,&identity,l->task.wire.address)) {
        if(l->retained_mode) {
            /* Valid correlated reply proving replacement is not parser
             * corruption. Preserve actual wire closure and report identity
             * conflict explicitly after the lease settles. */
            l->phase=CFS_LIFE_IDENTITY_CHANGED;
            return CFS_REPLY_MATCHED;
        }
        l->malformed=true;
        return CFS_REPLY_INVALID;
    }
    if (l->task.wire.kind==CFS_DISCOVERY_COLLECTION) {
        if (l->task.kind!=CFS_TASK_INVENTORY ||
            !inventory_observe(&l->inventory,&l->task.inventory_op,&identity)) {
            l->malformed=true;
            return CFS_REPLY_INVALID;
        }
        l->got_reply=true;
        return CFS_REPLY_MATCHED;
    }
    if (l->got_reply) {
        bool same=reply->len==l->first_reply.len &&
                  !memcmp(reply->bytes,l->first_reply.bytes,reply->len);
        if (!same) {
            l->malformed=true;
            return CFS_REPLY_INVALID;
        }
        if (l->task.wire.kind==CFS_ASSIGN_COLLECTION) {
            if (l->response_count>=l->task.wire.expected_replies) {
                l->malformed=true; return CFS_REPLY_INVALID;
            }
            ++l->response_count;
        }
        return CFS_REPLY_MATCHED;
    }
    l->got_reply=true;
    l->response_count=1;
    l->first_reply=*reply;
    l->response_identity=identity;
    if (l->task.kind==CFS_TASK_INVENTORY &&
        !inventory_observe(&l->inventory,&l->task.inventory_op,&identity)) {
        l->malformed=true;
        return CFS_REPLY_INVALID;
    }
    return CFS_REPLY_MATCHED;
}

static void settle_device(struct cfs_lifecycle *l, bool ok)
{
    struct cfs_device_stage *d=&l->devices[l->task.wire.address-1];
    if (!ok && l->got_reply) {
        d->error_valid=true;
        d->error_status=l->first_reply.bytes[3];
    }
    switch(l->task.kind) {
    case CFS_TASK_POLICY:
        d->policy=ok ? CFS_FACT_OBSERVED:CFS_FACT_FAILED;
        if(!ok) d->presence=d->hub=d->cache=CFS_FACT_SKIPPED;
        break;
    case CFS_TASK_PRESENCE:
        d->presence=ok ? CFS_FACT_OBSERVED:CFS_FACT_FAILED;
        if(ok) d->slot_mask=l->first_reply.bytes[5];
        else d->hub=d->cache=CFS_FACT_SKIPPED;
        break;
    case CFS_TASK_HUB:
        d->hub=ok ? CFS_FACT_OBSERVED:CFS_FACT_FAILED;
        if(ok) d->hub_mask=l->first_reply.bytes[5];
        else d->cache=CFS_FACT_SKIPPED;
        break;
    case CFS_TASK_CACHE:
        d->cache=ok ? CFS_FACT_OBSERVED:CFS_FACT_FAILED;
        if(ok) d->cache_reply=l->first_reply;
        break;
    default: break;
    }
    changed(l);
}

bool cfs_lifecycle_finish(struct cfs_lifecycle *l, uint64_t id,
                          const struct cfs_lifecycle_context *c,
                          enum probe_result outcome,
                          bool closure_proven, bool tx_complete)
{
    if (!l || !l->admitted || !l->pending || id!=l->task.id) return false;
    l->pending=false; l->admitted=false;
    if (!current(l,c) || c->revision<l->admitted_revision ||
        outcome==PROBE_CANCELLED) {
        cfs_lifecycle_cancel(l);
        return false;
    }
    l->last_revision=c->revision;
    bool same_authority=c->operation_epoch==l->admitted_operation_epoch &&
        c->path_epoch==l->admitted_path_epoch &&
        c->identity_epoch==l->admitted_identity_epoch;
    if(l->task.wire.mutation && !same_authority) {
        cfs_lifecycle_cancel(l);
        return false;
    }
    if(l->phase==CFS_LIFE_IDENTITY_CHANGED) {
        invalidate(l);
        return false;
    }
    if(!closure_proven || !tx_complete) {
        cfs_lifecycle_cancel(l);
        return false;
    }
    if(l->malformed) outcome=PROBE_INVALID;
    if(l->reclaim_mode && (!c->discover || !c->assign) &&
       outcome!=PROBE_INVALID && !l->global_started) {
        /* Current admitted lease is physically closed, so the lost target
         * may remain uncertain but unrelated retained scopes are untouched. */
        cancel_authority(l);
        return false;
    }
    switch(l->task.kind) {
    case CFS_TASK_INVENTORY: {
        /* Missing replies may advance inventory only with independently
         * proven negative-scope closure. */
        if(l->task.inventory_op.op==K2_A2) {
            if(outcome==PROBE_TIMEOUT && !l->got_reply)
                l->closed_not_observed |= (uint8_t)(1u<<(l->task.wire.address-1));
            else if((outcome==PROBE_OK)!=l->got_reply) outcome=PROBE_INVALID;
        }
        inventory_finish(&l->inventory,&l->task.inventory_op,outcome);
        if(l->phase!=CFS_LIFE_REINVENTORY && !bind_inventory(l)) {
            cfs_lifecycle_cancel(l); return false;
        }
        l->prefer_device=true;
        if(l->retained_mode) {
            if(l->inventory.phase==INV_FAILED) {
                cfs_lifecycle_cancel(l); return false;
            }
            if(l->inventory.phase!=INV_ADDR) {
                l->phase=CFS_LIFE_GATHERING; changed(l);
            }
            return true;
        }
        return inventory_complete(l);
    }
    case CFS_TASK_ASSIGNMENT: {
        bool global=l->task.wire.global_scope;
        bool success=global ? outcome==PROBE_OK || outcome==PROBE_TIMEOUT:
            outcome==PROBE_OK && l->got_reply &&
            (l->task.wire.kind!=CFS_ASSIGN_COLLECTION ||
             (l->response_count>=1 &&
              l->response_count<=l->task.wire.expected_replies));
        // Admission authorized the bytes that already crossed the wire.
        // Do not retroactively turn a closed, correlated A0 ACK into a
        // failed mutation solely because another startup stage occupied
        // the motor queue. Same scope/generation and current discovery
        // authority are still required; further mutation waits for idle.
        bool completed_startup_assignment=!l->reclaim_mode && !global &&
            l->task.wire.command==CFS_AUTO_ASSIGN && same_authority &&
            c->observe && c->discover;
        if ((!allowed(&l->task,c) && !completed_startup_assignment) ||
            (global && !c->global_reclaim)) success=false;
        if(!cfs_assignment_finish(&l->assignment,success,closure_proven,
                                   global?NULL:&l->response_identity)) {
            l->phase=CFS_LIFE_FAILED; changed(l); return false;
        }
        if(!global && l->task.wire.command==CFS_AUTO_ASSIGN &&
           !l->response_identity.mode && l->task.wire.response_address>=1 &&
           l->task.wire.response_address<=K2_DEVICE_MAX)
            l->reassigned_mask|=(uint8_t)(1u<<(l->task.wire.response_address-1));
        if(global) {
            l->reassigned_mask=0;
            if(l->inventory_generation==UINT64_MAX) {
                cfs_lifecycle_cancel(l); return false;
            }
            ++l->inventory_generation;
            inventory_init(&l->inventory,l->target);
            l->closed_not_observed=0;
            l->phase=CFS_LIFE_REINVENTORY;
        } else if(!bind_assignment(l)) {
            cfs_lifecycle_cancel(l); return false;
        }
        l->prefer_device=true;
        changed(l);
        return true;
    }
    default: {
        bool ok=outcome==PROBE_OK && l->got_reply && l->first_reply.bytes[3]==0;
        if (l->task.kind==CFS_TASK_POLICY) {
            if(!allowed(&l->task,c)) ok=false;

        }
        settle_device(l,ok);
        l->prefer_device=false;
        return true;
    }
    }
}
