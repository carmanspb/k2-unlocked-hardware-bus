// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
//
// This file may be distributed under the terms of the GNU General Public
// License version 3 or later.
//
// Part of K2 Unlocked Hardware Bus.
// Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

#include "protocol.h"
#include <string.h>

uint8_t k2_crc(const uint8_t *p, size_t n)
{
    uint8_t crc = 0;
    while (n--) {
        crc ^= *p++;
        for (unsigned b = 0; b < 8; b++)
            crc = (uint8_t)((crc << 1) ^ ((crc & 0x80) ? 7 : 0));
    }
    return crc;
}

bool k2_frame_valid(const struct k2_frame *f)
{
    return f->len >= 6 && f->len <= K2_FRAME_MAX &&
           f->bytes[0] == 0xf7 && f->bytes[2] >= 3 &&
           f->len == (uint16_t)(f->bytes[2] + 3) &&
           f->bytes[f->len - 1] == k2_crc(f->bytes + 2, f->len - 3);
}

bool k2_build_frame(uint8_t addr, uint8_t header, uint8_t fn,
                    const uint8_t *p, size_t n, struct k2_frame *out)
{
    if (n > K2_FRAME_MAX - 6 || (n && !p))
        return false;
    out->len = (uint16_t)(n + 6);
    out->bytes[0] = 0xf7;
    out->bytes[1] = addr;
    out->bytes[2] = (uint8_t)(n + 3);
    out->bytes[3] = header;
    out->bytes[4] = fn;
    if (n)
        memcpy(out->bytes + 5, p, n);
    out->bytes[out->len - 1] = k2_crc(out->bytes + 2, n + 3);
    return true;
}

static void consume(struct k2_parser *s, uint16_t n)
{
    s->partial.len -= n;
    memmove(s->partial.bytes, s->partial.bytes + n, s->partial.len);
}

static void resync(struct k2_parser *s)
{
    uint16_t i = 1;
    while (i < s->partial.len && s->partial.bytes[i] != 0xf7)
        i++;
    consume(s, i);
}

enum k2_parse_result k2_pull(struct k2_parser *s, struct k2_frame *out)
{
    struct k2_frame *f = &s->partial;
    if (!f->len)
        return K2_RX_NONE;
    if (f->bytes[0] != 0xf7 || (f->len >= 3 && f->bytes[2] < 3)) {
        resync(s);
        return K2_RX_INVALID;
    }
    if (f->len < 3 || f->len < f->bytes[2] + 3)
        return K2_RX_NONE;
    uint16_t n = f->bytes[2] + 3;
    out->len = n;
    memcpy(out->bytes, f->bytes, n);
    if (!k2_frame_valid(out)) {
        resync(s);
        return K2_RX_BAD_CRC;
    }
    consume(s, n);
    return K2_RX_FRAME;
}

enum k2_parse_result k2_feed(struct k2_parser *s, uint8_t ch,
                             uint64_t now, struct k2_frame *out)
{
    struct k2_frame *f = &s->partial;
    if (!f->len && ch != 0xf7)
        return K2_RX_NONE;
    if (!f->len)
        s->started = now;
    if (f->len == K2_FRAME_MAX) {
        resync(s);
        f->bytes[f->len++] = ch;
        return K2_RX_INVALID;
    }
    f->bytes[f->len++] = ch;
    return k2_pull(s, out);
}

bool k2_expire_partial(struct k2_parser *s, uint64_t now, uint64_t max_ns)
{
    if (!s->partial.len || now - s->started < max_ns)
        return false;
    // Expire only the invalid candidate, not a valid concatenated frame.
    // The caller drains and rechecks any buffered suffix.
    resync(s);
    return true;
}

static bool cfs_describe(enum k2_op op, uint8_t a, struct k2_operation *out)
{
    *out = (struct k2_operation){ .op = op, .address = a };
    switch (op) {
    case K2_A2: out->response_ms = 500; break;
    case K2_A1:
        if (a != 0xfe) return false;
        out->collection = true;
        out->response_ms = 2000;
        return true;
    case K2_CFS_STATE: out->response_ms = 100; break;
    default: return false;
    }
    return a >= 1 && a <= K2_DEVICE_MAX;
}

static bool cfs_request(const struct k2_operation *op, struct k2_frame *out)
{
    static const uint8_t discovery[] = {0xfe, 0xfe};
    switch (op->op) {
    case K2_A2: return k2_build_frame(op->address, 0, 0xa2, NULL, 0, out);
    case K2_A1: return k2_build_frame(0xfe, 0, 0xa1, discovery, 2, out);
    case K2_CFS_STATE:
        return k2_build_frame(op->address, 0xff, 0x0a, NULL, 0, out);
    }
    return false;
}

bool k2_identity_decode(const struct k2_operation *op, const struct k2_frame *f,
                        struct k2_identity *out)
{
    uint8_t fn = op->op == K2_A2 ? 0xa2 : 0xa1;
    if (!k2_frame_valid(f) || f->len != 20 || f->bytes[1] != op->address ||
        f->bytes[3] != 0 || f->bytes[4] != fn ||
        f->bytes[5] != 1 || f->bytes[6] > 1)
        return false;
    out->mode = f->bytes[6];
    memcpy(out->uid, f->bytes + 7, K2_UID_SIZE);
    uint8_t bits = 0;
    for (size_t i = 0; i < K2_UID_SIZE; i++) bits |= out->uid[i];
    return bits != 0;
}

bool k2_state_decode(const struct k2_operation *op, const struct k2_frame *f)
{
    if (!k2_frame_valid(f) || f->bytes[1] != op->address ||
        f->bytes[4] != 0x0a)
        return false;
    uint8_t status = f->bytes[3];
    if (status == 1 || status == 2)
        return f->len == 6;
    if (status == 0x30 && f->len == 10) {
        for (size_t i = 5; i < 9; i++)
            if (f->bytes[i] > 3) return false;
        return true;
    }
    if (f->len != 12 || f->bytes[8] > 5 ||
        (f->bytes[9] & 0xf0) || (f->bytes[10] & 0xf0))
        return false;
    if (f->bytes[8] == 2) return status == 0 || status == 0x50;
    return f->bytes[8] == 4 || status == 0;
}

const struct k2_adapter *k2_adapter_for(enum k2_op op)
{
    static const struct k2_adapter cfs = {
        .family = "cfs-v1", .version = 1,
        .describe = cfs_describe, .request = cfs_request,
    };
    switch (op) {
    case K2_A1: case K2_A2: case K2_CFS_STATE: return &cfs;
    default: return NULL;
    }
}
