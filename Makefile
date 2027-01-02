# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
#
# This file may be distributed under the terms of the GNU General Public
# License version 3 or later.
#
# Part of K2 Unlocked Hardware Bus.
# Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

CC ?= cc
PYTHON ?= python3
CFLAGS ?= -O2 -g
WARN = -std=c11 -Wall -Wextra -Werror -Wpedantic -Wconversion -Wshadow
SRC = src/main.c src/daemon.c src/watchdog.c src/journal.c src/control.c src/scheduler.c src/inventory.c src/protocol.c src/ipc.c src/safety.c src/operation.c src/recovery_policy.c src/logger.c src/motor.c src/cfs_ops.c src/cfs_lifecycle.c
HEADERS = $(wildcard src/*.h)
BUILD ?= build
BUILD_ID ?= local-unversioned
BUILD_DEFINE = -DK2_BUS_BUILD_ID='"$(BUILD_ID)"'
export K2_BUS_POLICY ?= $(abspath $(BUILD)/recovery-v1.conf)
export K2_BUS_READINESS_POLICY ?= $(abspath $(BUILD)/readiness-v1.conf)
export K2_BUS_TRACE ?= 1

.PHONY: all check check-faults sanitize arm clean
all: $(BUILD)/k2-hardware-bus

$(BUILD):
	mkdir -p $@
$(BUILD)/recovery-v1.conf: config/recovery-v1.conf | $(BUILD)
	install -m 0644 $< $@
$(BUILD)/readiness-v1.conf: config/readiness-v1.conf | $(BUILD)
	install -m 0644 $< $@
$(BUILD)/k2-hardware-bus: $(SRC) $(HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) $(WARN) $(BUILD_DEFINE) -pthread $(SRC) -o $@
$(BUILD)/test-protocol: tests/test_protocol.c src/protocol.c src/inventory.c src/ipc.c src/safety.c $(HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) $(WARN) -Isrc tests/test_protocol.c src/protocol.c src/inventory.c src/ipc.c src/safety.c -o $@
$(BUILD)/test-cfs-ops: tests/test_cfs_ops.c src/cfs_ops.c src/protocol.c src/inventory.c $(HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) $(WARN) -Isrc tests/test_cfs_ops.c src/cfs_ops.c src/protocol.c src/inventory.c -o $@
$(BUILD)/test-cfs-lifecycle: tests/test_cfs_lifecycle.c src/cfs_lifecycle.c src/cfs_ops.c src/protocol.c src/inventory.c $(HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) $(WARN) -Isrc tests/test_cfs_lifecycle.c src/cfs_lifecycle.c src/cfs_ops.c src/protocol.c src/inventory.c -o $@
$(BUILD)/test-motor: tests/test_motor.c src/motor.c src/protocol.c $(HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) $(WARN) -Isrc tests/test_motor.c src/motor.c src/protocol.c -o $@
$(BUILD)/test-watchdog: tests/test-watchdog.c src/watchdog.c $(HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) $(WARN) -pthread -Isrc tests/test-watchdog.c src/watchdog.c -o $@
$(BUILD)/test-scheduler-deadline: tests/test_scheduler_deadline.c $(filter-out src/main.c,$(SRC)) $(HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) $(WARN) $(BUILD_DEFINE) -pthread -Isrc tests/test_scheduler_deadline.c $(filter-out src/main.c,$(SRC)) -o $@
$(BUILD)/test-logger: tests/test_logger.c src/logger.c src/logger.h | $(BUILD)
	$(CC) $(CFLAGS) $(WARN) -pthread -Isrc tests/test_logger.c src/logger.c -o $@
check: all $(BUILD)/recovery-v1.conf $(BUILD)/readiness-v1.conf $(BUILD)/test-logger $(BUILD)/test-scheduler-deadline $(BUILD)/test-watchdog $(BUILD)/test-protocol $(BUILD)/test-cfs-ops $(BUILD)/test-cfs-lifecycle $(BUILD)/test-motor
	$(BUILD)/test-logger
	$(BUILD)/test-scheduler-deadline
	$(BUILD)/test-watchdog
	$(BUILD)/test-protocol
	$(BUILD)/test-cfs-ops
	$(BUILD)/test-cfs-lifecycle
	$(BUILD)/test-motor
	K2_BUS_BIN=$(abspath $(BUILD)/k2-hardware-bus) $(PYTHON) -m unittest discover -s tests -p test_lab_daemon.py -v
	K2_BUS_BIN=$(abspath $(BUILD)/k2-hardware-bus) $(PYTHON) -m unittest discover -s tests -p test_journal_restart.py -v
$(BUILD)/uart-fault-shim.so: tests/uart_fault_shim.c | $(BUILD)
	$(CC) -shared -fPIC -O2 $(WARN) tests/uart_fault_shim.c -ldl -o $@
check-faults: all $(BUILD)/recovery-v1.conf $(BUILD)/readiness-v1.conf $(BUILD)/uart-fault-shim.so
	K2_BUS_BIN=$(abspath $(BUILD)/k2-hardware-bus) K2_UART_FAULT_SHIM=$(abspath $(BUILD)/uart-fault-shim.so) $(PYTHON) tests/test_uart_fault_injection.py
	K2_BUS_BIN=$(abspath $(BUILD)/k2-hardware-bus) K2_UART_FAULT_SHIM=$(abspath $(BUILD)/uart-fault-shim.so) $(PYTHON) -m unittest discover -s tests -p test_service_startup.py -v
sanitize: $(BUILD)/recovery-v1.conf $(BUILD)/readiness-v1.conf
	$(MAKE) BUILD=build/sanitize CFLAGS='-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-pie -no-pie' check
arm:
	$(MAKE) BUILD=build/arm CC=arm-linux-gnueabihf-gcc CFLAGS='-Os -g -static -ffile-prefix-map=$(CURDIR)=.' all
clean:
	rm -rf build
