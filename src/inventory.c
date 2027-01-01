// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
//
// This file may be distributed under the terms of the GNU General Public
// License version 3 or later.
//
// Part of K2 Unlocked Hardware Bus.
// Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

#include "inventory.h"
#include <string.h>

enum { DISCOVERY_ROUNDS = 3 };

void inventory_init(struct inventory *inv, uint8_t target)
{
    *inv = (struct inventory){ .target = target, .address = 1,
                               .phase = INV_ADDR };
    if (target < 1 || target > K2_DEVICE_MAX)
        inv->phase = INV_FAILED;
}

size_t inventory_verified(const struct inventory *inv)
{
    size_t n = 0;
    for (size_t i = 0; i < K2_DEVICE_MAX; i++)
        n += inv->addressed[i].status == INV_VERIFIED;
    return n;
}

size_t inventory_observed(const struct inventory *inv)
{
    size_t n=inv->count;
    for(size_t i=0;i<K2_DEVICE_MAX;++i)
        n+=inv->addressed[i].status==INV_VERIFIED ||
           inv->addressed[i].status==INV_LOADER;
    return n;
}

bool inventory_next(const struct inventory *inv, struct k2_operation *op)
{
    enum k2_op kind = inv->phase == INV_ADDR ? K2_A2 : K2_A1;
    if (inv->phase != INV_ADDR && inv->phase != INV_UNASSIGNED)
        return false;
    const struct k2_adapter *a = k2_adapter_for(kind);
    return a && a->describe(kind, kind == K2_A2 ? inv->address : 0xfe, op);
}

static bool uid_eq(const struct k2_identity *x, const struct k2_identity *y)
{
    return memcmp(x->uid, y->uid, K2_UID_SIZE) == 0;
}

bool inventory_observe(struct inventory *inv, const struct k2_operation *op,
                       const struct k2_identity *id)
{
    if (!inv || !op || !id || id->mode>1) return false;
    bool nonzero=false;
    for(size_t i=0;i<K2_UID_SIZE;++i) nonzero |= id->uid[i]!=0;
    if(!nonzero) {inv->conflict=true;return false;}
    for (size_t i = 0; i < K2_DEVICE_MAX; i++) {
        const struct inv_item *e = &inv->addressed[i];
        if ((e->status == INV_VERIFIED || e->status == INV_LOADER)
            && uid_eq(&e->identity, id)) {
            inv->conflict = true;
            return false;
        }
    }
    if (op->op == K2_A2 && inv->phase==INV_ADDR &&
        op->address>=1 && op->address<=K2_DEVICE_MAX &&
        op->address == inv->address) {
        inv->addressed[op->address-1] = (struct inv_item){
            .identity = *id, .status = id->mode ? INV_LOADER : INV_VERIFIED };
        if(inventory_observed(inv)>inv->target) inv->overflow=true;
        return !inv->overflow;
    }
    if (op->op != K2_A1 || inv->phase!=INV_UNASSIGNED) return false;
    for (size_t i = 0; i < inv->count; i++) {
        if (uid_eq(&inv->unassigned[i], id)) {
            if (inv->unassigned[i].mode != id->mode) inv->conflict = true;
            return !inv->conflict;
        }
    }
    if (inv->count == K2_DEVICE_MAX) {
        inv->overflow = true;
        return false;
    }
    inv->unassigned[inv->count++] = *id;
    if (inventory_observed(inv) > inv->target) inv->overflow = true;
    return !inv->overflow;
}

void inventory_finish(struct inventory *inv, const struct k2_operation *op,
                      enum probe_result result)
{
    if (inv->overflow || inv->conflict ||
        result == PROBE_INVALID || result == PROBE_CANCELLED) {
        inv->phase = INV_FAILED;
        return;
    }
    if (op->op == K2_A2) {
        if (result == PROBE_TIMEOUT)
            inv->addressed[op->address-1].status = INV_NOT_OBSERVED;
        // Only already-verified application identities can satisfy the
        // configured cap early. Any addressed loader means a possible global
        // transition; account for all addressed slots and complete an A1
        // collection before planning topology mutation.
        if (inventory_verified(inv) >= inv->target &&
            inventory_observed(inv)==inventory_verified(inv)) {
            inv->phase = INV_COMPLETE;
        } else if (++inv->address > K2_DEVICE_MAX) {
            inv->phase = INV_UNASSIGNED;
        }
        return;
    }
    if (++inv->rounds >= DISCOVERY_ROUNDS ||
        inventory_observed(inv) >= inv->target)
        inv->phase = INV_COMPLETE;
}
