// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
//
// This file may be distributed under the terms of the GNU General Public
// License version 3 or later.
//
// Part of K2 Unlocked Hardware Bus.
// Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

#ifndef K2_WATCHDOG_H
#define K2_WATCHDOG_H
#include <stdbool.h>
#include <pthread.h>
struct watchdog {
    int ping, ack, stop;
    pthread_t worker;
    bool started;
};
bool watchdog_init(struct watchdog *);
void watchdog_ack(struct watchdog *);
void watchdog_close(struct watchdog *);
#endif
