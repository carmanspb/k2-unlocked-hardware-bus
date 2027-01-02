#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
#
# This file may be distributed under the terms of the GNU General Public
# License version 3 or later.
#
# Part of K2 Unlocked Hardware Bus.
# Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

# Native release payload only. Platform Services owns deployed policy,
# service definition and log location. Klipper declares configured bus capabilities.
set -eu
: "${SOURCE_DATE_EPOCH:?Set the reviewed source timestamp}"
: "${K2_BUS_BUILD_ID:?Set the reviewed source identity}"
output="${1:-release-assets/k2-unlocked-hardware-bus.tar.gz}"
make -B arm BUILD_ID="$K2_BUS_BUILD_ID"
binary=build/arm/k2-hardware-bus
readelf -h "$binary" | grep -q 'Machine:.*ARM'
! readelf -l "$binary" | grep -q INTERP
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT HUP INT TERM
install -m 0755 "$binary" "$work/k2-hardware-bus"
install -m 0644 LICENSE "$work/LICENSE"
mkdir -p "$(dirname "$output")"
tar --sort=name --mtime="@$SOURCE_DATE_EPOCH" --owner=0 --group=0 --numeric-owner \
    -C "$work" -cf - . | gzip -n > "$output"
