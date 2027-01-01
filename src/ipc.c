// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
//
// This file may be distributed under the terms of the GNU General Public
// License version 3 or later.
//
// Part of K2 Unlocked Hardware Bus.
// Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

#include "ipc.h"
#include <string.h>

bool ipc_decode(const uint8_t *in, size_t size, struct ipc_packet *out)
{
    if (size < IPC_HEADER || size > IPC_MAX || in[0] != 'K' || in[1] != '2'
        || in[2] != IPC_VERSION || in[5] != 0)
        return false;
    uint16_t size_field = (uint16_t)((uint16_t)in[6] | ((uint16_t)in[7] << 8));
    if ((size_t)size_field + IPC_HEADER != size)
        return false;
    out->kind = in[3];
    out->result = in[4];
    out->size = size_field;
    out->id = 0;
    for (unsigned i = 0; i < 8; i++)
        out->id |= (uint64_t)in[8+i] << (i*8);
    memcpy(out->payload, in + IPC_HEADER, out->size);
    return true;
}

size_t ipc_encode(const struct ipc_packet *p, uint8_t out[IPC_MAX])
{
    if (p->size > IPC_MAX - IPC_HEADER)
        return 0;
    out[0] = 'K'; out[1] = '2'; out[2] = IPC_VERSION;
    out[3] = p->kind; out[4] = p->result; out[5] = 0;
    out[6] = (uint8_t)p->size; out[7] = (uint8_t)(p->size >> 8);
    for (unsigned i = 0; i < 8; i++)
        out[8+i] = (uint8_t)(p->id >> (8*i));
    memcpy(out + IPC_HEADER, p->payload, p->size);
    return (size_t)p->size + IPC_HEADER;
}
