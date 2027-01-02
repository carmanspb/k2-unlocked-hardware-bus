# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
#
# This file may be distributed under the terms of the GNU General Public
# License version 3 or later.
#
# Part of K2 Unlocked Hardware Bus.
# Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

"""Lab-only native bus IPC client; not a Klipper extras module yet.

Never use this blocking CLI transport in Klippy's reactor.
The production client will expose reactor-integrated completions.
"""
import argparse
import hashlib
import json
import socket
import struct
import time

HEADER = struct.Struct("<2sBBBBHQ")
IPC_VERSION = 4
MAX_PACKET = 2048
HELLO, INVENTORY, CANCEL, PING, QUERY_STATE = range(1, 6)
COMPLETE = 128
OK, BUSY, INVALID, TIMEOUT, AMBIGUOUS, CANCELLED, FAULT, BLOCKED_LOADER, DEFERRED, FENCED, LEASE_CONFLICT, NOT_READY, PERIODIC_CLOSED_SILENCE = range(13)
STATUS = ("unknown", "verified", "loader", "not_observed")


def encode(kind, ident, payload=b""):
    if len(payload) + HEADER.size > MAX_PACKET:
        raise ValueError("IPC message too large")
    return HEADER.pack(b"K2", IPC_VERSION, kind, 0, 0, len(payload), ident) + payload


def decode(packet):
    if not HEADER.size <= len(packet) <= MAX_PACKET:
        raise ValueError("invalid IPC packet size")
    magic, version, kind, result, reserved, length, ident = HEADER.unpack_from(packet)
    if (magic, version, kind, reserved, length) != (
            b"K2", IPC_VERSION, COMPLETE, 0, len(packet) - HEADER.size):
        raise ValueError("invalid IPC message")
    return ident, result, packet[HEADER.size:]


class LabClient:
    def __init__(self, path):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        try:
            self.sock.settimeout(30)
            self.sock.connect(path)
            self.ident = 0
            ident = self.submit(HELLO)
            self.require(ident)
        except BaseException:
            self.sock.close()
            raise

    def close(self):
        self.sock.close()

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()

    def submit(self, kind, payload=b""):
        self.ident += 1
        self.sock.sendall(encode(kind, self.ident, payload))
        return self.ident

    def receive(self):
        packet, _, flags, _ = self.sock.recvmsg(MAX_PACKET)
        if flags & socket.MSG_TRUNC:
            raise ValueError("truncated IPC message")
        return decode(packet)

    def require(self, ident):
        reply_id, result, payload = self.receive()
        if reply_id != ident:
            raise RuntimeError("unexpected out-of-order reply")
        if result != OK:
            raise RuntimeError(f"operation failed: status={result}")
        return payload

    def inventory(self, target):
        before = time.monotonic_ns()
        data = self.require(self.submit(INVENTORY, bytes([target])))
        summary = inventory_summary(data)
        summary["elapsed_ns"] = time.monotonic_ns() - before
        return summary

    def box_state(self, address):
        return self.require(self.submit(QUERY_STATE, bytes([address])))


def inventory_summary(data, *, redact=True):
    if len(data) < 60:
        raise ValueError("invalid inventory report")
    target, rounds, count, flags = data[:4]
    if count > 4 or len(data) != 60 + 13 * count or flags:
        raise ValueError("incomplete or invalid inventory report")

    def uid_id(raw):
        return hashlib.sha256(raw).hexdigest() if redact else raw.hex()

    addressed = []
    cursor = 4
    for addr in range(1, 5):
        status, mode = data[cursor:cursor+2]
        if status >= len(STATUS):
            raise ValueError("unknown slot status")
        entry = {"address": addr, "status": STATUS[status]}
        if status in (1, 2):
            entry["uid_digest"] = uid_id(data[cursor+2:cursor+14])
            entry["mode"] = mode
        addressed.append(entry)
        cursor += 14
    unassigned = []
    for _ in range(count):
        unassigned.append({"mode": data[cursor],
                           "uid_digest": uid_id(data[cursor+1:cursor+13])})
        cursor += 13
    return {"target": target, "rounds": rounds, "addressed": addressed,
            "unassigned": unassigned, "verified_ready": False}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("socket")
    parser.add_argument("--target", type=int, default=1, choices=range(1, 5))
    args = parser.parse_args()
    with LabClient(args.socket) as client:
        print(json.dumps(client.inventory(args.target), sort_keys=True))


if __name__ == "__main__":
    main()
