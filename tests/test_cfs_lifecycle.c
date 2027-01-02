// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
//
// This file may be distributed under the terms of the GNU General Public
// License version 3 or later.
//
// Part of K2 Unlocked Hardware Bus.
// Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

// Host model of lifecycle transitions, not real firmware evidence.
#include "cfs_lifecycle.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static struct cfs_lifecycle_context context(void)
{
    return (struct cfs_lifecycle_context){
        .epoch=1,.client_generation=2,.cfs_generation=3,.revision=1,
        .operation_epoch=1,.path_epoch=1,.identity_epoch=1,
        .observe=true,.discover=true,.policy=true,.assign=true,.global_reclaim=true
    };
}
static struct k2_frame frame(uint8_t address,uint8_t status,uint8_t cmd,
                             const uint8_t *p,size_t n)
{
    struct k2_frame f;
    assert(k2_build_frame(address,status,cmd,p,n,&f));
    return f;
}
static struct k2_frame identity(uint8_t address,uint8_t cmd,uint8_t uid,uint8_t mode)
{
    uint8_t p[14]={1,mode};
    memset(p+2,uid,K2_UID_SIZE);
    return frame(address,0,cmd,p,sizeof(p));
}
static struct cfs_lifecycle_task take(struct cfs_lifecycle *l,
                                      const struct cfs_lifecycle_context *c)
{
    struct cfs_lifecycle_task t, duplicate;
    assert(cfs_lifecycle_next(l,c,&t));
    assert(cfs_lifecycle_next(l,c,&duplicate) && t.id==duplicate.id);
    assert(cfs_lifecycle_admit(l,t.id,c));
    assert(!cfs_lifecycle_next(l,c,&duplicate));
    return t;
}
static void feed(struct cfs_lifecycle *l,struct cfs_lifecycle_task t,
                 struct k2_frame f)
{
    assert(cfs_lifecycle_observe(l,t.id,&f)==CFS_REPLY_MATCHED);
}
static void ok(struct cfs_lifecycle *l,struct cfs_lifecycle_task t,
               const struct cfs_lifecycle_context *c)
{
    assert(cfs_lifecycle_finish(l,t.id,c,PROBE_OK,true,true));
}
static void read_state(struct cfs_lifecycle *l,
                       struct cfs_lifecycle_task t,
                       const struct cfs_lifecycle_context *c)
{
    uint8_t mask=3;
    switch(t.kind) {
    case CFS_TASK_POLICY: feed(l,t,frame(t.wire.address,0,0x0d,NULL,0));break;
    case CFS_TASK_PRESENCE: case CFS_TASK_HUB:
        feed(l,t,frame(t.wire.address,0,0x08,&mask,1));break;
    case CFS_TASK_CACHE: {
        const uint8_t cache[]="A:none;B:busy";
        feed(l,t,frame(t.wire.address,0,0x02,cache,sizeof(cache)-1));break;
    }
    default: assert(0);
    }
    ok(l,t,c);
}
static void test_incremental(void)
{
    struct cfs_lifecycle l;
    struct cfs_lifecycle_context c=context();
    assert(cfs_lifecycle_init(&l,2,NULL,&c,4,true,true));
    struct cfs_lifecycle_task t=take(&l,&c);
    assert(t.kind==CFS_TASK_INVENTORY && t.wire.address==1);
    feed(&l,t,identity(1,0xa2,0x31,0));ok(&l,t,&c);
    assert(l.devices[0].wire_verified && l.devices[0].driver_bound);
    assert(!cfs_lifecycle_terminal(&l));
    t=take(&l,&c);
    assert(t.kind==CFS_TASK_POLICY && t.wire.address==1);
    read_state(&l,t,&c);
    t=take(&l,&c);
    assert(t.kind==CFS_TASK_INVENTORY && t.wire.address==2);
    feed(&l,t,identity(2,0xa2,0x32,0));ok(&l,t,&c);
    for(unsigned i=0;i<20 && !cfs_lifecycle_terminal(&l);++i) {
        if(cfs_lifecycle_next(&l,&c,&t)) {
            assert(cfs_lifecycle_admit(&l,t.id,&c));
            read_state(&l,t,&c);
        }
    }
    assert(l.phase==CFS_LIFE_SETTLED);
    for(size_t i=0;i<2;++i) {
        assert(l.devices[i].wire_verified && l.devices[i].policy==CFS_FACT_OBSERVED);
        assert(l.devices[i].presence==CFS_FACT_OBSERVED && l.devices[i].slot_mask==3);
        assert(l.devices[i].hub==CFS_FACT_OBSERVED && l.devices[i].cache==CFS_FACT_OBSERVED);
        assert(l.known[i].valid && l.known[i].uid[0]==0x31+i);
    }
}
static void test_global(void)
{
    struct cfs_lifecycle l;
    struct cfs_lifecycle_context c=context();
    assert(cfs_lifecycle_init(&l,3,NULL,&c,4,true,false));
    uint8_t address_uid[4]={0x31,0x32,0,0};
    uint8_t mode[4]={0,1,0,0};
    bool global=false, c_unassigned=true, b_unassigned=false;
    unsigned assignments=0;
    for(unsigned i=0;i<100 && !cfs_lifecycle_terminal(&l);++i) {
        struct cfs_lifecycle_task t;
        if(!cfs_lifecycle_next(&l,&c,&t)) continue;
        assert(cfs_lifecycle_admit(&l,t.id,&c));
        switch(t.kind) {
        case CFS_TASK_INVENTORY:
            if(t.wire.address==0xfe) {
                if(c_unassigned) feed(&l,t,identity(0xfe,0xa1,0x33,(uint8_t)!global));
                if(b_unassigned) feed(&l,t,identity(0xfe,0xa1,0x32,0));
                ok(&l,t,&c);
            } else {
                size_t idx=t.wire.address-1;
                if(address_uid[idx]) {
                    feed(&l,t,identity(t.wire.address,0xa2,address_uid[idx],mode[idx]));
                    ok(&l,t,&c);
                } else assert(cfs_lifecycle_finish(&l,t.id,&c,PROBE_TIMEOUT,true,true));
            }
            break;
        case CFS_TASK_ASSIGNMENT:
            if(t.wire.global_scope) {
                assert(!global);
                global=true;
                for(size_t j=0;j<4;++j) assert(!l.devices[j].wire_verified);
                address_uid[1]=address_uid[2]=0;mode[1]=mode[2]=0;
                b_unassigned=c_unassigned=true;
                assert(cfs_lifecycle_finish(&l,t.id,&c,PROBE_TIMEOUT,true,true));
                assert(l.inventory_generation==5 && l.phase==CFS_LIFE_REINVENTORY);
            } else if(t.wire.kind==CFS_ASSIGN_COLLECTION) {
                uint8_t dest=t.wire.response_address;
                uint8_t uid=t.request.bytes[6];
                assert(dest==2 || dest==3);
                assert(uid==0x32 || uid==0x33);
                address_uid[dest-1]=uid;mode[dest-1]=(uint8_t)!global;
                if(uid==0x32) b_unassigned=false;else c_unassigned=false;
                for(unsigned j=0;j<3;++j)
                    feed(&l,t,identity(dest,0xa0,uid,mode[dest-1]));
                ok(&l,t,&c);++assignments;
            } else {
                assert(global); /* no post-allocation loader A2 dependency */
                size_t idx=t.wire.address-1;
                feed(&l,t,identity(t.wire.address,0xa2,address_uid[idx],mode[idx]));
                ok(&l,t,&c);
            }
            break;
        default: read_state(&l,t,&c);break;
        }
    }
    assert(global && assignments==3);
    assert(l.phase==CFS_LIFE_SETTLED);
    assert(l.devices[0].identity.uid[0]==0x31);
    assert(l.devices[1].identity.uid[0]==0x32);
    assert(l.devices[2].identity.uid[0]==0x33);
    for(size_t i=0;i<3;++i)
        assert(l.devices[i].inventory_generation==5 && l.devices[i].wire_verified &&
               l.devices[i].cache==CFS_FACT_SKIPPED);
}
static void test_safety(void)
{
    struct cfs_lifecycle l;
    struct cfs_lifecycle_context c=context();
    struct cfs_lifecycle_task t;
    c.discover=false; /* addressed probe is independently safe */
    assert(cfs_lifecycle_init(&l,1,NULL,&c,9,true,true));
    assert(cfs_lifecycle_next(&l,&c,&t));
    c.observe=false;++c.revision;
    assert(!cfs_lifecycle_admit(&l,t.id,&c));
    assert(!cfs_lifecycle_next(&l,&c,&t));
    c.observe=true;++c.revision;
    assert(cfs_lifecycle_admit(&l,t.id,&c));
    assert(!cfs_lifecycle_finish(&l,t.id,&c,PROBE_TIMEOUT,false,true));
    assert(l.phase==CFS_LIFE_FAILED && !l.closed_not_observed);

    assert(cfs_lifecycle_init(&l,1,NULL,&c,10,true,true));
    t=take(&l,&c);feed(&l,t,identity(1,0xa2,0x31,0));ok(&l,t,&c);
    t=take(&l,&c);
    assert(t.kind==CFS_TASK_POLICY);
    ++c.cfs_generation;
    assert(!cfs_lifecycle_finish(&l,t.id,&c,PROBE_OK,true,true));
    assert(l.phase==CFS_LIFE_FAILED && !l.devices[0].wire_verified);
}
static void test_reclaim(bool loader, bool allow_global, bool wrong_uid)
{
    struct cfs_lifecycle l;
    struct cfs_lifecycle_context c=context();
    c.global_reclaim=allow_global;
    struct cfs_known_address known[4]={{0}};
    known[0].valid=known[1].valid=true;
    memset(known[0].uid,0x31,K2_UID_SIZE);
    memset(known[1].uid,0x32,K2_UID_SIZE);
    assert(cfs_lifecycle_reclaim_init(&l,known,2,&c,20));
    bool assigned=false,global=false;
    unsigned assignment_count=0;
    for(unsigned i=0;i<60 && !cfs_lifecycle_terminal(&l);++i) {
        struct cfs_lifecycle_task t;
        if(!cfs_lifecycle_next(&l,&c,&t)) continue;
        assert(cfs_lifecycle_admit(&l,t.id,&c));
        if(t.kind==CFS_TASK_INVENTORY) {
            if(t.wire.address==1) {
                feed(&l,t,identity(1,0xa2,0x31,0));ok(&l,t,&c);
            } else if(t.wire.address==2 && assigned) {
                feed(&l,t,identity(2,0xa2,0x32,(uint8_t)(loader&&!global)));
                ok(&l,t,&c);
            } else if(t.wire.address==0xfe) {
                struct k2_frame f=identity(0xfe,0xa1,
                    wrong_uid?0x33:0x32,(uint8_t)(loader&&!global));
                enum cfs_reply_result result=cfs_lifecycle_observe(&l,t.id,&f);
                if(wrong_uid) {
                    assert(result==CFS_REPLY_INVALID);
                    assert(!cfs_lifecycle_finish(&l,t.id,&c,PROBE_INVALID,true,true));
                } else { assert(result==CFS_REPLY_MATCHED);ok(&l,t,&c); }
            } else assert(cfs_lifecycle_finish(&l,t.id,&c,PROBE_TIMEOUT,true,true));
        } else {
            assert(t.kind==CFS_TASK_ASSIGNMENT);
            if(t.wire.global_scope) {
                assert(allow_global && loader && !global);
                global=true;assigned=false;
                assert(!l.devices[0].wire_verified);
                assert(cfs_lifecycle_finish(&l,t.id,&c,PROBE_TIMEOUT,true,true));
            } else if(t.wire.kind==CFS_ASSIGN_COLLECTION) {
                assert(t.wire.response_address==2);
                assert(t.request.bytes[6]==0x32);
                assigned=true;++assignment_count;
                unsigned acks=loader&&!global?1u:3u; // frozen loader trace
                for(unsigned j=0;j<acks;++j)
                    feed(&l,t,identity(2,0xa0,0x32,(uint8_t)(loader&&!global)));
                ok(&l,t,&c);
            } else {
                assert(t.wire.address==2 && (!loader || global));
                feed(&l,t,identity(2,0xa2,0x32,0));
                ok(&l,t,&c);
            }
        }
    }
    if(wrong_uid || (loader&&!allow_global)) {
        assert(l.phase==(wrong_uid?CFS_LIFE_FAILED:CFS_LIFE_LOADER_BLOCKED)
               && !assignment_count && !global);
    } else {
        assert(l.phase==CFS_LIFE_SETTLED && l.devices[1].wire_verified);
        assert(l.devices[1].identity.uid[0]==0x32);
        assert(l.devices[1].policy==CFS_FACT_SKIPPED);
        assert(global==loader && assignment_count==(loader?2u:1u));
    }
}

static void test_retained(bool mismatch)
{
    struct cfs_lifecycle l;
    struct cfs_lifecycle_context c=context();
    c.discover=c.assign=c.policy=false; // active job, observation only
    struct cfs_known_address known[4]={{0}};
    known[1].valid=known[3].valid=true;
    memset(known[1].uid,0x32,K2_UID_SIZE);
    memset(known[3].uid,0x34,K2_UID_SIZE);
    assert(cfs_lifecycle_retained_init(&l,known,&c,24));
    struct cfs_lifecycle_task t=take(&l,&c);
    assert(t.kind==CFS_TASK_INVENTORY && t.wire.address==2);
    struct k2_frame f=identity(2,0xa2,mismatch?0x99:0x32,0);
    if(mismatch) {
        assert(cfs_lifecycle_observe(&l,t.id,&f)==CFS_REPLY_MATCHED);
        assert(!cfs_lifecycle_finish(&l,t.id,&c,PROBE_OK,true,true));
        assert(l.phase==CFS_LIFE_IDENTITY_CHANGED && !l.devices[1].wire_verified);
        return;
    }
    feed(&l,t,f);ok(&l,t,&c);
    t=take(&l,&c);
    assert(t.kind==CFS_TASK_PRESENCE && t.wire.address==2);
    read_state(&l,t,&c);
    t=take(&l,&c);
    assert(t.kind==CFS_TASK_INVENTORY && t.wire.address==4);
    assert(cfs_lifecycle_finish(&l,t.id,&c,PROBE_TIMEOUT,true,true));
    assert(!cfs_lifecycle_next(&l,&c,&t));
    assert(l.phase==CFS_LIFE_SETTLED && l.devices[1].wire_verified &&
           l.devices[1].policy==CFS_FACT_SKIPPED &&
           l.devices[1].presence==CFS_FACT_OBSERVED &&
           !l.devices[3].wire_verified);
    memset(known,0,sizeof(known));
    assert(cfs_lifecycle_retained_init(&l,known,&c,25));
    assert(cfs_lifecycle_terminal(&l));
    assert(!cfs_lifecycle_next(&l,&c,&t));
}

static void test_reclaim_authority_loss(void)
{
    struct cfs_lifecycle l;
    struct cfs_lifecycle_context c=context();
    struct cfs_known_address known[4]={{0}};
    known[0].valid=true;memset(known[0].uid,0x31,K2_UID_SIZE);
    struct cfs_lifecycle_task t;
    assert(cfs_lifecycle_reclaim_init(&l,known,1,&c,30));
    assert(cfs_lifecycle_next(&l,&c,&t));
    c.discover=c.assign=false;++c.revision;
    assert(!cfs_lifecycle_admit(&l,t.id,&c));
    assert(l.phase==CFS_LIFE_AUTHORITY_CANCELLED && !l.mutation_started);
    c.discover=c.assign=true;++c.revision;
    assert(cfs_lifecycle_reclaim_init(&l,known,1,&c,31));
    t=take(&l,&c);
    c.discover=c.assign=false;++c.revision;
    assert(!cfs_lifecycle_finish(&l,t.id,&c,PROBE_TIMEOUT,true,true));
    assert(l.phase==CFS_LIFE_AUTHORITY_CANCELLED && !l.global_started);
    c.discover=c.assign=true;++c.revision;
    assert(cfs_lifecycle_reclaim_init(&l,known,1,&c,32));
    t=take(&l,&c);
    c.discover=c.assign=false;++c.revision;
    assert(!cfs_lifecycle_finish(&l,t.id,&c,PROBE_TIMEOUT,false,true));
    assert(l.phase==CFS_LIFE_FAILED); // unproven physical closure is ambiguity

    c.discover=c.assign=true;++c.revision;
    assert(cfs_lifecycle_reclaim_init(&l,known,1,&c,33));
    for(unsigned i=0;i<4;++i) {
        t=take(&l,&c);
        assert(t.kind==CFS_TASK_INVENTORY && t.wire.address==i+1);
        assert(cfs_lifecycle_finish(&l,t.id,&c,PROBE_TIMEOUT,true,true));
    }
    t=take(&l,&c);
    assert(t.wire.address==0xfe && t.wire.command==0xa1);
    feed(&l,t,identity(0xfe,0xa1,0x31,0));ok(&l,t,&c);
    t=take(&l,&c);
    assert(t.wire.command==0xa0 && t.wire.response_address==1);
    for(unsigned i=0;i<3;++i) feed(&l,t,identity(1,0xa0,0x31,0));
    c.discover=c.assign=false;++c.revision;
    assert(!cfs_lifecycle_finish(&l,t.id,&c,PROBE_OK,true,true));
    assert(l.phase==CFS_LIFE_AUTHORITY_CANCELLED && l.mutation_started &&
           !l.global_started && !l.devices[0].wire_verified);
}

static void test_policy_no_replay(void)
{
    struct cfs_lifecycle l;
    struct cfs_lifecycle_context c=context();
    assert(cfs_lifecycle_init(&l,1,NULL,&c,40,true,false));
    struct cfs_lifecycle_task t=take(&l,&c);
    feed(&l,t,identity(1,0xa2,0x31,0));ok(&l,t,&c);
    t=take(&l,&c);
    assert(t.kind==CFS_TASK_POLICY);
    assert(cfs_lifecycle_finish(&l,t.id,&c,PROBE_TIMEOUT,true,true));
    assert(l.devices[0].policy==CFS_FACT_FAILED && l.devices[0].policy_attempts==1);
    assert(!cfs_lifecycle_next(&l,&c,&t));
    assert(l.phase==CFS_LIFE_SETTLED);

    assert(cfs_lifecycle_init(&l,1,NULL,&c,41,true,false));
    t=take(&l,&c);feed(&l,t,identity(1,0xa2,0x31,0));ok(&l,t,&c);
    t=take(&l,&c);assert(t.kind==CFS_TASK_POLICY);
    const struct k2_frame refused=frame(1,1,0x0d,NULL,0);
    feed(&l,t,refused);ok(&l,t,&c);
    assert(l.devices[0].policy==CFS_FACT_FAILED && l.devices[0].policy_attempts==1);
    assert(!cfs_lifecycle_next(&l,&c,&t));

    assert(cfs_lifecycle_init(&l,1,NULL,&c,42,true,false));
    t=take(&l,&c);feed(&l,t,identity(1,0xa2,0x31,0));ok(&l,t,&c);
    t=take(&l,&c);assert(t.kind==CFS_TASK_POLICY);
    assert(!cfs_lifecycle_finish(&l,t.id,&c,PROBE_TIMEOUT,false,true));
    assert(l.phase==CFS_LIFE_FAILED && !l.devices[0].wire_verified);

    assert(cfs_lifecycle_init(&l,1,NULL,&c,43,true,false));
    t=take(&l,&c);feed(&l,t,identity(1,0xa2,0x31,0));ok(&l,t,&c);
    t=take(&l,&c);assert(t.kind==CFS_TASK_POLICY);
    c.policy=false;++c.revision;
    assert(cfs_lifecycle_finish(&l,t.id,&c,PROBE_TIMEOUT,true,true));
    assert(l.devices[0].policy==CFS_FACT_FAILED && l.devices[0].policy_attempts==1);
    assert(!cfs_lifecycle_next(&l,&c,&t));
}

enum assignment_defect {
    A0_OK, A0_NO_ACK, A0_WRONG_UID, A0_CONFLICT, A0_EXCESS,
    A0_NO_CLOSURE, A0_WRONG_A2, A0_WRONG_MODE
};

static void test_assignment_cardinality(unsigned replies, enum assignment_defect defect)
{
    struct cfs_lifecycle l;
    struct cfs_lifecycle_context c=context();
    assert(cfs_lifecycle_init(&l,1,NULL,&c,50,true,false));
    struct cfs_lifecycle_task t;
    for(unsigned i=0;i<4;++i) {
        t=take(&l,&c);
        assert(t.kind==CFS_TASK_INVENTORY && t.wire.address==i+1);
        assert(cfs_lifecycle_finish(&l,t.id,&c,PROBE_TIMEOUT,true,true));
    }
    t=take(&l,&c);
    assert(t.wire.command==0xa1);
    feed(&l,t,identity(0xfe,0xa1,0x31,0));ok(&l,t,&c);
    t=take(&l,&c);
    assert(t.wire.command==0xa0 && t.wire.response_address==1 &&
           t.wire.expected_replies==3 && t.wire.max_response_ms==500);
    uint64_t old_id=t.id;
    struct k2_frame ack=identity(1,0xa0,0x31,(uint8_t)(defect==A0_WRONG_MODE));
    for(unsigned i=0;i<replies;++i) feed(&l,t,ack);
    if(defect==A0_WRONG_UID) {
        struct k2_frame wrong=identity(1,0xa0,0x32,0);
        assert(cfs_lifecycle_observe(&l,t.id,&wrong)==CFS_REPLY_INVALID);
    } else if(defect==A0_CONFLICT) {
        struct k2_frame wrong=identity(1,0xa0,0x31,1);
        assert(cfs_lifecycle_observe(&l,t.id,&wrong)==CFS_REPLY_INVALID);
    } else if(defect==A0_EXCESS) {
        assert(cfs_lifecycle_observe(&l,t.id,&ack)==CFS_REPLY_INVALID);
    }
    bool closure=defect!=A0_NO_CLOSURE;
    enum probe_result outcome=replies?PROBE_OK:PROBE_TIMEOUT;
    bool expected=defect==A0_OK || defect==A0_WRONG_A2;
    assert(cfs_lifecycle_finish(&l,t.id,&c,outcome,closure,true)==expected);
    assert(!l.devices[0].wire_verified); // ACK is not identity readiness
    if(!expected) {
        assert(l.phase==CFS_LIFE_FAILED);
        assert(!cfs_lifecycle_next(&l,&c,&t));
        return;
    }
    assert(cfs_lifecycle_observe(&l,old_id,&ack)==CFS_REPLY_UNRELATED);
    t=take(&l,&c);
    assert(t.wire.command==0xa2 && t.wire.address==1);
    // A late ACK is never attributed to the subsequent A2 lease.
    assert(cfs_lifecycle_observe(&l,t.id,&ack)==CFS_REPLY_UNRELATED);
    assert(!l.devices[0].wire_verified);
    if(defect==A0_WRONG_A2) {
        feed(&l,t,identity(1,0xa2,0x32,0));
        assert(!cfs_lifecycle_finish(&l,t.id,&c,PROBE_OK,true,true));
        assert(l.phase==CFS_LIFE_FAILED && !l.devices[0].wire_verified);
    } else {
        feed(&l,t,identity(1,0xa2,0x31,0));ok(&l,t,&c);
        assert(l.devices[0].wire_verified);
    }
}

static void test_loader_global_revocation(void)
{
    struct cfs_lifecycle l;
    struct cfs_lifecycle_context c=context();
    struct cfs_known_address known[4]={{0}};
    known[0].valid=true;memset(known[0].uid,0x31,K2_UID_SIZE);
    struct cfs_lifecycle_task t;
    assert(cfs_lifecycle_reclaim_init(&l,known,1,&c,60));
    for(unsigned i=0;i<4;++i) {
        t=take(&l,&c);
        assert(t.kind==CFS_TASK_INVENTORY && t.wire.address==i+1);
        assert(cfs_lifecycle_finish(&l,t.id,&c,PROBE_TIMEOUT,true,true));
    }
    t=take(&l,&c);assert(t.wire.command==0xa1);
    feed(&l,t,identity(0xfe,0xa1,0x31,1));ok(&l,t,&c);
    t=take(&l,&c);assert(t.wire.command==0xa0);
    feed(&l,t,identity(1,0xa0,0x31,1));ok(&l,t,&c);
    assert(!l.devices[0].wire_verified);
    assert(cfs_lifecycle_next(&l,&c,&t) && t.wire.global_scope);
    c.global_reclaim=false;++c.revision;
    assert(!cfs_lifecycle_admit(&l,t.id,&c));
    assert(l.phase==CFS_LIFE_LOADER_BLOCKED && !l.global_started &&
           l.mutation_started && !l.devices[0].wire_verified);
}

static void test_startup_assignment_ack_during_motor_queue_transition(void)
{
    struct cfs_lifecycle l;
    struct cfs_lifecycle_context c=context();
    struct cfs_lifecycle_task t;
    assert(cfs_lifecycle_init(&l,1,NULL,&c,62,true,false));
    for(unsigned i=0;i<4;++i) {
        t=take(&l,&c);assert(t.wire.command==0xa2);
        assert(cfs_lifecycle_finish(&l,t.id,&c,PROBE_TIMEOUT,true,true));
    }
    t=take(&l,&c); assert(t.wire.command==0xa1);
    feed(&l,t,identity(0xfe,0xa1,0x31,0));ok(&l,t,&c);
    t=take(&l,&c);assert(t.wire.command==0xa0);
    for(unsigned i=0;i<3;i++) feed(&l,t,identity(1,0xa0,0x31,0));
    /* Motor startup queued a legitimate MCU operation after A0 admission.
     * CFS generation/identity/discovery permission remain current, idle and
     * new mutation authority temporarily drop. A0 already happened. */
    c.assign=c.policy=c.global_reclaim=false;++c.revision;
    assert(c.discover && c.observe);
    assert(cfs_lifecycle_finish(&l,t.id,&c,PROBE_OK,true,true));
    assert(!cfs_lifecycle_terminal(&l) && !l.devices[0].wire_verified);
    t=take(&l,&c);assert(t.wire.command==0xa2 && t.wire.address==1);
    feed(&l,t,identity(1,0xa2,0x31,0));ok(&l,t,&c);
    assert(l.devices[0].wire_verified && l.devices[0].policy==CFS_FACT_PENDING);
    assert(!cfs_lifecycle_next(&l,&c,&t) && !cfs_lifecycle_terminal(&l));
    c.assign=c.policy=c.global_reclaim=true;++c.revision;
    t=take(&l,&c);assert(t.kind==CFS_TASK_POLICY);read_state(&l,t,&c);
    t=take(&l,&c);assert(t.kind==CFS_TASK_PRESENCE);read_state(&l,t,&c);
    assert(!cfs_lifecycle_next(&l,&c,&t) && l.phase==CFS_LIFE_SETTLED);
}

static void test_startup_assignment_genuine_revocation(void)
{
    for(unsigned variant=0;variant<3;variant++) {
        struct cfs_lifecycle l;
        struct cfs_lifecycle_context c=context();
        struct cfs_lifecycle_task t;
        assert(cfs_lifecycle_init(&l,1,NULL,&c,63+variant,true,false));
        for(unsigned i=0;i<4;++i) {
            t=take(&l,&c);assert(t.wire.command==0xa2);
            assert(cfs_lifecycle_finish(&l,t.id,&c,PROBE_TIMEOUT,true,true));
        }
        t=take(&l,&c);feed(&l,t,identity(0xfe,0xa1,0x31,0));ok(&l,t,&c);
        t=take(&l,&c);assert(t.wire.command==0xa0);
        for(unsigned i=0;i<3;i++) feed(&l,t,identity(1,0xa0,0x31,0));
        c.assign=false;++c.revision;
        if(variant==0) c.discover=false; // actual printing/homing/strap loss
        if(variant==1) ++c.path_epoch;  // same-shaped real authority revoke
        if(variant==2) ++c.cfs_generation;
        assert(!cfs_lifecycle_finish(&l,t.id,&c,PROBE_OK,true,true));
        assert(cfs_lifecycle_terminal(&l) && !l.devices[0].wire_verified);
        assert(!cfs_lifecycle_next(&l,&c,&t));
    }
}

static void test_loader_startup_waits_for_idle_authority(void)
{
    struct cfs_lifecycle l;
    struct cfs_lifecycle_context c=context();
    c.global_reclaim=false;
    struct cfs_lifecycle_task t;
    assert(cfs_lifecycle_init(&l,1,NULL,&c,61,true,false));
    for(unsigned i=0;i<4;++i) {
        t=take(&l,&c);assert(t.wire.command==0xa2);
        assert(cfs_lifecycle_finish(&l,t.id,&c,PROBE_TIMEOUT,true,true));
    }
    t=take(&l,&c);assert(t.wire.command==0xa1);
    feed(&l,t,identity(0xfe,0xa1,0x31,1));ok(&l,t,&c);
    assert(!cfs_lifecycle_next(&l,&c,&t));
    assert(!cfs_lifecycle_terminal(&l) && !l.mutation_started);
    c.global_reclaim=true;++c.revision;
    t=take(&l,&c);assert(t.wire.command==0xa0);
    feed(&l,t,identity(1,0xa0,0x31,1));ok(&l,t,&c);
    assert(cfs_lifecycle_next(&l,&c,&t) && t.wire.global_scope);
    uint64_t id=t.id;
    c.global_reclaim=false;++c.revision;
    assert(!cfs_lifecycle_admit(&l,id,&c));
    assert(!cfs_lifecycle_next(&l,&c,&t) && !l.global_started);
    c.global_reclaim=true;++c.revision;
    assert(cfs_lifecycle_next(&l,&c,&t) && t.id==id);
    assert(cfs_lifecycle_admit(&l,id,&c));
    assert(l.global_started && !l.devices[0].wire_verified);
    assert(cfs_lifecycle_finish(&l,id,&c,PROBE_TIMEOUT,true,true));
    assert(l.phase==CFS_LIFE_REINVENTORY);
}

static void test_loader_capacity_conflict(uint8_t target)
{
    struct cfs_lifecycle l;
    struct cfs_lifecycle_context c=context();
    assert(cfs_lifecycle_init(&l,target,NULL,&c,70,true,false));
    struct cfs_lifecycle_task t;
    for(unsigned i=0;i<20 && !cfs_lifecycle_terminal(&l);++i) {
        assert(cfs_lifecycle_next(&l,&c,&t));
        assert(cfs_lifecycle_admit(&l,t.id,&c));
        assert(t.kind!=CFS_TASK_ASSIGNMENT);
        if(t.kind==CFS_TASK_INVENTORY && t.wire.address==1) {
            feed(&l,t,identity(1,0xa2,0x31,1));ok(&l,t,&c);
        } else if(t.kind==CFS_TASK_INVENTORY &&
                  t.wire.address==2 && target==2) {
            feed(&l,t,identity(2,0xa2,0x32,0));ok(&l,t,&c);
        } else if(t.kind==CFS_TASK_INVENTORY && t.wire.address==0xfe) {
            struct k2_frame f=identity(0xfe,0xa1,0x33,0);
            assert(cfs_lifecycle_observe(&l,t.id,&f)==CFS_REPLY_INVALID);
            assert(!cfs_lifecycle_finish(&l,t.id,&c,PROBE_INVALID,true,true));
        } else if(t.kind==CFS_TASK_INVENTORY) {
            assert(cfs_lifecycle_finish(&l,t.id,&c,PROBE_TIMEOUT,true,true));
        } else {
            read_state(&l,t,&c); // independent app policy/presence may overlap
        }
    }
    assert(l.phase==CFS_LIFE_FAILED && !l.global_started &&
           !l.assignment_active && l.inventory.overflow);
}
static void test_invalid_known_before_tx(void)
{
    struct cfs_lifecycle l;
    struct cfs_lifecycle_context c=context();
    struct cfs_known_address known[4]={{0}};
    known[0].valid=true; // all-zero invalid
    assert(!cfs_lifecycle_init(&l,1,known,&c,71,true,true));
    memset(known[0].uid,0x31,K2_UID_SIZE);
    known[1].valid=true;
    memset(known[1].uid,0x31,K2_UID_SIZE); // duplicate
    assert(!cfs_lifecycle_init(&l,2,known,&c,72,true,true));
    known[1].valid=false; // hidden nonzero UID in invalid slot
    assert(!cfs_lifecycle_init(&l,1,known,&c,73,true,true));
    memset(known[1].uid,0,K2_UID_SIZE);
    assert(cfs_lifecycle_init(&l,1,known,&c,74,true,true));
}

static void test_topology_expiry(void)
{
    struct cfs_lifecycle l;
    struct cfs_lifecycle_context c=context();
    struct cfs_lifecycle_task t;
    assert(cfs_lifecycle_init(&l,1,NULL,&c,80,true,false));
    assert(cfs_lifecycle_next(&l,&c,&t) && !l.admitted);
    assert(cfs_lifecycle_expire(&l)==CFS_EXPIRY_CLOSED);
    assert(l.phase==CFS_LIFE_EXPIRED && cfs_lifecycle_terminal(&l));
    assert(!l.pending && !l.admitted && !l.devices[0].wire_verified);
    assert(!cfs_lifecycle_next(&l,&c,&t));
    assert(cfs_lifecycle_expire(&l)==CFS_EXPIRY_ALREADY_TERMINAL);

    assert(cfs_lifecycle_init(&l,1,NULL,&c,81,true,false));
    t=take(&l,&c);
    assert(cfs_lifecycle_expire(&l)==CFS_EXPIRY_WAIT_CLOSURE);
    assert(l.admitted && l.pending && !cfs_lifecycle_terminal(&l));
    feed(&l,t,identity(1,0xa2,0x31,0));ok(&l,t,&c);
    assert(l.devices[0].wire_verified);
    assert(cfs_lifecycle_expire(&l)==CFS_EXPIRY_CLOSED);
    assert(l.phase==CFS_LIFE_EXPIRED && !l.devices[0].wire_verified);
    assert(!cfs_lifecycle_next(&l,&c,&t));

    // Allocation was acknowledged, but exact App A2 has not verified
    // the new address. The caller must fault rather than publish expiry.
    for(unsigned variant=0;variant<3;++variant) {
        bool loader=variant==1;
        assert(cfs_lifecycle_init(&l,1,NULL,&c,82+variant,true,false));
        for(unsigned i=0;i<4;++i) {
            t=take(&l,&c);assert(t.wire.command==0xa2);
            assert(cfs_lifecycle_finish(&l,t.id,&c,PROBE_TIMEOUT,true,true));
        }
        t=take(&l,&c);assert(t.wire.command==0xa1);
        feed(&l,t,identity(0xfe,0xa1,0x31,(uint8_t)loader));ok(&l,t,&c);
        t=take(&l,&c);assert(t.wire.command==0xa0 && l.mutation_started);
        assert(cfs_lifecycle_expire(&l)==CFS_EXPIRY_WAIT_CLOSURE);
        feed(&l,t,identity(1,0xa0,0x31,(uint8_t)loader));ok(&l,t,&c);
        assert(!l.devices[0].wire_verified);
        if(variant==2) {
            t=take(&l,&c);assert(t.wire.command==0xa2);
            assert(cfs_lifecycle_expire(&l)==CFS_EXPIRY_WAIT_CLOSURE);
            feed(&l,t,identity(1,0xa2,0x31,0));ok(&l,t,&c);
            assert(l.devices[0].wire_verified);
            assert(cfs_lifecycle_expire(&l)==CFS_EXPIRY_CLOSED);
            assert(l.phase==CFS_LIFE_EXPIRED);
        } else {
            assert(cfs_lifecycle_expire(&l)==CFS_EXPIRY_UNCERTAIN);
            assert(l.phase==CFS_LIFE_FAILED);
        }
        assert(!l.devices[0].wire_verified && !cfs_lifecycle_next(&l,&c,&t));
    }
    // Global transition remains uncertain until full settled topology.
    assert(cfs_lifecycle_init(&l,1,NULL,&c,84,true,false));
    l.global_started=true;l.phase=CFS_LIFE_REINVENTORY;
    assert(cfs_lifecycle_expire(&l)==CFS_EXPIRY_UNCERTAIN);
    assert(l.phase==CFS_LIFE_FAILED && l.global_started);
    assert(cfs_lifecycle_init(&l,1,NULL,&c,85,true,false));
    l.phase=CFS_LIFE_SETTLED;
    l.devices[0].wire_verified=true;
    assert(cfs_lifecycle_expire(&l)==CFS_EXPIRY_CLOSED);
    assert(l.phase==CFS_LIFE_EXPIRED && !l.devices[0].wire_verified);
    assert(cfs_lifecycle_expire(&l)==CFS_EXPIRY_ALREADY_TERMINAL);
    assert(cfs_lifecycle_init(&l,1,NULL,&c,86,true,false));
    l.phase=CFS_LIFE_SETTLED;
    l.global_started=true; // completed re-inventory, not in flight
    l.devices[0].wire_verified=true;
    assert(cfs_lifecycle_expire(&l)==CFS_EXPIRY_CLOSED);
    assert(l.phase==CFS_LIFE_EXPIRED && l.global_started &&
           !l.devices[0].wire_verified);
}

int main(void)
{
    test_topology_expiry();test_incremental();test_global();test_safety();
    test_reclaim(false,false,false);test_reclaim(true,false,false);
    test_reclaim(true,true,false);test_reclaim(false,false,true);
    test_retained(false);test_retained(true);test_reclaim_authority_loss();
    test_policy_no_replay();test_loader_capacity_conflict(1);
    test_loader_capacity_conflict(2);test_invalid_known_before_tx();test_loader_global_revocation();test_loader_startup_waits_for_idle_authority();
    test_startup_assignment_ack_during_motor_queue_transition();
    test_startup_assignment_genuine_revocation();
    test_assignment_cardinality(1,A0_OK);
    test_assignment_cardinality(2,A0_OK);
    test_assignment_cardinality(3,A0_OK);
    test_assignment_cardinality(0,A0_NO_ACK);
    test_assignment_cardinality(0,A0_WRONG_UID);
    test_assignment_cardinality(1,A0_CONFLICT);
    test_assignment_cardinality(3,A0_EXCESS);
    test_assignment_cardinality(1,A0_NO_CLOSURE);
    test_assignment_cardinality(1,A0_WRONG_A2);
    test_assignment_cardinality(1,A0_WRONG_MODE);
    puts("CFS lifecycle host tests passed");
}
