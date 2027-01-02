// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
//
// This file may be distributed under the terms of the GNU General Public
// License version 3 or later.
//
// Part of K2 Unlocked Hardware Bus.
// Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

#ifndef K2_IPC_H
#define K2_IPC_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "protocol.h"

enum { IPC_VERSION = 4, IPC_HEADER = 16, IPC_MAX = 2048 };
enum ipc_msg { IPC_HELLO = 1, IPC_INVENTORY, IPC_CANCEL, IPC_PING,
               IPC_QUERY_STATE, IPC_REQUEST, IPC_SESSION_BEGIN, IPC_SESSION_END, IPC_CONTEXT, IPC_HEALTH, IPC_CFS_INIT, IPC_QUIESCE, IPC_CFS_RECLAIM,
               IPC_COMPLETE = 128, IPC_CFS_PROGRESS = 129, IPC_FAULT_EVENT = 130 };
enum ipc_status { IPC_OK, IPC_BUSY, IPC_INVALID, IPC_TIMEOUT,
                  IPC_AMBIGUOUS, IPC_CANCELLED, IPC_FAULT, IPC_BLOCKED_LOADER, IPC_DEFERRED, IPC_READ_FENCED, IPC_LEASE_CONFLICT, IPC_NOT_READY, IPC_PERIODIC_CLOSED_SILENCE };
struct ipc_packet {
    uint8_t kind;
    uint8_t result;
    uint64_t id;
    uint16_t size;
    uint8_t payload[IPC_MAX - IPC_HEADER];
};
bool ipc_decode(const uint8_t *in, size_t size, struct ipc_packet *out);
size_t ipc_encode(const struct ipc_packet *p, uint8_t out[IPC_MAX]);
#endif
