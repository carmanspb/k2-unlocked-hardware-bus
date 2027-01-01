// SPDX-License-Identifier: GPL-3.0-or-later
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
