// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
//
// This file may be distributed under the terms of the GNU General Public
// License version 3 or later.
//
// Part of K2 Unlocked Hardware Bus.
// Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

#ifndef K2_BUS_INTERNAL_H
#define K2_BUS_INTERNAL_H
#include "daemon.h"
#include <sys/epoll.h>

#define NS_MS UINT64_C(1000000)
#define PARTIAL_NS (100 * NS_MS)  /* pinned frame_timeout default at 230400 */
#define BUS_IDLE_FAULT_NS (50 * NS_MS) /* pinned BUS_IDLE_TIMEOUT */
#define TX_DRAIN_NS (50 * NS_MS)
#define TX_CHECK_NS (NS_MS / 2)
#define TX_TIMEOUT_NS (1000 * NS_MS)
// Largest current protected force-RFID lease (4 x 190s), plus the
// existing 1s control budget. Emulation queue ceiling, not physical safety
// deadline; timing qualification must establish per-class tighter bounds.
#define LAB_QUEUE_LIMIT_NS (UINT64_C(761000)*NS_MS)
// Pinned MOTOR_CONTROL protection poll cadence: 60s. This is a
// conservative emulator liveness ceiling, not qualified physical latency.
#define LAB_CRITICAL_LIMIT_NS (UINT64_C(60000)*NS_MS)
enum { EVENT_CLIENT = 1, EVENT_LISTENER = 100, EVENT_UART, EVENT_TIMER, EVENT_WATCHDOG };

uint64_t client_key(unsigned i,uint64_t generation);
void trace(const char *,const struct bus *);
void trace_diagnostic_bytes(const struct bus *,const char *,size_t);
static inline void observe_lease(struct lease *l,enum lease_observation observation)
{
    if(l->state==WIRE_IDLE) return;
    uint16_t *count=&l->diagnostics.counts[observation];
    if(*count==UINT16_MAX) l->diagnostics.overflow|=(uint16_t)(1u<<observation);
    else ++*count;
}
void trace_lease_detail(struct bus *,bool terminal);
void trace_event_conflict(const struct bus *,const struct client *,const struct pending_work *,uint64_t);
bool trace_recovery_selected(const struct bus *);
void trace_completion(const struct bus *,uint64_t,enum ipc_status);
void trace_readiness(const struct bus *,uint64_t,uint64_t,uint64_t,const char *,unsigned,enum ipc_status);
void trace_refusal(struct bus *,unsigned,uint64_t,const struct k2_work *,enum ipc_status,enum refusal_reason,uint64_t);
void trace_request(const char *,const struct bus *,uint64_t,const struct k2_work *,
                   unsigned,uint64_t);
bool uart_closed(const struct bus *s);
void bus_fault(struct bus *,enum bus_fault_reason);
void send_fault_event(struct bus *);
bool watch(struct bus *,int fd,uint32_t events,uint64_t key,int op);
void set_timer(struct bus *,uint64_t when);
bool owner_live(const struct bus *);
void drop_client(struct bus *,unsigned);
void accept_client(struct bus *);
void client_packet(struct bus *,unsigned);
void reply(struct bus *,unsigned,const struct ipc_packet *);
void flush_output(struct bus *,unsigned);
uint64_t expire_output(struct bus *,uint64_t);
void simple(struct bus *,unsigned,uint64_t,enum ipc_status);
void inventory_packet(struct bus *,unsigned,enum ipc_status);
void quarantine(struct bus *,const struct k2_work *);
void quarantine_key(struct bus *,struct wire_key);
bool blocked_key(const struct bus *,struct wire_key);
enum ipc_status work_fence_status(const struct bus *,const struct k2_work *);
bool work_allowed(const struct bus *,const struct client *,const struct k2_work *);
bool any_pending(const struct bus *);
bool admit_waiting_session(struct bus *);
bool admit_idle_work(struct bus *,unsigned,uint64_t,const struct k2_work *);
struct cfs_lifecycle_context cfs_context(const struct bus *);
void lifecycle_reply(struct bus *);
void lifecycle_progress(struct bus *);
void tx_progress(struct bus *,uint64_t);
void read_uart(struct bus *,uint64_t);
void tick(struct bus *,uint64_t);
#endif
