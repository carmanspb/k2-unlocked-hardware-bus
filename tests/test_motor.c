// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
//
// This file may be distributed under the terms of the GNU General Public
// License version 3 or later.
//
// Part of K2 Unlocked Hardware Bus.
// Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

#include "motor.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static struct k2_motor_op check(const uint8_t *b, size_t n)
{
    struct k2_motor_op op;
    struct k2_frame f;
    assert(k2_motor_describe(b, n, &op));
    assert(k2_motor_request(&op, b, n, &f));
    assert(k2_frame_valid(&f));
    assert(!memcmp(f.bytes + 1, b, n));
    op.max_response_ms++;
    assert(!k2_motor_request(&op, b, n, &f));
    op.max_response_ms--;
    for (size_t i = 0; i < n; ++i) {
        struct k2_motor_op ignored;
        assert(!k2_motor_describe(b, i, &ignored));
    }
    return op;
}
#define CHECK(...) check((const uint8_t[]){__VA_ARGS__},sizeof((const uint8_t[]){__VA_ARGS__}))
#define REJECT(...) do {const uint8_t b[]={__VA_ARGS__}; struct k2_motor_op rejected; \
  assert(!k2_motor_describe(b,sizeof(b),&rejected));}while(0)

int main(void)
{
    struct k2_motor_op op = CHECK(0xff,4,0,0x0e,1);
    assert(op.silent && op.mutation && op.priority_allowed && !op.safe_retry);
    op = CHECK(0x81,4,0,0x0e,2);
    assert(!op.mutation && op.priority_allowed && !op.silent);
    op = CHECK(0x82,4,0,0x0c,11);
    assert(!op.mutation && op.priority_allowed);
    op = CHECK(0x83,4,0,0x0c,5);
    assert(op.silent && op.priority_allowed && op.mutation && op.max_attempts==1);
    op = CHECK(0x84,4,0,5,1);
    assert(op.silent && op.mutation);
    op = CHECK(0x84,4,0,5,4);
    assert(!op.mutation);
    op = CHECK(0x81,4,0,8,17);
    assert(!op.mutation);
    op = CHECK(0x82,5,0,6,2,0);
    assert(!op.mutation);
    op = CHECK(0x82,7,0,6,1,0,0x11,0x22);
    assert(op.mutation && op.requires_idle && !op.safe_retry);
    op = CHECK(0x83,5,0,7,6,4);
    assert(!op.mutation);
    op = CHECK(0x83,9,0,7,5,4,1,2,3,4);
    assert(op.mutation && op.requires_idle && op.max_response_ms==8000);
    op = CHECK(0x84,4,0,3,0);
    assert(op.mutation && op.max_response_ms==60000);
    op = CHECK(0x21,3,0,6);
    assert(!op.mutation && op.action==MOTOR_BELT_READ);
    op = CHECK(0x22,8,0,8,1,2,3,4,5);
    assert(op.mutation && op.action==MOTOR_BELT_WRITE);
    op = CHECK(0x11,3,0xff,2);
    assert(!op.mutation && op.max_attempts==2);
    REJECT(0x85,4,0,8,17);
    REJECT(0x81,4,0xff,8,17);
    REJECT(0x81,5,0,6,2,255);
    REJECT(0x81,6,0,6,1,0,0);
    REJECT(0xff,4,0,0x0e,2);
    REJECT(0x11,3,0xff,3);
    REJECT(0x21,4,0,2,4);
    REJECT(0x81,5,0,0xc,11,0);
    op = CHECK(0x81,4,0,0xc,11);
    struct k2_frame frame;
    const uint8_t payload[8]={0};
    assert(k2_build_frame(0x81,0,0xc,payload,sizeof(payload),&frame));
    assert(k2_motor_reply_matches(&op,&frame));
    assert(k2_build_frame(0x82,0,0xc,payload,sizeof(payload),&frame));
    assert(!k2_motor_reply_matches(&op,&frame));
    assert(k2_build_frame(0x81,0,5,payload,sizeof(payload),&frame));
    assert(!k2_motor_reply_matches(&op,&frame));
    op = CHECK(0x81,4,0,0xe,2);
    const uint8_t address=0x81;
    assert(k2_build_frame(0x81,8,0xe,&address,1,&frame));
    assert(k2_motor_classify_reply(&op,&frame)==MOTOR_REPLY_INVALID);
    assert(k2_build_frame(0x81,7,0xe,&address,1,&frame));
    assert(k2_motor_reply_matches(&op,&frame));
    assert(k2_build_frame(0x81,0,0xe,payload,sizeof(payload),&frame));
    assert(k2_motor_classify_reply(&op,&frame)==MOTOR_REPLY_INVALID);
    op = CHECK(0x81,4,0,0xc,11);
    assert(k2_build_frame(0x81,2,0xc,payload,sizeof(payload),&frame));
    assert(k2_motor_classify_reply(&op,&frame)==MOTOR_REPLY_INVALID);
    assert(k2_build_frame(0x81,0,0xc,payload,2,&frame));
    assert(k2_motor_classify_reply(&op,&frame)==MOTOR_REPLY_INVALID);
    op = CHECK(0x11,3,0xff,2);
    assert(k2_build_frame(0x11,0,2,(const uint8_t*)"unknown",7,&frame));
    assert(k2_motor_reply_matches(&op,&frame));
    assert(k2_build_frame(0x11,0,2,payload,8,&frame));
    assert(k2_motor_classify_reply(&op,&frame)==MOTOR_REPLY_INVALID);
    assert(k2_build_frame(0x11,3,2,NULL,0,&frame));
    assert(k2_motor_reply_matches(&op,&frame));
    /* Recovery helpers classify wire facts, not authority to replay. */
    assert(!k2_motor_recovery_healthy(&op,&frame)); /* side error */
    assert(k2_build_frame(0x11,0,2,(const uint8_t*)"unknown",7,&frame));
    assert(k2_motor_recovery_healthy(&op,&frame));
    assert(k2_build_frame(0x11,0,2,payload,8,&frame));
    assert(!k2_motor_recovery_healthy(&op,&frame));
    op=CHECK(0x81,4,0,0xc,11);
    assert(k2_build_frame(0x81,0,0xc,payload,8,&frame));
    assert(k2_motor_recovery_healthy(&op,&frame));
    assert(!k2_motor_recovery_event(&frame));
    assert(k2_build_frame(0x82,0,0xc,payload,8,&frame));
    assert(!k2_motor_recovery_healthy(&op,&frame));
    assert(k2_build_frame(0x81,1,0xc,payload,8,&frame));
    assert(!k2_motor_recovery_healthy(&op,&frame));
    assert(k2_motor_recovery_event(&frame));
    uint8_t fault[8]={1};
    assert(k2_build_frame(0x81,2,0xc,fault,8,&frame));
    assert(!k2_motor_recovery_healthy(&op,&frame));
    assert(k2_motor_recovery_event(&frame));
    assert(k2_build_frame(0x81,0,0xc,fault,8,&frame));
    assert(!k2_motor_recovery_healthy(&op,&frame));
    assert(k2_motor_recovery_event(&frame)); /* inconsistent still suspicious */
    assert(k2_build_frame(0x81,0,0xc,fault,1,&frame));
    assert(!k2_motor_recovery_healthy(&op,&frame));
    assert(!k2_motor_recovery_event(&frame));
    assert(k2_build_frame(0x81,8,0xc,NULL,0,&frame));
    assert(k2_motor_recovery_event(&frame));
    frame.bytes[frame.len-1]^=1;
    assert(!k2_motor_recovery_event(&frame));
    assert(!k2_motor_recovery_healthy(&op,&frame));
    const uint8_t one=1,two=2;
    assert(k2_build_frame(0x22,0,0,&one,1,&frame));
    assert(k2_motor_qualified_chatter(&frame));
    frame.bytes[frame.len-1]^=1;
    assert(!k2_motor_qualified_chatter(&frame));
    assert(k2_build_frame(0x21,0,0,&one,1,&frame));
    assert(!k2_motor_qualified_chatter(&frame));
    assert(k2_build_frame(0x22,0,0,&two,1,&frame));
    assert(!k2_motor_qualified_chatter(&frame));
    assert(k2_build_frame(0x22,1,0,&one,1,&frame));
    assert(!k2_motor_qualified_chatter(&frame));
    assert(k2_build_frame(0x22,0,1,&one,1,&frame));
    assert(!k2_motor_qualified_chatter(&frame));
    assert(!k2_motor_recovery_healthy(NULL,NULL));
    assert(!k2_motor_recovery_event(NULL));
    assert(!k2_motor_qualified_chatter(NULL));
    /* Retain maximum frame fragmented parser boundary from old worker
     * test. A payload can contain the frame sync marker itself. */
    uint8_t max_payload[252];
    memset(max_payload,0xf7,sizeof(max_payload));
    assert(k2_build_frame(1,0,0xa,max_payload,sizeof(max_payload),&frame));
    assert(frame.len==258);
    struct k2_parser parser={0};
    struct k2_frame parsed;
    for(size_t i=0;i<frame.len;i++) {
        enum k2_parse_result state=k2_feed(&parser,frame.bytes[i],i+1,&parsed);
        assert(state==(i+1==frame.len?K2_RX_FRAME:K2_RX_NONE));
        if(i==99) assert(!k2_expire_partial(&parser,150,1000));
    }
    assert(parsed.len==frame.len && !memcmp(parsed.bytes,frame.bytes,frame.len));
    puts("motor protocol tests passed");
}
