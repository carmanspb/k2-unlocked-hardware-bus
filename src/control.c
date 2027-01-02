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
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

bool owner_live(const struct bus *s)
{
    const struct client *c = &s->clients[s->lease.owner];
    return c->fd >= 0 && c->generation == s->lease.generation &&
           (s->lease.generic || c->request_id == s->lease.id);
}

void drop_client(struct bus *s, unsigned i)
{
    struct client *c = &s->clients[i];
    if (c->fd < 0) return;
    if (s->lease.state != WIRE_IDLE && s->lease.owner == i &&
        s->lease.generation == c->generation)
        s->lease.cancelled = true;
    if (s->inventory_owner == (int)i) {
        s->inventory_current = false;
        if (s->lease.state == WIRE_IDLE || s->lease.owner != i ||
            s->lease.generation != c->generation)
            s->inventory_owner = -1;
    }
    if (s->klipper_owner==(int)i) {
        s->klipper_owner=-1;
        // Unknown authenticated owner state cannot authorize any further
        // mutation. No silent reconnection/replay.
        if(s->protocol_mode) bus_fault(s,FAULT_OWNER_LOST);
    }
    close(c->fd);
    *c = (struct client){ .fd = -1 };
}

static void complete_quiesce(struct bus *s,unsigned i)
{
    struct client *c=&s->clients[i];
    c->quiesce_id=0;
    c->klipper=false;
    c->context=(struct k2_context){0};
    s->klipper_owner=-1;
    s->verified_motors=0;
    s->verified_belts=0;
    s->cfs_verified_mask=0;
    // A clean idle release invalidates the old principal's retained
    // topology as well as current verification. A fresh owner must
    // discover its own CFS identities before using runtime reclaim.
    s->cfs_retained_mask=0;
    if(!s->fixture_capabilities) {
        s->expected_motors=0;
        s->expected_belts=0;
        s->capabilities_bound=false;
    }
}

static void control_failure(struct bus *s,unsigned i)
{
    if(s->clients[i].klipper) bus_fault(s,FAULT_CONTROL);
    drop_client(s,i);
}

void flush_output(struct bus *s,unsigned i)
{
    struct client *c=&s->clients[i];
    for(unsigned n=0;n<4 && c->out_count;n++) {
        struct outbound *o=&c->out[c->out_head];
        if(mono_ns()>=o->deadline) {control_failure(s,i);return;}
        ssize_t sent=send(c->fd,o->bytes,o->size,MSG_DONTWAIT|MSG_NOSIGNAL);
        if(sent<0 && (errno==EAGAIN || errno==EWOULDBLOCK || errno==EINTR)) return;
        if(sent!=(ssize_t)o->size) {control_failure(s,i);return;}
        bool quiesce_ack=o->quiesce_ack;
        c->out_head=(c->out_head+1)%OUT_SLOTS;
        c->out_count--;
        if(quiesce_ack) complete_quiesce(s,i);
    }
    if(!c->out_count && c->fd>=0 &&
       !watch(s,c->fd,EPOLLIN|EPOLLRDHUP|EPOLLERR,client_key(i,c->generation),EPOLL_CTL_MOD))
        control_failure(s,i);
}

void reply(struct bus *s, unsigned i, const struct ipc_packet *p)
{
    uint8_t bytes[IPC_MAX];
    size_t len=ipc_encode(p,bytes);
    struct client *c=&s->clients[i];
    if(c->fd<0) return;
    if(!len) {control_failure(s,i);return;}
    bool quiesce_ack=c->quiesce_id && p->id==c->quiesce_id &&
        p->kind==IPC_COMPLETE && p->result==IPC_OK;
    if(!c->out_count) {
        ssize_t sent=send(c->fd,bytes,len,MSG_DONTWAIT|MSG_NOSIGNAL);
        if(sent==(ssize_t)len) {if(quiesce_ack) complete_quiesce(s,i);return;}
        if(sent>=0 || (errno!=EAGAIN && errno!=EWOULDBLOCK && errno!=EINTR)) {
            control_failure(s,i);return;
        }
    }
    unsigned limit=p->kind==IPC_FAULT_EVENT?OUT_SLOTS:OUT_SLOTS-1;
    if(c->out_count>=limit) {control_failure(s,i);return;}
    unsigned tail=(c->out_head+c->out_count)%OUT_SLOTS;
    struct outbound *o=&c->out[tail];
    o->size=(uint16_t)len;
    o->quiesce_ack=quiesce_ack;
    o->deadline=mono_ns()+TX_TIMEOUT_NS;
    memcpy(o->bytes,bytes,len);
    c->out_count++;
    if(!watch(s,c->fd,EPOLLIN|EPOLLOUT|EPOLLRDHUP|EPOLLERR,client_key(i,c->generation),EPOLL_CTL_MOD))
        control_failure(s,i);
}

uint64_t expire_output(struct bus *s,uint64_t now)
{
    uint64_t next=0;
    for(unsigned i=0;i<MAX_CLIENTS;i++) {
        struct client *c=&s->clients[i];
        if(c->fd<0 || !c->out_count) continue;
        uint64_t deadline=c->out[c->out_head].deadline;
        if(now>=deadline) control_failure(s,i);
        else if(!next || deadline<next) next=deadline;
    }
    return next;
}

void send_fault_event(struct bus *s)
{
    if(s->klipper_owner<0) return;
    unsigned i=(unsigned)s->klipper_owner;
    struct client *c=&s->clients[i];
    if(c->fd<0 || !c->klipper) return;
    struct ipc_packet p={.kind=IPC_FAULT_EVENT,.result=IPC_FAULT,.id=2,.size=33};
    k2_put_le(p.payload,s->epoch,8);
    k2_put_le(p.payload+8,c->generation,8);
    k2_put_le(p.payload+16,s->lease.state==WIRE_IDLE?0:s->lease.id,8);
    k2_put_le(p.payload+24,s->session_token,8);
    p.payload[32]=(uint8_t)(s->fault_reason?s->fault_reason:FAULT_INTERNAL);
    reply(s,i,&p);
}

void simple(struct bus *s, unsigned i, uint64_t id, enum ipc_status status)
{
    struct ipc_packet p = {.kind = IPC_COMPLETE, .result = status, .id = id};
    reply(s, i, &p);
}

void accept_client(struct bus *s)
{
    int fd = accept4(s->listener, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0) return;
    struct ucred peer;
    socklen_t len = sizeof(peer);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) || peer.uid != s->uid ||
        (s->strict_temt && peer.gid!=getegid())) {
        close(fd);
        return;
    }
    for (unsigned i = 0; i < MAX_CLIENTS; i++) {
        if (s->clients[i].fd >= 0) continue;
        s->clients[i] = (struct client){ .fd = fd,
            .generation = ++s->next_generation };
        if (!watch(s, fd, EPOLLIN | EPOLLRDHUP | EPOLLERR, client_key(i,s->clients[i].generation), EPOLL_CTL_ADD))
            drop_client(s, i);
        return;
    }
    close(fd);
}

void inventory_packet(struct bus *s, unsigned i, enum ipc_status status)
{
    struct inventory *in = &s->inventory;
    struct ipc_packet p = {.kind=IPC_COMPLETE, .result=status,
                           .id=s->clients[i].request_id};
    // Whole fixed bounded report: four addressed slots and four unassigned slots.
    p.payload[0] = in->target;
    p.payload[1] = in->rounds;
    p.payload[2] = (uint8_t)in->count;
    p.payload[3] = (uint8_t)(in->overflow | (in->conflict << 1));
    size_t pos = 4;
    for (size_t k=0; k<K2_DEVICE_MAX; k++) {
        p.payload[pos++] = in->addressed[k].status;
        p.payload[pos++] = in->addressed[k].identity.mode;
        memcpy(p.payload+pos, in->addressed[k].identity.uid, K2_UID_SIZE);
        pos += K2_UID_SIZE;
    }
    for (size_t k=0; k<in->count; k++) {
        p.payload[pos++] = in->unassigned[k].mode;
        memcpy(p.payload+pos, in->unassigned[k].uid, K2_UID_SIZE);
        pos += K2_UID_SIZE;
    }
    p.size = (uint16_t)pos;
    s->clients[i].job = JOB_NONE;
    s->inventory_owner = -1;
    s->inventory_current = status == IPC_OK;
    reply(s, i, &p);
}

static void start_inventory(struct bus *s, unsigned i, const struct ipc_packet *p)
{
    if (p->size != 1 || p->payload[0] < 1 || p->payload[0] > K2_DEVICE_MAX) {
        simple(s, i, p->id, IPC_INVALID); return;
    }
    if (s->inventory_owner >= 0 || s->clients[i].job != JOB_NONE) {
        simple(s, i, p->id, IPC_BUSY); return;
    }
    // This read-only slice has no independent wire-correlation proof for
    // identical replies from prior timed-out probes. Refuse a new scan rather
    // than treating a guessed delay as proof of closure.
    bool persisted=blocked_key(s,(struct wire_key){.address=0xfe,.function=0xa1});
    for(unsigned a=1;a<=K2_DEVICE_MAX;a++)
        persisted|=blocked_key(s,(struct wire_key){.address=(uint8_t)a,.function=0xa2});
    if (persisted || s->quarantined_a2 || s->quarantined_a1) {
        simple(s, i, p->id, IPC_AMBIGUOUS); return;
    }
    inventory_init(&s->inventory, p->payload[0]);
    s->inventory_owner = (int)i;
    s->inventory_current = false;
    s->clients[i].job = JOB_INVENTORY;
    s->clients[i].request_id = p->id;
    s->clients[i].cancelled = false;
}

static void start_state(struct bus *s, unsigned i, const struct ipc_packet *p)
{
    unsigned a = p->size == 1 ? p->payload[0] : 0;
    if (!a || a > K2_DEVICE_MAX ||
        s->inventory.addressed[a-1].status != INV_VERIFIED ||
        (!s->inventory_current && s->inventory_owner < 0) ||
        (s->quarantined_state & (1u<<(a-1))) ||
        blocked_key(s,(struct wire_key){.address=(uint8_t)a,.function=0x0a})) {
        simple(s, i, p->id, IPC_INVALID); return;
    }
    if (s->clients[i].job != JOB_NONE) {
        simple(s, i, p->id, IPC_BUSY); return;
    }
    s->clients[i].job = JOB_STATE;
    s->clients[i].address = (uint8_t)a;
    s->clients[i].request_id = p->id;
    s->clients[i].cancelled = false;
}

static void cancel(struct bus *s, unsigned i, const struct ipc_packet *p)
{
    struct client *c = &s->clients[i];
    if (p->size != 8) { simple(s,i,p->id,IPC_INVALID); return; }
    uint64_t id = 0;
    for (unsigned j=0;j<8;j++) id |= (uint64_t)p->payload[j]<<(j*8);
    if(s->waiting_session_id==id && s->waiting_session_generation==c->generation) {
        s->waiting_session_id=0;
        simple(s,i,id,IPC_CANCELLED);
        simple(s,i,p->id,IPC_OK);
        return;
    }
    if(s->cfs_active && s->cfs_owner==i && s->cfs_request_id==id) {
        if(s->lease.lifecycle && s->lease.state!=WIRE_IDLE) s->lease.cancelled=true;
        else {cfs_lifecycle_cancel(&s->cfs);s->cfs_active=false;simple(s,i,id,IPC_CANCELLED);}
        simple(s,i,p->id,IPC_OK);
        return;
    }
    for(unsigned j=0;j<WORK_SLOTS;j++) {
        if(c->pending[j].used && c->pending[j].id==id) {
            c->pending[j].used=false;
            simple(s,i,id,IPC_CANCELLED);
            simple(s,i,p->id,IPC_OK);
            return;
        }
    }
    if(s->lease.generic && s->lease.state!=WIRE_IDLE &&
       s->lease.id==id && s->lease.generation==c->generation) {
        s->lease.cancelled=true;
        simple(s,i,p->id,IPC_OK);
        return;
    }
    if (c->job == JOB_NONE || c->request_id != id) {
        simple(s,i,p->id,IPC_INVALID); return;
    }
    c->cancelled = true;
    if (s->lease.state != WIRE_IDLE && s->lease.owner == i &&
        s->lease.generation == c->generation)
        s->lease.cancelled = true;
    simple(s,i,p->id,IPC_OK);
}

static void generation_reply(struct bus *s,unsigned i,uint64_t id)
{
    struct ipc_packet p={.kind=IPC_COMPLETE,.id=id,.size=16};
    k2_put_le(p.payload,s->epoch,8);
    k2_put_le(p.payload+8,s->clients[i].generation,8);
    reply(s,i,&p);
}

static void register_client(struct bus *s,unsigned i,const struct ipc_packet *p)
{
    struct client *c=&s->clients[i];
    if(!p->size) {
        c->hello=true;
        simple(s,i,p->id,IPC_OK);
    } else if(s->protocol_mode && p->payload[0]=='K' &&
              s->klipper_owner<0 && (p->size==3 || (!s->strict_temt && p->size==1))) {
        /* Authenticated configured capabilities, frozen for the principal
         * generation. A fixture model may check them; normal transport
         * has no model name and no device family inferred from a board. */
        if(p->size==3) {
            uint8_t motors=p->payload[1],belts=p->payload[2];
            if((motors&~0x0fu) || (belts&~0x03u) ||
               (motors&0x03u)!=0x03u ||
               (s->capabilities_bound &&
                (s->expected_motors!=motors || s->expected_belts!=belts))) {
                simple(s,i,p->id,IPC_INVALID);
                return;
            }
            s->expected_motors=motors;
            s->expected_belts=belts;
            s->capabilities_bound=true;
        }
        c->hello=true;
        c->klipper=true;
        s->klipper_owner=(int)i;
        struct ipc_packet state={.kind=IPC_COMPLETE,.id=p->id,.size=28};
        k2_put_le(state.payload,s->epoch,8);
        k2_put_le(state.payload+8,c->generation,8);
        k2_put_le(state.payload+16,1,8);
        state.payload[24]=s->verified_motors;
        state.payload[25]=s->cfs_verified_mask;
        state.payload[26]=s->expected_motors;
        state.payload[27]=s->expected_belts;
        reply(s,i,&state);
    } else simple(s,i,p->id,IPC_INVALID);
}

static struct wire_key work_key(const struct k2_work *w)
{
    return (struct wire_key){
        .address=w->family==FAMILY_CFS?w->device.cfs.response_address:
                 w->device.motor.address,
        .function=w->request.frame.bytes[4],
    };
}

bool blocked_key(const struct bus *s,struct wire_key k)
{
    for(unsigned i=0;i<s->quarantine_count;i++)
        if(s->quarantine[i].address==k.address &&
           (s->quarantine[i].function==k.function ||
            s->quarantine[i].function==JOURNAL_WILDCARD_FUNCTION)) return true;
    return false;
}

static bool quarantined(const struct bus *s,const struct k2_work *w)
{
    return blocked_key(s,work_key(w));
}

enum ipc_status work_fence_status(const struct bus *s,const struct k2_work *w)
{
    if(w->family==FAMILY_MOTOR && w->device.motor.action==MOTOR_WAKE)
        for(unsigned i=0;i<s->quarantine_count;i++)
            if(s->quarantine[i].address>=0x81 && s->quarantine[i].address<=0x84)
                return IPC_AMBIGUOUS;
    if(!quarantined(s,w)) return IPC_OK;
    // A read blocked by a prior mutation wildcard still sent no bytes.
    // Keep the wildcard itself unchanged; do not report an admitted read.
    return w->mutation?IPC_AMBIGUOUS:IPC_READ_FENCED;
}

void quarantine_key(struct bus *s,struct wire_key k)
{
    if(blocked_key(s,k)) return;
    if(s->quarantine_count==QUARANTINE_SLOTS) {
        bus_fault(s,FAULT_UNCLOSED_WIRE);
        return;
    }
    s->quarantine[s->quarantine_count++]=k;
}

void quarantine(struct bus *s,const struct k2_work *w)
{
    struct wire_key k=work_key(w);
    if(w->mutation) k.function=JOURNAL_WILDCARD_FUNCTION;
    quarantine_key(s,k);
}

static bool mutation_allowed(const struct bus *s,const struct client *c,
                             const struct k2_work *w)
{
    // A model and current verified device scope are required; an IPC
    // role claim alone is not mutation authority.
    if(!s->expected_motors) return false;
    if(w->family==FAMILY_MOTOR) {
        const struct k2_motor_op *m=&w->device.motor;
        if(m->action==MOTOR_WAKE)
            return (c->context.flags&CTX_STRAP_HELD)!=0;
        if(m->action==MOTOR_BELT_WRITE)
            return (s->expected_belts&s->verified_belts&
                    (1u<<(m->address-0x21)))!=0;
        if(m->address<0x81||m->address>0x84) return false;
        return (s->verified_motors&(1u<<(m->address-0x81)))!=0;
    }
    const struct cfs_wire_op *f=&w->device.cfs;
    // Native lifecycle has exclusive authority for topology changes.
    if(f->safety==CFS_TOPOLOGY_MUTATION||f->safety==CFS_GLOBAL_MUTATION)
        return false;
    const struct k2_request *r=&w->request;
    if(r->scope_address!=f->address || f->address<1 || f->address>4 ||
       !(s->cfs_verified_mask&(1u<<(f->address-1))) ||
       memcmp(r->scope_uid,s->cfs_verified[f->address-1].uid,K2_UID_SIZE) ||
       r->scope_mask!=f->mask || !c->context.operation_epoch ||
       !c->context.path_epoch || !c->context.identity_epoch) return false;
    if(f->safety==CFS_POLICY_MUTATION)
        return c->context.cfs_generation!=0;
    // Preserve the Klipper path-operation contract and existing
    // long-lease motor protection behavior.
    if(w->safety==SAFETY_CFS_STOP)
        return (c->context.flags&(1u<<(11+f->address)))!=0;
    if(f->safety==CFS_PATH_MUTATION)
        return (c->context.flags&CTX_CFS_PATH)!=0;
    return false;
}

bool work_allowed(const struct bus *s,const struct client *c,
                         const struct k2_work *w)
{
    const struct k2_request *r=&w->request;
    static const uint8_t zero_uid[K2_UID_SIZE]={0};
    if((w->family!=FAMILY_CFS || !w->mutation) &&
       (r->scope_address || r->scope_mask || memcmp(r->scope_uid,zero_uid,K2_UID_SIZE))) return false;
    if(!s->protocol_mode || !c->klipper ||
       !k2_context_allows(&c->context,c->generation,r->revision,w->safety))
        return false;
    if((r->flags&REQ_DRIVER_READY) &&
       (!s->motor_xy_driver_ready_ms || !s->capabilities_bound ||
        !(s->verified_motors&(1u<<(w->device.motor.address-0x81))))) return false;
    if((r->flags&REQ_EVENT_VERIFY) &&
       ((c->context.flags&(CTX_HOMING|CTX_MOTOR_STARTUP)) ||
        !(c->context.flags&CTX_MOTOR_TERMINAL))) return false;
    if(r->token && (r->token!=s->session_token ||
                    s->session_owner!=c->generation)) return false;
    // Current context and verified device identity are both required.
    if(w->family==FAMILY_CFS && w->device.cfs.verified_address_required &&
       !(s->cfs_verified_mask&(1u<<(w->device.cfs.address-1))))
        return false;
    if(w->family==FAMILY_CFS && w->mutation &&
       w->device.cfs.safety==CFS_PATH_MUTATION &&
       blocked_key(s,(struct wire_key){.address=w->device.cfs.address,.function=0x0a}))
        return false;
    if(w->family==FAMILY_MOTOR && s->capabilities_bound &&
       (w->device.motor.action==MOTOR_BELT_READ ||
        w->device.motor.action==MOTOR_BELT_WRITE) &&
       !(s->expected_belts&(1u<<(w->device.motor.address-0x21))))
        return false;
    if(w->family==FAMILY_MOTOR && s->capabilities_bound &&
       w->device.motor.address>=0x81 && w->device.motor.address<=0x84) {
        unsigned bit=1u<<(w->device.motor.address-0x81);
        if(!(s->expected_motors&bit)) return false;
        if(w->device.motor.action!=MOTOR_STARTUP_PROBE &&
           !(s->verified_motors&bit)) return false;
    }
    return (!w->mutation || mutation_allowed(s,c,w)) && work_fence_status(s,w)==IPC_OK;
}

static bool pending_work(const struct client *c)
{
    for(unsigned i=0;i<WORK_SLOTS;i++) if(c->pending[i].used) return true;
    return false;
}

bool any_pending(const struct bus *s)
{
    for(unsigned i=0;i<MAX_CLIENTS;i++) {
        if(s->clients[i].fd>=0 && pending_work(&s->clients[i])) return true;
    }
    return false;
}

static void submit_work(struct bus *s,unsigned i,const struct ipc_packet *p)
{
    struct client *c=&s->clients[i];
    struct k2_request r;
    struct k2_work w;
    if(!k2_request_decode(p,&r) || !k2_work_describe(&r,&w)) {
        trace_refusal(s,i,p->id,NULL,IPC_INVALID,REFUSAL_INVALID_DESCRIPTOR,0);
        simple(s,i,p->id,IPC_INVALID);
        return;
    }
    if((r.flags&REQ_IDLE_ONLY) && !r.token && c->klipper &&
       r.revision==c->context.revision && !w.mutation &&
       (s->session_token || (w.safety==SAFETY_RFID &&
        !k2_context_allows(&c->context,c->generation,r.revision,SAFETY_RFID)))) {
        trace_refusal(s,i,p->id,&w,IPC_BUSY,REFUSAL_IDLE_AUTHORITY_OR_SESSION,0);
        simple(s,i,p->id,IPC_BUSY);
        return;
    }
    enum ipc_status fenced=work_fence_status(s,&w);
    if(fenced!=IPC_OK) {
        if(fenced==IPC_READ_FENCED) {
            ++s->read_fenced;
            trace_request("read_fenced",s,p->id,&w,(unsigned)fenced,s->read_fenced);
        }
        trace_refusal(s,i,p->id,&w,fenced,REFUSAL_FENCED_KEY,0);
        simple(s,i,p->id,fenced);
        return;
    }
    if(!work_allowed(s,c,&w)) {
        trace_refusal(s,i,p->id,&w,IPC_INVALID,REFUSAL_SCOPE_OR_AUTHORITY,0);
        simple(s,i,p->id,IPC_INVALID);
        return;
    }
    if(r.flags&REQ_IDLE_ONLY) {
        if(r.token || w.mutation) { trace_refusal(s,i,p->id,&w,IPC_INVALID,REFUSAL_IDLE_MUTATION_OR_SESSION,0);simple(s,i,p->id,IPC_INVALID); }
        else if(!admit_idle_work(s,i,p->id,&w)) { trace_refusal(s,i,p->id,&w,IPC_BUSY,REFUSAL_IDLE_WIRE_BUSY,0);simple(s,i,p->id,IPC_BUSY); }
        return;
    }
    if(c->job!=JOB_NONE) {
        trace_refusal(s,i,p->id,&w,IPC_BUSY,REFUSAL_EXISTING_JOB,0);
        simple(s,i,p->id,IPC_BUSY);
        return;
    }
    // Reserve independent critical ingress slots. Class derives from the
    // adapter, never from a caller hint.
    unsigned first=w.critical?0:CRITICAL_SLOTS;
    unsigned end=w.critical?CRITICAL_SLOTS:WORK_SLOTS;
    for(unsigned k=first;k<end;k++) {
        if(c->pending[k].used) continue;
        uint64_t now=mono_ns();
        if(r.flags&REQ_DRIVER_READY)
            w.readiness_deadline=now+(uint64_t)s->motor_xy_driver_ready_ms*NS_MS;
        c->pending[k]=(struct pending_work){.used=true,.id=p->id,
            .sequence=++s->work_sequence,.work=w,.context=c->context,.enqueued_ns=now,
            .expiry_ns=w.readiness_deadline?w.readiness_deadline:now+(w.critical?LAB_CRITICAL_LIMIT_NS:LAB_QUEUE_LIMIT_NS)};
        return;
    }
    trace_refusal(s,i,p->id,&w,IPC_BUSY,REFUSAL_QUEUE_FULL,0);
    simple(s,i,p->id,IPC_BUSY);
}

static void update_context(struct bus *s,unsigned i,const struct ipc_packet *p)
{
    struct client *c=&s->clients[i];
    struct k2_context ctx;
    if(!c->klipper || !k2_context_decode(p,c->generation,c->context.revision,&ctx)) {
        simple(s,i,p->id,IPC_INVALID);
        return;
    }
    if(ctx.operation_epoch<c->context.operation_epoch ||
       ctx.path_epoch<c->context.path_epoch ||
       ctx.identity_epoch<c->context.identity_epoch) {
        simple(s,i,p->id,IPC_INVALID);
        return;
    }
    if(c->context.motor_generation!=ctx.motor_generation) {
        s->verified_motors=0;
        s->verified_belts=0;
    }
    if(c->context.cfs_generation!=ctx.cfs_generation) s->cfs_verified_mask=0;
    c->context=ctx;
    const struct k2_context *held=&s->session_context;
    const uint32_t session_flags=CTX_PRINTING|CTX_HOMING|CTX_CFS_PATH|
        CTX_MOTOR_STARTUP|CTX_STRAP_HELD|CTX_STRAP_RESTORED|CTX_SHUTDOWN|CTX_PAUSED;
    if(s->session_owner==c->generation &&
       (held->motor_generation!=ctx.motor_generation ||
        held->cfs_generation!=ctx.cfs_generation ||
        held->operation_epoch!=ctx.operation_epoch ||
        held->path_epoch!=ctx.path_epoch || held->identity_epoch!=ctx.identity_epoch ||
        ((held->flags^ctx.flags)&session_flags))) {
        // Session owner has changed safety context. No stale token can send.
        s->session_token=0;
        s->session_owner=0;
    }
    simple(s,i,p->id,IPC_OK);
}

static bool session_pending_work(const struct client *c,uint64_t token)
{
    for(unsigned i=0;i<WORK_SLOTS;i++)
        if(c->pending[i].used && c->pending[i].work.request.token==token)
            return true;
    return false;
}

bool admit_waiting_session(struct bus *s)
{
    if(!s->waiting_session_id || s->session_token || s->lease.state!=WIRE_IDLE)
        return false;
    unsigned i=s->waiting_session_owner;
    struct client *c=&s->clients[i];
    uint64_t id=s->waiting_session_id;
    s->waiting_session_id=0;
    if(c->fd<0 || c->generation!=s->waiting_session_generation) return false;
    if(!c->klipper || c->context.revision!=s->waiting_session_revision ||
       (c->context.flags&CTX_SHUTDOWN)) {
        simple(s,i,id,IPC_AMBIGUOUS);
        return false;
    }
    s->session_token=s->waiting_session_token;
    s->session_owner=c->generation;
    s->session_revision=c->context.revision;
    s->session_context=c->context;
    s->session_priority=s->waiting_session_priority;
    s->session_deadline=mono_ns()+LAB_CRITICAL_LIMIT_NS;
    simple(s,i,id,IPC_OK);
    return true;
}

static void session_command(struct bus *s,unsigned i,const struct ipc_packet *p)
{
    struct client *c=&s->clients[i];
    if(!c->klipper || p->size!=25 || p->payload[24]>1 ||
       k2_get_le(p->payload+8,8)!=c->context.revision ||
       !c->context.revision || k2_get_le(p->payload+16,8)!=c->generation) {
        simple(s,i,p->id,IPC_INVALID);
        return;
    }
    uint64_t token=k2_get_le(p->payload,8);
    if(p->kind==IPC_SESSION_BEGIN && token && !s->session_token &&
       !s->waiting_session_id && c->job==JOB_NONE) {
        // Wait for the actual current lease to close, not a polling sleep.
        s->waiting_session_id=p->id;
        s->waiting_session_token=token;
        s->waiting_session_generation=c->generation;
        s->waiting_session_revision=c->context.revision;
        s->waiting_session_priority=p->payload[24]!=0;
        s->waiting_session_owner=i;
        s->waiting_session_deadline=mono_ns()+LAB_CRITICAL_LIMIT_NS;
    } else if(p->kind==IPC_SESSION_END && token && token==s->session_token &&
              s->session_owner==c->generation && c->job==JOB_NONE &&
              !session_pending_work(c,token) && s->lease.state==WIRE_IDLE) {
        s->session_token=s->session_owner=s->session_revision=s->session_deadline=0;
        simple(s,i,p->id,IPC_OK);
    } else simple(s,i,p->id,IPC_BUSY);
}

static void health_reply(struct bus *s,unsigned i,uint64_t id,unsigned version)
{
    struct ipc_packet p={.kind=IPC_COMPLETE,.id=id,.size=version==3?184:version==2?152:version==1?112:80};
    unsigned ordinary=0,critical=0,clients=0;
    for(unsigned n=0;n<MAX_CLIENTS;n++) {
        const struct client *c=&s->clients[n];
        if(c->fd<0) continue;
        clients++;
        for(unsigned j=0;j<WORK_SLOTS;j++) if(c->pending[j].used) {
            if(c->pending[j].work.critical) critical++;
            else ordinary++;
        }
    }
    uint64_t log_status=(s->log_requested?1u:0u)|(s->logger?2u:0u)|
        ((s->log_requested && !s->logger) || (s->logger && atomic_load_explicit(&s->logger->sink_problem,memory_order_relaxed))?4u:0u)|
        (s->trace_requested?8u:0u)|(s->trace_logger?16u:0u)|
        ((s->trace_requested && !s->trace_logger) || (s->trace_logger && atomic_load_explicit(&s->trace_logger->sink_problem,memory_order_relaxed))?32u:0u);
    uint64_t log_drops=(s->logger?atomic_load_explicit(&s->logger->dropped,memory_order_relaxed):0)+
        (s->trace_logger?atomic_load_explicit(&s->trace_logger->dropped,memory_order_relaxed):0);
    uint64_t rotation_conflicts=s->logger?atomic_load_explicit(&s->logger->rotation_conflicts,memory_order_relaxed):0;
    uint64_t fields[]={s->epoch,s->tx_count,s->rx_count,s->invalid_count,
        s->unmatched_count,ordinary,critical,clients,s->session_token!=0,
        s->lease.state!=WIRE_IDLE,s->max_ordinary_queue_ns,
        s->max_critical_queue_ns,s->max_wire_ns,s->queue_expiries,
        s->read_recovered,s->periodic_recovered,s->pre_tx_deferred,s->read_fenced,s->finite_chatter_closed,
        s->trailing_crc_closed,log_status,log_drops,rotation_conflicts};
    for(unsigned n=0;n<p.size/8;n++)
        k2_put_le(p.payload+n*8,fields[n],8);
    reply(s,i,&p);
}

struct cfs_lifecycle_context cfs_context(const struct bus *s)
{
    const struct client *c=&s->clients[s->cfs_owner];
    const struct k2_context *k=&c->context;
    uint64_t generation=c->generation, rev=k->revision;
    bool live=c->fd>=0 && c->klipper && generation==s->cfs_owner_generation;
    enum k2_safety_kind discovery=s->cfs_active&&s->cfs.reclaim_mode?
        SAFETY_CFS_RECLAIM:SAFETY_DISCOVER;
    return (struct cfs_lifecycle_context){
        .epoch=s->epoch,.client_generation=generation,.cfs_generation=k->cfs_generation,
        .revision=rev,
        .operation_epoch=k->operation_epoch,.path_epoch=k->path_epoch,
        .identity_epoch=k->identity_epoch,
        .observe=live&&k2_context_allows(k,generation,rev,SAFETY_OBSERVE),
        .discover=live&&k2_context_allows(k,generation,rev,discovery),
        .policy=live&&k2_context_allows(k,generation,rev,SAFETY_CFS_POLICY),
        .assign=live&&s->expected_motors&&
            k2_context_allows(k,generation,rev,discovery)&&
            (discovery==SAFETY_CFS_RECLAIM || (k->flags&CTX_IDLE)),
        .global_reclaim=live&&(k->flags&CTX_IDLE)&&
            k2_context_allows(k,generation,rev,SAFETY_DISCOVER),
    };
}

void lifecycle_progress(struct bus *s)
{
    struct cfs_lifecycle *l=&s->cfs;
    unsigned i=s->cfs_owner;
    // The native lifecycle may create a new scoped inventory generation
    // after a global app transition. Keep the service allocation counter
    // monotonic across subsequent independent lifecycle requests.
    if(l->inventory_generation>s->inventory_generation)
        s->inventory_generation=l->inventory_generation;
    uint8_t mask=0;
    for(unsigned j=0;j<K2_DEVICE_MAX;j++)
        if(l->devices[j].wire_verified) mask|=(uint8_t)(1u<<j);
    if(s->cfs_progress_seq && mask==s->cfs_progress_mask &&
       l->inventory_generation==s->cfs_progress_generation) return;
    struct ipc_packet p={.kind=IPC_CFS_PROGRESS,.id=s->cfs_request_id,.size=81};
    k2_put_le(p.payload,l->epoch,8);
    k2_put_le(p.payload+8,l->inventory_generation,8);
    k2_put_le(p.payload+16,l->client_generation,8);
    k2_put_le(p.payload+24,++s->cfs_progress_seq,8);
    p.payload[32]=mask;
    for(unsigned j=0;j<K2_DEVICE_MAX;j++)
        if(mask&(1u<<j)) memcpy(p.payload+33+j*K2_UID_SIZE,
                              l->devices[j].identity.uid,K2_UID_SIZE);
    s->cfs_progress_mask=mask;
    s->cfs_progress_generation=l->inventory_generation;
    if(s->clients[i].fd>=0 && s->clients[i].generation==s->cfs_owner_generation)
        reply(s,i,&p);
}

static void reclaim_quarantine(struct bus *s,uint8_t recovered)
{
    // Explicit modeled address recovery revisits the affected identity and
    // actual response collection window. Do not clear unrelated motor,
    // broadcast or mutation ambiguity. Physical gate requires confirmed
    // device recovery/closure before this policy may ship.
    unsigned out=0;
    for(unsigned i=0;i<s->quarantine_count;i++) {
        struct wire_key k=s->quarantine[i];
        bool observed_read=k.function==0xa2 || k.function==0x0a ||
                           k.function==0x08 || k.function==0x05 ||
                           k.function==0x02 || k.function==0x03 ||
                           k.function==0x0e;
        if(k.address>=1 && k.address<=4 && observed_read &&
           (recovered&(1u<<(k.address-1)))) continue;
        s->quarantine[out++]=k;
    }
    s->quarantine_count=out;
}

void lifecycle_reply(struct bus *s)
{
    unsigned i=s->cfs_owner;
    struct cfs_lifecycle *l=&s->cfs;
    if(s->global_transition_pending) {
        if(l->phase!=CFS_LIFE_SETTLED) {bus_fault(s,FAULT_CFS_TOPOLOGY_UNCERTAIN);return;}
        s->global_transition_pending=false;
    }
    if(l->reclaim_mode) {
        uint8_t recovered=0;
        if(l->phase==CFS_LIFE_SETTLED) {
            for(unsigned j=0;j<K2_DEVICE_MAX;j++) {
                const struct cfs_device_stage *d=&l->devices[j];
                if(!d->wire_verified || !(s->cfs_retained_mask&(1u<<j)) ||
                   memcmp(d->identity.uid,s->cfs_verified[j].uid,K2_UID_SIZE))
                    continue;
                s->cfs_verified_mask|=(uint8_t)(1u<<j);
                bool fenced=false;
                for(unsigned k=0;k<s->quarantine_count;k++)
                    if(s->quarantine[k].address==j+1) fenced=true;
                if((l->lost_mask&(1u<<j)) && (!fenced || (l->reassigned_mask&(1u<<j))))
                    recovered|=(uint8_t)(1u<<j);
            }
        }
        // Without an address-specific proof of unaffected topology after
        // ambiguous reclaim, do not keep older mutation capability alive.
        if(l->phase==CFS_LIFE_SETTLED) reclaim_quarantine(s,(uint8_t)(recovered&l->reassigned_mask));
        else if(l->phase!=CFS_LIFE_AUTHORITY_CANCELLED && l->phase!=CFS_LIFE_LOADER_BLOCKED &&
                l->phase!=CFS_LIFE_EXPIRED) s->cfs_verified_mask=0;
        if(s->lease.state==WIRE_IDLE &&
           !journal_store(&s->journal,JOURNAL_CLEAN,0,0,s->quarantine,s->quarantine_count)) {
            bus_fault(s,FAULT_INTERNAL);
            return;
        }
        struct ipc_packet result={.kind=IPC_COMPLETE,.id=s->cfs_request_id,
            .result=l->phase==CFS_LIFE_SETTLED?IPC_OK:
                    l->phase==CFS_LIFE_AUTHORITY_CANCELLED?IPC_CANCELLED:
                    l->phase==CFS_LIFE_LOADER_BLOCKED?IPC_BLOCKED_LOADER:
                    l->phase==CFS_LIFE_EXPIRED?IPC_NOT_READY:IPC_AMBIGUOUS};
        if(result.result==IPC_OK) {result.size=1;result.payload[0]=recovered;}
        s->cfs_active=false;
        if(s->clients[i].fd>=0 && s->clients[i].generation==s->cfs_owner_generation)
            reply(s,i,&result);
        return;
    }
    struct ipc_packet p={.kind=IPC_COMPLETE,.id=s->cfs_request_id};
    p.payload[0]=(uint8_t)l->phase;
    k2_put_le(p.payload+1,l->epoch,8);
    k2_put_le(p.payload+9,l->inventory_generation,8);
    p.payload[17]=0;
    size_t pos=18;
    for(unsigned j=0;j<K2_DEVICE_MAX;j++) {
        const struct cfs_device_stage *d=&l->devices[j];
        p.payload[pos++]=d->wire_verified;
        p.payload[pos++]=(uint8_t)d->policy;
        p.payload[pos++]=(uint8_t)d->presence;
        p.payload[pos++]=(uint8_t)d->hub;
        p.payload[pos++]=(uint8_t)d->cache;
        p.payload[pos++]=d->slot_mask;
        p.payload[pos++]=d->hub_mask;
        p.payload[pos++]=d->identity.mode;
        memcpy(p.payload+pos,d->identity.uid,K2_UID_SIZE);
        pos+=K2_UID_SIZE;
        uint16_t n=d->cache==CFS_FACT_OBSERVED?d->cache_reply.len:0;
        k2_put_le(p.payload+pos,n,2);
        pos+=2;
        memcpy(p.payload+pos,d->cache_reply.bytes,n);
        pos+=n;
        if(d->wire_verified) p.payload[17]++;
        if(d->wire_verified && l->phase==CFS_LIFE_SETTLED) {
            s->cfs_verified_mask|=(uint8_t)(1u<<j);
            s->cfs_retained_mask|=(uint8_t)(1u<<j);
            s->cfs_verified[j]=d->identity;
        }
    }
    p.size=(uint16_t)pos;
    if(s->lease.state==WIRE_IDLE &&
       !journal_store(&s->journal,JOURNAL_CLEAN,0,0,s->quarantine,s->quarantine_count)) {
        bus_fault(s,FAULT_INTERNAL);
        return;
    }
    s->cfs_active=false;
    if(s->clients[i].fd>=0 && s->clients[i].generation==s->cfs_owner_generation)
        reply(s,i,&p);
}

static void start_cfs_lifecycle(struct bus *s,unsigned i,const struct ipc_packet *p)
{
    struct client *c=&s->clients[i];
    if(!c->klipper || !s->expected_motors || p->size!=63 ||
       k2_get_le(p->payload,8)!=c->context.revision ||
       p->payload[9]>1 || p->payload[10]>3 || s->cfs_active) {
        simple(s,i,p->id,IPC_INVALID);
        return;
    }
    bool retained=(p->payload[10]&2)!=0;
    struct cfs_known_address known[K2_DEVICE_MAX]={0};
    for(unsigned n=0;n<K2_DEVICE_MAX;n++) {
        unsigned pos=11+n*13;
        if(p->payload[pos]>1) {simple(s,i,p->id,IPC_INVALID);return;}
        known[n].valid=p->payload[pos]!=0;
        memcpy(known[n].uid,p->payload+pos+1,K2_UID_SIZE);
        if(retained && known[n].valid && (s->cfs_retained_mask&(1u<<n)) &&
           memcmp(known[n].uid,s->cfs_verified[n].uid,K2_UID_SIZE)) {
            simple(s,i,p->id,IPC_AMBIGUOUS);
            return;
        }
    }
    s->cfs_owner=i;
    s->cfs_owner_generation=c->generation;
    s->cfs_request_id=p->id;
    struct cfs_lifecycle_context ctx=cfs_context(s);
    uint64_t generation=++s->inventory_generation;
    bool initialized=retained?
        cfs_lifecycle_retained_init(&s->cfs,known,&ctx,generation):
        cfs_lifecycle_init(&s->cfs,p->payload[8],known,&ctx,generation,
                           p->payload[9],(p->payload[10]&1)!=0);
    if(!initialized) {
        simple(s,i,p->id,IPC_INVALID);
        return;
    }
    s->cfs_verified_mask=0;
    if(!retained) s->cfs_retained_mask=0;
    s->cfs_active=true;
    s->cfs_deadline=s->cfs_topology_ready_ms?mono_ns()+(uint64_t)s->cfs_topology_ready_ms*NS_MS:0;
    s->cfs_progress_seq=0;
    lifecycle_progress(s);
}

static void start_cfs_reclaim(struct bus *s,unsigned i,const struct ipc_packet *p)
{
    struct client *c=&s->clients[i];
    if(!c->klipper || !s->expected_motors || p->size!=60 || s->cfs_active ||
       k2_get_le(p->payload,8)!=c->context.revision ||
       !k2_context_allows(&c->context,c->generation,c->context.revision,
                          SAFETY_CFS_RECLAIM)) {
        simple(s,i,p->id,IPC_INVALID);
        return;
    }
    struct cfs_known_address retained[K2_DEVICE_MAX]={0};
    uint8_t lost=0;
    for(unsigned j=0;j<K2_DEVICE_MAX;j++) {
        unsigned pos=8+j*13;
        bool known=(s->cfs_retained_mask&(1u<<j))!=0;
        retained[j].valid=known;
        if(known) memcpy(retained[j].uid,s->cfs_verified[j].uid,K2_UID_SIZE);
        if(p->payload[pos]>1 || (p->payload[pos] &&
           (!known || memcmp(p->payload+pos+1,retained[j].uid,K2_UID_SIZE)))) {
            simple(s,i,p->id,IPC_INVALID);
            return;
        }
        if(p->payload[pos]) lost|=(uint8_t)(1u<<j);
    }
    if(!lost) {simple(s,i,p->id,IPC_INVALID);return;}
    s->cfs_owner=i;
    s->cfs_owner_generation=c->generation;
    s->cfs_request_id=p->id;
    s->cfs_active=true;
    s->cfs.reclaim_mode=true;
    struct cfs_lifecycle_context ctx=cfs_context(s);
    if(!cfs_lifecycle_reclaim_init(&s->cfs,retained,lost,&ctx,
                                   ++s->inventory_generation)) {
        s->cfs_active=false;
        simple(s,i,p->id,IPC_INVALID);
        return;
    }
    s->cfs_deadline=s->cfs_topology_ready_ms?mono_ns()+(uint64_t)s->cfs_topology_ready_ms*NS_MS:0;
    s->cfs_verified_mask &= (uint8_t)~lost;
    s->cfs_progress_seq=0;
    lifecycle_progress(s);
}

static void quiesce(struct bus *s,unsigned i,const struct ipc_packet *p)
{
    struct client *c=&s->clients[i];
    const struct k2_context *k=&c->context;
    if (!c->klipper || p->size!=16 || k2_get_le(p->payload,8)!=c->generation ||
        k2_get_le(p->payload+8,8)!=k->revision ||
        !k2_context_allows(k,c->generation,k->revision,SAFETY_CFS_POLICY) ||
        !(k->flags&CTX_IDLE) || s->lease.state!=WIRE_IDLE || s->session_token || s->waiting_session_id || any_pending(s) ||
        s->cfs_active || c->job!=JOB_NONE) {
        simple(s,i,p->id,IPC_BUSY);
        return;
    }
    if(s->strict_temt && !uart_closed(s)) {
        simple(s,i,p->id,IPC_BUSY);
        return;
    }
    // The old principal remains owner and cannot submit more work until
    // the acknowledgment has actually entered its socket.
    c->quiesce_id=p->id;
    simple(s,i,p->id,IPC_OK);
}

void client_packet(struct bus *s, unsigned i)
{
    uint8_t bytes[IPC_MAX];
    struct iovec v = {.iov_base=bytes, .iov_len=sizeof(bytes)};
    struct msghdr msg = {.msg_iov=&v, .msg_iovlen=1};
    ssize_t n = recvmsg(s->clients[i].fd, &msg, MSG_DONTWAIT);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
    struct ipc_packet p;
    struct client *c = &s->clients[i];
    if (n <= 0 || (msg.msg_flags & MSG_TRUNC) ||
        !ipc_decode(bytes,(size_t)n,&p) || p.result ||
        p.id <= c->last_id || (!c->hello && p.kind != IPC_HELLO)) {
        drop_client(s,i); return;
    }
    c->last_id=p.id;
    if(c->quiesce_id) {simple(s,i,p.id,IPC_BUSY);return;}
    if (p.kind==IPC_HELLO && !c->hello) register_client(s,i,&p);
    else if (p.kind==IPC_PING && !p.size) {
        if(c->klipper) generation_reply(s,i,p.id);
        else simple(s,i,p.id,IPC_OK);
    }
    else if (p.kind==IPC_HEALTH && (!p.size || (p.size==1&&(p.payload[0]==1||p.payload[0]==2||p.payload[0]==3))))
        health_reply(s,i,p.id,p.size?p.payload[0]:0);
    else if (p.kind==IPC_CFS_INIT) start_cfs_lifecycle(s,i,&p);
    else if (p.kind==IPC_CFS_RECLAIM) start_cfs_reclaim(s,i,&p);
    else if (p.kind==IPC_QUIESCE) quiesce(s,i,&p);
    else if (p.kind==IPC_CONTEXT) update_context(s,i,&p);
    else if (p.kind==IPC_REQUEST) submit_work(s,i,&p);
    else if (p.kind==IPC_SESSION_BEGIN || p.kind==IPC_SESSION_END)
        session_command(s,i,&p);
    else if (p.kind==IPC_INVENTORY && !s->protocol_mode && !c->klipper) start_inventory(s,i,&p);
    else if (p.kind==IPC_CANCEL) cancel(s,i,&p);
    else if (p.kind==IPC_QUERY_STATE && !s->protocol_mode && !c->klipper) start_state(s,i,&p);
    else simple(s,i,p.id,IPC_INVALID);
}
