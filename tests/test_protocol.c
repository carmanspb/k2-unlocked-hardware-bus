// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
//
// This file may be distributed under the terms of the GNU General Public
// License version 3 or later.
//
// Part of K2 Unlocked Hardware Bus.
// Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

#include "protocol.h"
#include "inventory.h"
#include "ipc.h"
#include "safety.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static struct k2_frame identity(uint8_t addr, uint8_t fn, uint8_t marker)
{
    struct k2_frame f;
    uint8_t payload[14] = {1,0,marker};
    assert(k2_build_frame(addr,0,fn,payload,sizeof(payload),&f));
    return f;
}
static void frames(void)
{
    struct k2_frame f,g;
    const struct k2_adapter *a=k2_adapter_for(K2_A1);
    struct k2_operation op;
    assert(a && a->describe(K2_A1,0xfe,&op));
    assert(a->request(&op,&f));
    static const uint8_t exact[]={0xf7,0xfe,5,0,0xa1,0xfe,0xfe,0xf8};
    // Independent CRC calculation against actual pinned wire vectors.
    assert(f.len==sizeof(exact));
    assert(!memcmp(f.bytes,exact,sizeof(exact)));
    assert(k2_frame_valid(&f));
    assert(!a->describe(K2_A2,0xfe,&op));
    struct k2_parser p={0};
    for(size_t i=0;i<f.len;i++) {
        enum k2_parse_result r=k2_feed(&p,f.bytes[i],i+1,&g);
        assert(r==(i+1==f.len?K2_RX_FRAME:K2_RX_NONE));
    }
    assert(g.len==f.len&&!memcmp(g.bytes,f.bytes,f.len));
    assert(p.partial.len==0);
    f.bytes[f.len-1]^=1;
    enum k2_parse_result r=K2_RX_NONE;
    for(size_t i=0;i<f.len;i++) r=k2_feed(&p,f.bytes[i],i+1,&g);
    assert(r==K2_RX_BAD_CRC);
    k2_expire_partial(&p,1000,100);
    assert(!p.partial.len);
    assert(k2_adapter_for((enum k2_op)99)==NULL);
    // Truncated/bogus length followed by a complete concatenated frame.
    uint8_t prefix[] = {0xf7, 1, 250};
    for (size_t i=0;i<sizeof(prefix);i++)
        assert(k2_feed(&p,prefix[i],1,&g)==K2_RX_NONE);
    for (size_t i=0;i<sizeof(exact);i++)
        assert(k2_feed(&p,exact[i],2,&g)==K2_RX_NONE);
    assert(k2_expire_partial(&p,1000,100));
    assert(k2_pull(&p,&g)==K2_RX_FRAME);
    assert(g.len==sizeof(exact)&&!memcmp(g.bytes,exact,sizeof(exact)));
    assert(!p.partial.len);
}
static void inventory_test(void)
{
    struct inventory in;
    struct k2_operation op;
    struct k2_identity id;
    inventory_init(&in,2);
    assert(inventory_next(&in,&op)&&op.op==K2_A2&&op.address==1);
    struct k2_frame f=identity(1,0xa2,7);
    assert(k2_identity_decode(&op,&f,&id));
    assert(inventory_observe(&in,&op,&id));
    inventory_finish(&in,&op,PROBE_OK);
    for(uint8_t address=2;address<=4;address++){
        assert(inventory_next(&in,&op)&&op.address==address);
        inventory_finish(&in,&op,PROBE_TIMEOUT);
    }
    assert(inventory_next(&in,&op)&&op.op==K2_A1);
    f=identity(0xfe,0xa1,8);
    assert(k2_identity_decode(&op,&f,&id));
    assert(inventory_observe(&in,&op,&id));
    assert(inventory_observe(&in,&op,&id)); // repeated reply not extra unit
    inventory_finish(&in,&op,PROBE_OK);
    assert(in.phase==INV_COMPLETE);
    assert(in.count==1&&inventory_verified(&in)==1);
    assert(in.addressed[3].status==INV_NOT_OBSERVED);
    // More identities than requested capacity: failed, never authorize assignment.
    inventory_init(&in,1);
    for(int i=0;i<4;i++) {assert(inventory_next(&in,&op)); inventory_finish(&in,&op,PROBE_TIMEOUT);}
    assert(inventory_next(&in,&op));
    f=identity(0xfe,0xa1,1);
    assert(k2_identity_decode(&op,&f,&id)&&inventory_observe(&in,&op,&id));
    f=identity(0xfe,0xa1,2);
    assert(k2_identity_decode(&op,&f,&id)&&!inventory_observe(&in,&op,&id));
    inventory_finish(&in,&op,PROBE_INVALID);
    assert(in.phase==INV_FAILED&&in.overflow);
}
static void ipc_test(void)
{
    struct ipc_packet p={.kind=IPC_INVENTORY,.id=0xabcdef0012345678,.size=1};
    p.payload[0]=4;
    uint8_t buf[IPC_MAX];
    size_t len=ipc_encode(&p,buf);
    assert(len==17);
    struct ipc_packet out;
    assert(ipc_decode(buf,len,&out));
    assert(out.id==p.id&&out.payload[0]==4&&out.kind==p.kind);
    assert(!ipc_decode(buf,len-1,&out));
    buf[5]=1; assert(!ipc_decode(buf,len,&out));
}
static void safety_test(void)
{
    struct ipc_packet p={.kind=IPC_CONTEXT,.size=60};
    struct k2_context c;
    k2_put_le(p.payload,11,8);
    k2_put_le(p.payload+8,5,8);
    k2_put_le(p.payload+16,CTX_IDLE|CTX_MOTOR_STARTUP|CTX_STRAP_HELD,4);
    k2_put_le(p.payload+20,3,8);
    k2_put_le(p.payload+28,2,8);
    assert(k2_context_decode(&p,11,4,&c));
    assert(!k2_context_decode(&p,12,4,&c));
    assert(!k2_context_decode(&p,11,5,&c));
    assert(k2_context_allows(&c,11,5,SAFETY_MOTOR_STRAP));
    assert(!k2_context_allows(&c,11,4,SAFETY_MOTOR_STRAP));
    assert(!k2_context_allows(&c,11,5,SAFETY_RFID));
    assert(!k2_context_allows(&c,11,5,SAFETY_DISCOVER));
    k2_put_le(p.payload+16,CTX_STRAP_RESTORED|CTX_MOTOR_TERMINAL,4);
    assert(k2_context_decode(&p,11,4,&c));
    assert(k2_context_allows(&c,11,5,SAFETY_MOTOR_RUNTIME));
    assert(!k2_context_allows(&c,11,5,SAFETY_RFID));
    k2_put_le(p.payload+16,CTX_IDLE|CTX_HOMING,4);
    assert(!k2_context_decode(&p,11,4,&c));

    p=(struct ipc_packet){.kind=IPC_REQUEST,.size=41};
    k2_put_le(p.payload+8,5,8);
    k2_put_le(p.payload+16,500,4);
    p.payload[20]=1;
    p.payload[37]=1;
    p.payload[38]=3;
    p.payload[40]=0xa2;
    struct k2_request r;
    assert(k2_request_decode(&p,&r));
    assert(r.revision==5&&r.response_ms==500&&r.frame.bytes[4]==0xa2);
    assert(k2_frame_valid(&r.frame));
    p.payload[21]=0x80;
    assert(!k2_request_decode(&p,&r));
    p.payload[21]=0;
    p.payload[38]=4;
    assert(!k2_request_decode(&p,&r));
}
static void fuzz(void)
{
    struct k2_parser p={0};
    struct k2_frame out;
    struct ipc_packet msg;
    uint32_t seed=0x4253411;
    uint8_t input[IPC_MAX]={0};
    for(unsigned i=0;i<100000;i++) {
        seed=seed*1664525u+1013904223u;
        uint8_t b=(uint8_t)(seed>>24);
        enum k2_parse_result r=k2_feed(&p,b,i+1,&out);
        if(r==K2_RX_FRAME) assert(k2_frame_valid(&out));
        k2_expire_partial(&p,i+1,100);
        input[i%sizeof(input)]=b;
        if(i%97==0) (void)ipc_decode(input,i%sizeof(input),&msg);
        assert(p.partial.len<=K2_FRAME_MAX);
    }
}
int main(void)
{
    frames(); inventory_test(); ipc_test(); safety_test(); fuzz();
    puts("native protocol/inventory/IPC/fuzz assertions PASS");
    return 0;
}
