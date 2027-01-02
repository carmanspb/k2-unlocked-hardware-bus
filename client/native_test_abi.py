# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
#
# This file may be distributed under the terms of the GNU General Public
# License version 3 or later.
#
# Part of K2 Unlocked Hardware Bus.
# Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

"""Independent test-only ABI codec for native daemon request fixtures."""
import struct

from .k2_hardware_bus import (
    HEADER, IPC_VERSION, MAX_PACKET, HELLO, INVENTORY, CANCEL, PING,
    QUERY_STATE, COMPLETE, OK, BUSY, INVALID, TIMEOUT, AMBIGUOUS,
    CANCELLED, FAULT, BLOCKED_LOADER, DEFERRED, FENCED, LEASE_CONFLICT, NOT_READY, PERIODIC_CLOSED_SILENCE,
)

HELLO_SNAPSHOT = struct.Struct("<QQQBBBB")
CONTEXT = struct.Struct("<QQIQQQQQ")
TRANSACTION = struct.Struct("<QQIBBBB12sB")
REQUEST, SESSION_BEGIN, SESSION_END, SET_CONTEXT = range(6, 10)
CFS_PROGRESS, FAULT_EVENT = 129, 130
FAULT_EVENT_DATA = struct.Struct("<QQQQB")


def _encode(kind, ident, payload=b""):
    if ident <= 0 or len(payload) > MAX_PACKET - HEADER.size:
        raise ValueError("invalid IPC packet")
    return HEADER.pack(b"K2", IPC_VERSION, kind, 0, 0, len(payload), ident) + payload


def _decode(packet):
    if not HEADER.size <= len(packet) <= MAX_PACKET:
        raise ValueError("invalid IPC packet size")
    magic, version, kind, status, reserved, length, ident = HEADER.unpack_from(packet)
    if (magic != b"K2" or version != IPC_VERSION or
            kind not in (COMPLETE, CFS_PROGRESS, FAULT_EVENT) or reserved or
            status not in range(13) or not ident or length != len(packet) - HEADER.size):
        raise ValueError("invalid completion")
    payload = packet[HEADER.size:]
    if kind == FAULT_EVENT:
        if status != FAULT or len(payload) != FAULT_EVENT_DATA.size:
            raise ValueError("invalid fault event")
    elif (status != OK and payload) or (kind == CFS_PROGRESS and status != OK):
        raise ValueError("invalid failure or progress payload")
    return kind, ident, status, payload


def build_485_body(address, function, payload=b"", header_byte=0):
    payload = bytes(payload)
    return bytes([address, len(payload) + 3, header_byte, function]) + payload


def build_485_frame(address, function, payload=b"", header_byte=0):
    body = build_485_body(address, function, payload, header_byte)
    crc = 0
    for byte in body[1:]:
        crc ^= byte
        for _ in range(8):
            crc = ((crc << 1) ^ (7 if crc & 128 else 0)) & 255
    return b"\xf7" + body + bytes([crc])
