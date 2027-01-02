// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
//
// This file may be distributed under the terms of the GNU General Public
// License version 3 or later.
//
// Part of K2 Unlocked Hardware Bus.
// Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

// Synthetic identities and frames; no physical hardware or firmware fixture.
#include "cfs_ops.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static struct k2_identity ident(uint8_t byte, uint8_t mode)
{
    struct k2_identity id = {.mode = mode};
    memset(id.uid, byte, sizeof(id.uid));
    return id;
}

static struct k2_frame frame(uint8_t addr, uint8_t h, uint8_t fn,
                             const uint8_t *p, size_t n)
{
    struct k2_frame f;
    assert(k2_build_frame(addr, h, fn, p, n, &f));
    return f;
}

static struct cfs_wire_op describe(uint8_t addr, uint8_t h, uint8_t fn,
                                   const uint8_t *p, size_t n)
{
    struct cfs_wire_op op;
    struct k2_frame f = frame(addr, h, fn, p, n);
    assert(cfs_describe_frame(&f, &op));
    return op;
}

static void reject(uint8_t addr, uint8_t h, uint8_t fn,
                   const uint8_t *p, size_t n)
{
    struct cfs_wire_op op;
    struct k2_frame f = frame(addr, h, fn, p, n);
    assert(!cfs_describe_frame(&f, &op));
}

static void classify(const struct cfs_wire_op *op, uint8_t addr,
                     uint8_t status, uint8_t cmd,
                     const uint8_t *p, size_t n,
                     enum cfs_reply_result expected)
{
    struct k2_frame f = frame(addr, status, cmd, p, n);
    assert(cfs_classify_reply(op, &f, NULL) == expected);
}

static void test_identity_wires(void)
{
    struct k2_identity id = ident(0x13, 0);
    uint8_t assign[13] = {3};
    memcpy(assign + 1, id.uid, K2_UID_SIZE);
    uint8_t payload[14] = {1, 0};
    memcpy(payload + 2, id.uid, K2_UID_SIZE);
    struct cfs_wire_op op = describe(0xfe, 0, 0xa0, assign, sizeof(assign));
    assert(op.kind == CFS_ASSIGN_COLLECTION && op.expected_replies == 3 &&
           op.response_address == 3 && op.mutation &&
           op.safety == CFS_TOPOLOGY_MUTATION);
    classify(&op, 3, 0, 0xa0, payload, sizeof(payload), CFS_REPLY_MATCHED);
    classify(&op, 4, 0, 0xa0, payload, sizeof(payload), CFS_REPLY_UNRELATED);
    payload[13] ^= 1;
    classify(&op, 3, 0, 0xa0, payload, sizeof(payload), CFS_REPLY_INVALID);
    payload[13] ^= 1;
    classify(&op, 3, 1, 0xa0, payload, sizeof(payload), CFS_REPLY_INVALID);
    classify(&op, 3, 0, 0xa0, payload, sizeof(payload)-1, CFS_REPLY_INVALID);
    classify(&op, 3, 0, 0xa1, payload, sizeof(payload), CFS_REPLY_UNRELATED);
    struct k2_frame crc = frame(3, 0, 0xa0, payload, sizeof(payload));
    crc.bytes[crc.len - 1] ^= 1;
    assert(cfs_classify_reply(&op, &crc, NULL) == CFS_REPLY_INVALID);

    uint8_t disc[] = {0xfe, 0xfe};
    op = describe(0xfe, 0, 0xa1, disc, sizeof(disc));
    assert(op.kind == CFS_DISCOVERY_COLLECTION && !op.expected_replies &&
           op.max_response_ms == 2000 && !op.mutation);
    classify(&op, 0xfe, 0, 0xa1, payload, sizeof(payload), CFS_REPLY_MATCHED);
    payload[0] = 2;
    classify(&op, 0xfe, 0, 0xa1, payload, sizeof(payload), CFS_REPLY_INVALID);
    payload[0] = 1; payload[1] = 2;
    classify(&op, 0xfe, 0, 0xa1, payload, sizeof(payload), CFS_REPLY_INVALID);
    payload[1] = 0; memset(payload + 2, 0, K2_UID_SIZE);
    classify(&op, 0xfe, 0, 0xa1, payload, sizeof(payload), CFS_REPLY_INVALID);

    op = describe(4, 0, 0xa2, NULL, 0);
    assert(op.max_response_ms == 500 && !op.verified_address_required);
    reject(0, 0, 0xa2, NULL, 0);
    reject(5, 0, 0xa2, NULL, 0);
    reject(0xfe, 0xff, 0xa1, disc, sizeof(disc));
    reject(0xfe, 0, 0xa1, disc, 1);
    memset(assign + 1, 0, K2_UID_SIZE);
    reject(0xfe, 0, 0xa0, assign, sizeof(assign));

    uint8_t start = 1;
    op = describe(0xff, 0, 0x0b, &start, 1);
    assert(op.kind == CFS_OPTIONAL_REPLY && op.global_scope && op.mutation);
    classify(&op, 3, 0, 0x0b, NULL, 0, CFS_REPLY_UNEXPECTED);
    classify(&op, 3, 0, 0xa2, NULL, 0, CFS_REPLY_UNRELATED);
    reject(3, 0, 0x0b, &start, 1);
}

static void test_addressed_wires(void)
{
    uint8_t mask = 0x0f;
    struct cfs_wire_op op = describe(1, 0xff, 0x02, &mask, 1);
    assert(op.verified_address_required && !op.mutation);
    static const uint8_t records[] = "A:busy;B:unknown;C:;D:none";
    classify(&op, 1, 0, 0x02, records, sizeof(records)-1, CFS_REPLY_MATCHED);
    static const uint8_t unknown_mat[] = "A:Jan 12026IEMA01F000100000000330000001abc";
    classify(&op, 1, 0, 0x02, unknown_mat, sizeof(unknown_mat)-1, CFS_REPLY_MATCHED);
    static const uint8_t duplicate[] = "A:busy;A:none";
    classify(&op, 1, 0, 0x02, duplicate, sizeof(duplicate)-1, CFS_REPLY_INVALID);
    static const uint8_t malformed[] = "E:none";
    classify(&op, 1, 0, 0x02, malformed, sizeof(malformed)-1, CFS_REPLY_INVALID);
    uint8_t nonascii[] = {'A', ':', 0xff};
    classify(&op, 1, 0, 0x02, nonascii, sizeof(nonascii), CFS_REPLY_INVALID);
    classify(&op, 1, 2, 0x02, records, sizeof(records)-1, CFS_REPLY_INVALID);
    classify(&op, 1, 2, 0x02, NULL, 0, CFS_REPLY_MATCHED);

    op = describe(1, 0xff, 0x03, &mask, 1);
    uint8_t four[4] = {1,2,3,4};
    classify(&op, 1, 0, 0x03, four, 4, CFS_REPLY_MATCHED);
    classify(&op, 1, 0, 0x03, four, 3, CFS_REPLY_INVALID);

    uint8_t tracking[] = {2,0};
    op = describe(1, 0xff, 0x04, tracking, 2);
    assert(op.safety == CFS_PATH_MUTATION);
    classify(&op, 1, 3, 0x04, NULL, 0, CFS_REPLY_MATCHED);
    tracking[0] = 3; reject(1,0xff,0x04,tracking,2);

    op = describe(1, 0xff, 0x05, NULL, 0);
    classify(&op, 1, 0, 0x05, &mask, 1, CFS_REPLY_MATCHED);
    uint8_t selector = 1;
    op = describe(1, 0xff, 0x08, &selector, 1);
    uint8_t invalid_mask = 0x10;
    classify(&op, 1, 0, 0x08, &invalid_mask, 1, CFS_REPLY_INVALID);
    classify(&op, 1, 1, 0x08, NULL, 0, CFS_REPLY_MATCHED);
    selector = 2; reject(1,0xff,0x08,&selector,1);

    op = describe(4, 0xff, 0x0a, NULL, 0);
    uint8_t state[] = {0xff,1,0,2,1,2};
    classify(&op, 4, 0x50, 0x0a, state, 6, CFS_REPLY_MATCHED);
    state[3] = 1;
    classify(&op, 4, 0x50, 0x0a, state, 6, CFS_REPLY_INVALID);
    uint8_t events[] = {0,1,2,3};
    classify(&op, 4, 0x30, 0x0a, events, 4, CFS_REPLY_MATCHED);
    events[3] = 4;
    classify(&op, 4, 0x30, 0x0a, events, 4, CFS_REPLY_INVALID);

    uint8_t control[] = {0x0f,2};
    op = describe(1, 0xff, 0x0d, control, 2);
    assert(op.max_response_ms == 760000 && op.safety == CFS_PATH_MUTATION);
    classify(&op, 1, 0x19, 0x0d, NULL, 0, CFS_REPLY_MATCHED);
    control[0] = 1;
    op = describe(1, 0xff, 0x0d, control, 2);
    assert(op.max_response_ms == 190000);
    control[0] = 0; control[1] = 1;
    op = describe(1, 0xff, 0x0d, control, 2);
    assert(op.safety == CFS_POLICY_MUTATION);
    classify(&op, 1, 3, 0x0d, NULL, 0, CFS_REPLY_INVALID);

    selector = 1;
    op = describe(1, 0xff, 0x0e, &selector, 1);
    /* NaN is a valid wire payload but Klipper will reject it as motion evidence. */
    uint8_t nan[] = {0x7f,0xc0,0,0};
    classify(&op, 1, 0, 0x0e, nan, 4, CFS_REPLY_MATCHED);
    classify(&op, 1, 0, 0x0e, nan, 3, CFS_REPLY_INVALID);

    uint8_t load[] = {1,0,0};
    op = describe(1, 0xff, 0x10, load, 3);
    assert(op.max_response_ms == 45000 && op.safety == CFS_PATH_MUTATION);
    classify(&op, 1, 1, 0x10, NULL, 0, CFS_REPLY_MATCHED);
    classify(&op, 1, 1, 0x10, &selector, 1, CFS_REPLY_MATCHED);
    classify(&op, 1, 0, 0x10, NULL, 0, CFS_REPLY_INVALID);
    load[1] = 5;
    op = describe(1, 0xff, 0x10, load, 3);
    classify(&op, 1, 0x0c, 0x10, four, 4, CFS_REPLY_MATCHED);
    classify(&op, 1, 0x0c, 0x10, NULL, 0, CFS_REPLY_INVALID);
    load[1] = 7; load[2] = 3;
    op = describe(1, 0xff, 0x10, load, 3);
    classify(&op, 1, 0x0e, 0x10, NULL, 0, CFS_REPLY_MATCHED);
    load[2] = 0; reject(1,0xff,0x10,load,3);

    uint8_t unload[] = {1,1};
    op = describe(1, 0xff, 0x11, unload, 2);
    assert(op.max_response_ms == 45000);
    classify(&op, 1, 0x19, 0x11, NULL, 0, CFS_REPLY_MATCHED);
    unload[0] = 0; unload[1] = 0;
    op = describe(1, 0xff, 0x11, unload, 2);
    assert(op.max_response_ms == 7000);
    classify(&op, 1, 0x13, 0x11, NULL, 0, CFS_REPLY_MATCHED);
    classify(&op, 1, 0x19, 0x11, NULL, 0, CFS_REPLY_INVALID);
    reject(0x11,0xff,0x02,&mask,1);
    reject(1,0xff,0x12,NULL,0);
}

static struct inventory closed_inventory(uint8_t target)
{
    struct inventory inv = {.phase = INV_COMPLETE, .target = target};
    for (size_t i=0; i<K2_DEVICE_MAX; ++i) inv.addressed[i].status = INV_NOT_OBSERVED;
    return inv;
}

static void assert_req(struct cfs_assignment *plan, uint64_t generation,
                       uint8_t function, uint8_t address, uint8_t assignment)
{
    struct k2_frame f;
    assert(cfs_assignment_next(plan, 1, generation, 3, true, &f) ==
           CFS_ASSIGN_TRANSMIT);
    assert(f.bytes[4] == function && f.bytes[1] == address);
    if (function == CFS_AUTO_ASSIGN) assert(f.bytes[5] == assignment);
    struct cfs_wire_op op;
    assert(cfs_describe_frame(&f, &op));
}

static void test_regular_assignment(void)
{
    struct inventory inv = closed_inventory(4);
    struct k2_identity A = ident(1,0), B = ident(2,0),
                       C = ident(3,0), D = ident(4,0);
    inv.addressed[1] = (struct inv_item){.status=INV_VERIFIED,.identity=A};
    inv.unassigned[0]=D; inv.unassigned[1]=B; inv.unassigned[2]=C; inv.count=3;
    struct cfs_known_address known[4]={{0}};
    known[3].valid=true; memcpy(known[3].uid, B.uid, K2_UID_SIZE);
    struct cfs_assignment plan;
    assert(cfs_assignment_init(&plan,&inv,known,1,2,3,0x0d,true));
    assert_req(&plan,2,0xa0,0xfe,1);
    assert(cfs_assignment_finish(&plan,true,true,&D));
    assert_req(&plan,2,0xa2,1,0);
    assert(cfs_assignment_finish(&plan,true,true,&D));
    assert_req(&plan,2,0xa0,0xfe,4);
    assert(cfs_assignment_finish(&plan,true,true,&B));
    assert_req(&plan,2,0xa2,4,0);
    assert(cfs_assignment_finish(&plan,true,true,&B));
    assert_req(&plan,2,0xa0,0xfe,3);
    assert(cfs_assignment_finish(&plan,true,true,&C));
    assert_req(&plan,2,0xa2,3,0);
    assert(cfs_assignment_finish(&plan,true,true,&C));
    struct k2_frame f;
    assert(cfs_assignment_next(&plan,1,2,3,true,&f)==CFS_ASSIGN_NONE);
    assert(plan.state==CFS_ASSIGN_COMPLETE);
    for(size_t i=0;i<4;i++) assert(plan.entries[i].verified);
}

static void test_global_transition(void)
{
    struct inventory inv = closed_inventory(4);
    struct k2_identity a = ident(1,0), b = ident(2,1),
                       c = ident(3,1), d = ident(4,0);
    inv.addressed[0]=(struct inv_item){.status=INV_VERIFIED,.identity=a};
    inv.unassigned[0]=b; inv.unassigned[1]=c; inv.unassigned[2]=d;inv.count=3;
    struct cfs_assignment plan;
    assert(cfs_assignment_init(&plan,&inv,NULL,1,2,3,0x0e,true));
    assert_req(&plan,2,0xa0,0xfe,2);
    assert(cfs_assignment_finish(&plan,true,true,&b));
    assert(plan.entries[1].loader_allocated && !plan.entries[1].verified &&
           !plan.entries[1].addressed);
    assert_req(&plan,2,0xa0,0xfe,3);
    assert(cfs_assignment_finish(&plan,true,true,&c));
    assert(plan.entries[2].loader_allocated && !plan.entries[2].verified &&
           !plan.entries[2].addressed);
    assert_req(&plan,2,0x0b,0xff,0);
    for(size_t i=0;i<4;i++) assert(!plan.entries[i].verified);
    assert(plan.topology_invalidated);
    assert(cfs_assignment_finish(&plan,true,true,NULL));
    struct k2_frame f;
    assert(cfs_assignment_next(&plan,1,2,3,true,&f)==CFS_ASSIGN_SCAN_AGAIN);
    struct cfs_assignment saved=plan;
    struct inventory fresh=closed_inventory(4);
    fresh.addressed[0]=(struct inv_item){.status=INV_VERIFIED,.identity=a};
    b.mode=0; c.mode=0;
    fresh.unassigned[0]=c; fresh.unassigned[1]=d; fresh.unassigned[2]=b;
    fresh.count=3;
    assert(!cfs_assignment_reconcile(&plan,&fresh,1,2,3,0x0e,true));
    plan=saved;
    struct inventory wrong=fresh;
    wrong.addressed[0].identity=ident(9,0);
    assert(!cfs_assignment_reconcile(&plan,&wrong,1,4,3,0x0e,true));
    plan=saved;
    assert(cfs_assignment_reconcile(&plan,&fresh,1,4,3,0x0e,true));
    assert(plan.entries[0].verified);
    assert_req(&plan,4,0xa0,0xfe,3);
    assert(cfs_assignment_finish(&plan,true,true,&c));
    assert_req(&plan,4,0xa2,3,0);
    assert(cfs_assignment_finish(&plan,true,true,&c));
    assert_req(&plan,4,0xa0,0xfe,4);
    assert(cfs_assignment_finish(&plan,true,true,&d));
    assert_req(&plan,4,0xa2,4,0);
    assert(cfs_assignment_finish(&plan,true,true,&d));
    assert_req(&plan,4,0xa0,0xfe,2);
    assert(cfs_assignment_finish(&plan,true,true,&b));
    assert_req(&plan,4,0xa2,2,0);
    assert(cfs_assignment_finish(&plan,true,true,&b));
    assert(cfs_assignment_next(&plan,1,4,3,true,&f)==CFS_ASSIGN_NONE);
    assert(plan.state==CFS_ASSIGN_COMPLETE);
}

static void test_loader_allocation_negative(void)
{
    struct inventory inv=closed_inventory(1);
    struct k2_identity loader=ident(1,1);
    inv.unassigned[0]=loader;inv.count=1;
    struct cfs_assignment plan;
    assert(cfs_assignment_init(&plan,&inv,NULL,1,2,3,0x0f,true));
    assert_req(&plan,2,0xa0,0xfe,1);
    struct k2_identity app=ident(1,0);
    assert(!cfs_assignment_finish(&plan,true,true,&app));
    assert(plan.state==CFS_ASSIGN_FAILED && !plan.entries[0].loader_allocated);
    assert(cfs_assignment_init(&plan,&inv,NULL,1,2,3,0x0f,true));
    assert_req(&plan,2,0xa0,0xfe,1);
    struct k2_identity wrong=ident(2,1);
    assert(!cfs_assignment_finish(&plan,true,true,&wrong));
    assert(plan.state==CFS_ASSIGN_FAILED);
    assert(cfs_assignment_init(&plan,&inv,NULL,1,2,3,0x0f,true));
    assert_req(&plan,2,0xa0,0xfe,1);
    assert(!cfs_assignment_finish(&plan,true,false,&loader));
    assert(plan.state==CFS_ASSIGN_FAILED);
    assert(cfs_assignment_init(&plan,&inv,NULL,1,2,3,0x0f,true));
    assert_req(&plan,2,0xa0,0xfe,1);
    assert(cfs_assignment_finish(&plan,true,true,&loader));
    assert_req(&plan,2,0x0b,0xff,0);
    assert(cfs_assignment_finish(&plan,true,true,NULL));
    // Same loader still in mode 1 is not application-mode evidence.
    assert(!cfs_assignment_reconcile(&plan,&inv,1,3,3,0x0f,true));
    assert(plan.state==CFS_ASSIGN_FAILED && !plan.entries[0].verified);
}

static void test_forged_surplus_inventory_rejected(void)
{
    struct inventory inv=closed_inventory(1);
    inv.addressed[0]=(struct inv_item){.status=INV_LOADER,.identity=ident(1,1)};
    inv.unassigned[0]=ident(2,0);
    inv.count=1;
    struct cfs_assignment plan;
    assert(!cfs_assignment_init(&plan,&inv,NULL,1,2,3,0x0e,true));
    inv=closed_inventory(2);
    inv.addressed[0]=(struct inv_item){.status=INV_LOADER,.identity=ident(1,1)};
    inv.unassigned[0]=ident(2,0);inv.unassigned[1]=ident(3,0);inv.count=2;
    assert(!cfs_assignment_init(&plan,&inv,NULL,1,2,3,0x0e,true));
}

static void test_assignment_negative_controls(void)
{
    struct inventory inv=closed_inventory(1);
    struct k2_identity a=ident(1,0), b=ident(2,0);
    inv.unassigned[0]=a; inv.count=1;
    struct cfs_assignment plan;
    assert(!cfs_assignment_init(&plan,&inv,NULL,1,2,3,0x0f,false));
    assert(!cfs_assignment_init(&plan,&inv,NULL,1,2,3,0,true));
    inv.addressed[0].status=INV_UNKNOWN;
    assert(!cfs_assignment_init(&plan,&inv,NULL,1,2,3,0x0f,true));
    assert(cfs_assignment_init(&plan,&inv,NULL,1,2,3,0x0e,true));
    struct k2_frame f;
    assert(cfs_assignment_next(&plan,1,2,3,false,&f)==CFS_ASSIGN_NONE);
    assert(plan.state==CFS_ASSIGN_FAILED);
    assert(cfs_assignment_init(&plan,&inv,NULL,1,2,3,0x0e,true));
    assert(cfs_assignment_next(&plan,1,2,4,true,&f)==CFS_ASSIGN_NONE);
    assert(plan.state==CFS_ASSIGN_FAILED);
    assert(cfs_assignment_init(&plan,&inv,NULL,1,2,3,0x0e,true));
    assert_req(&plan,2,0xa0,0xfe,2);
    assert(!cfs_assignment_finish(&plan,true,false,&a));
    assert(plan.state==CFS_ASSIGN_FAILED);
    assert(cfs_assignment_init(&plan,&inv,NULL,1,2,3,0x0e,true));
    assert_req(&plan,2,0xa0,0xfe,2);
    assert(cfs_assignment_finish(&plan,true,true,&a));
    assert_req(&plan,2,0xa2,2,0);
    assert(!cfs_assignment_finish(&plan,true,true,&b));
    assert(plan.state==CFS_ASSIGN_FAILED);

    /* A target already met skips new probes/assignments. */
    inv=closed_inventory(1); inv.addressed[0]=(struct inv_item){
        .status=INV_VERIFIED,.identity=a};
    inv.addressed[1].status=INV_UNKNOWN;
    inv.addressed[2].status=INV_UNKNOWN;
    inv.addressed[3].status=INV_UNKNOWN;
    assert(cfs_assignment_init(&plan,&inv,NULL,1,2,3,0,true));
    assert(cfs_assignment_next(&plan,1,2,3,true,&f)==CFS_ASSIGN_NONE);
    assert(plan.state==CFS_ASSIGN_COMPLETE);

    inv=closed_inventory(1); inv.conflict=true;
    assert(!cfs_assignment_init(&plan,&inv,NULL,1,2,3,0x0f,true));
    inv.conflict=false;inv.overflow=true;
    assert(!cfs_assignment_init(&plan,&inv,NULL,1,2,3,0x0f,true));
    inv.overflow=false;
    assert(cfs_assignment_init(&plan,&inv,NULL,1,2,3,0x0f,true));
    assert(cfs_assignment_next(&plan,1,2,3,true,&f)==CFS_ASSIGN_NONE);
    assert(plan.state==CFS_ASSIGN_COMPLETE);
}

static void test_recovery_classifier(void)
{
    struct cfs_wire_op op = describe(1, 0xff, 0x0a, NULL, 0);
    uint8_t payload[] = {32, 40, 0, 0, 0, 1};
    struct k2_frame f = frame(1, 0, 0x0a, payload, 6);
    assert(cfs_recovery_healthy(&op, &f));
    assert(!cfs_recovery_event(&f));
    payload[3] = 2;
    f = frame(1, 0, 0x0a, payload, 6);
    assert(cfs_recovery_healthy(&op, &f));
    assert(!cfs_recovery_event(&f));
    f = frame(2, 0, 0x0a, payload, 6);
    assert(!cfs_recovery_healthy(&op, &f));
    assert(!cfs_recovery_event(&f));
    f = frame(1, 0x50, 0x0a, payload, 6);
    assert(!cfs_recovery_healthy(&op, &f));
    assert(cfs_recovery_event(&f));
    payload[2] = 0x80; /* Even a flag without low slot bits is not healthy. */
    f = frame(1, 0, 0x0a, payload, 6);
    assert(!cfs_recovery_healthy(&op, &f));
    assert(cfs_recovery_event(&f));
    payload[2] = 0x90;
    f = frame(3, 0, 0x0a, payload, 6);
    assert(cfs_recovery_event(&f));
    payload[2] = 0;
    for (uint8_t state = 0; state < 6; ++state) {
        payload[3] = state;
        f = frame(1, 0, 0x0a, payload, 6);
        assert(cfs_recovery_healthy(&op, &f) ==
               (state == 0 || state == 2));
        assert(cfs_recovery_event(&f) == (state == 4));
    }
    for (uint8_t state = 0; state <= 2; state += 2) {
        payload[3] = state;
        for (uint8_t mask = 0; mask <= 0x0f; ++mask) {
            payload[4] = mask;
            const bool conflict = mask && (mask & (mask - 1u));
            f = frame(1, 0, 0x0a, payload, 6);
            assert(cfs_recovery_healthy(&op, &f) == !conflict);
            assert(cfs_recovery_event(&f) == conflict);
            f = frame(2, 0, 0x0a, payload, 6);
            assert(!cfs_recovery_healthy(&op, &f));
            assert(cfs_recovery_event(&f) == conflict);
        }
    }
    /* A malformed mask or bad CRC cannot become a recognized event. */
    payload[4] = 0x13;
    f = frame(1, 0, 0x0a, payload, 6);
    assert(!cfs_recovery_healthy(&op, &f));
    assert(!cfs_recovery_event(&f));
    payload[4] = 3;
    f = frame(1, 0, 0x0a, payload, 6);
    f.bytes[f.len - 1] ^= 1;
    assert(!cfs_recovery_healthy(&op, &f));
    assert(!cfs_recovery_event(&f));
    payload[4] = 0;
    payload[3] = 4;
    f = frame(4, 0x18, 0x0a, payload, 6);
    assert(cfs_recovery_event(&f));
    assert(!cfs_recovery_healthy(&op, &f));
    f = frame(5, 0x18, 0x0a, payload, 6);
    assert(!cfs_recovery_event(&f));
    payload[4] = 0x10;
    f = frame(1, 0x18, 0x0a, payload, 6);
    assert(!cfs_recovery_event(&f));
    payload[4] = 0;
    f = frame(1, 0x18, 0x0a, payload, 6);
    f.bytes[f.len - 1] ^= 1;
    assert(!cfs_recovery_event(&f));
    f = frame(1, 2, 0x0a, NULL, 0);
    assert(cfs_recovery_event(&f));
    assert(!cfs_recovery_healthy(&op, &f));
    uint8_t events[] = {0, 1, 2, 3};
    f = frame(1, 0x30, 0x0a, events, 4);
    assert(cfs_recovery_event(&f));
    assert(!cfs_recovery_healthy(&op, &f));
    events[3] = 4;
    f = frame(1, 0x30, 0x0a, events, 4);
    assert(!cfs_recovery_event(&f));
    f = frame(1, 0x30, 0x05, events, 4);
    assert(!cfs_recovery_event(&f));
    assert(!cfs_recovery_event(NULL));
    assert(!cfs_recovery_healthy(NULL, &f));
    assert(!cfs_recovery_healthy(&op, NULL));
}

int main(void)
{
    test_recovery_classifier();
    test_identity_wires();
    test_addressed_wires();
    test_regular_assignment();
    test_global_transition();
    test_loader_allocation_negative();
    test_assignment_negative_controls();
    test_forged_surplus_inventory_rejected();
    puts("CFS wire/assignment tests passed (synthetic protocol cases)");
    return 0;
}
