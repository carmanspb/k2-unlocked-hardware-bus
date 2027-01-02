// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
//
// This file may be distributed under the terms of the GNU General Public
// License version 3 or later.
//
// Part of K2 Unlocked Hardware Bus.
// Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

#ifndef K2_PROTOCOL_H
#define K2_PROTOCOL_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { K2_FRAME_MAX = 258, K2_DEVICE_MAX = 4, K2_UID_SIZE = 12 };
enum k2_op { K2_A2 = 1, K2_A1, K2_CFS_STATE };
enum k2_parse_result { K2_RX_NONE, K2_RX_FRAME, K2_RX_INVALID, K2_RX_BAD_CRC };
struct k2_frame {
    uint16_t len;
    uint8_t bytes[K2_FRAME_MAX];
};
struct k2_parser {
    struct k2_frame partial;
    uint64_t started;
};
struct k2_identity {
    uint8_t mode, uid[K2_UID_SIZE];
};
struct k2_operation {
    enum k2_op op;
    uint8_t address;
    bool collection;
    uint32_t response_ms;
};
struct k2_adapter {
    const char *family;
    unsigned version;
    bool (*describe)(enum k2_op, uint8_t, struct k2_operation *);
    bool (*request)(const struct k2_operation *, struct k2_frame *);
};
uint8_t k2_crc(const uint8_t *p, size_t n);
bool k2_frame_valid(const struct k2_frame *f);
bool k2_build_frame(uint8_t addr, uint8_t header, uint8_t fn,
                    const uint8_t *p, size_t n, struct k2_frame *out);
enum k2_parse_result k2_feed(struct k2_parser *s, uint8_t ch,
                             uint64_t now, struct k2_frame *out);
enum k2_parse_result k2_pull(struct k2_parser *s, struct k2_frame *out);
bool k2_expire_partial(struct k2_parser *s, uint64_t now, uint64_t max_ns);
bool k2_identity_decode(const struct k2_operation *op, const struct k2_frame *f,
                        struct k2_identity *out);
bool k2_state_decode(const struct k2_operation *op, const struct k2_frame *f);
const struct k2_adapter *k2_adapter_for(enum k2_op op);
#endif
