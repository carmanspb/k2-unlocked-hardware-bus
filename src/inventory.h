// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef K2_INVENTORY_H
#define K2_INVENTORY_H
#include "protocol.h"

enum inv_phase { INV_ADDR, INV_UNASSIGNED, INV_COMPLETE, INV_FAILED };
enum inv_status { INV_UNKNOWN, INV_VERIFIED, INV_LOADER, INV_NOT_OBSERVED };
enum probe_result { PROBE_OK, PROBE_TIMEOUT, PROBE_INVALID, PROBE_CANCELLED };
struct inv_item {
    enum inv_status status;
    struct k2_identity identity;
};
struct inventory {
    enum inv_phase phase;
    uint8_t target, address, rounds;
    struct inv_item addressed[K2_DEVICE_MAX];
    struct k2_identity unassigned[K2_DEVICE_MAX];
    size_t count;
    bool overflow, conflict;
};
void inventory_init(struct inventory *inv, uint8_t target);
bool inventory_next(const struct inventory *inv, struct k2_operation *op);
bool inventory_observe(struct inventory *inv, const struct k2_operation *op,
                       const struct k2_identity *id);
void inventory_finish(struct inventory *inv, const struct k2_operation *op,
                      enum probe_result result);
size_t inventory_verified(const struct inventory *inv);
size_t inventory_observed(const struct inventory *inv);
#endif
