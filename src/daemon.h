// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 Simon P. <219259732+carmanspb@users.noreply.github.com>
//
// This file may be distributed under the terms of the GNU General Public
// License version 3 or later.
//
// Part of K2 Unlocked Hardware Bus.
// Source: https://github.com/carmanspb/k2-unlocked-hardware-bus

#ifndef K2_DAEMON_H
#define K2_DAEMON_H
#define _GNU_SOURCE
#include <signal.h>
#include <sys/types.h>
#include "inventory.h"
#include "ipc.h"
#include "operation.h"
#include "recovery_policy.h"
#include "logger.h"
#include "cfs_lifecycle.h"
#include "watchdog.h"
#include "journal.h"

enum { MAX_CLIENTS = 4, WORK_SLOTS = 8, CRITICAL_SLOTS = 4, OUT_SLOTS=16 };
enum bus_fault_reason { FAULT_UART_RX=1, FAULT_UART_TX, FAULT_TX_DEADLINE,
    FAULT_UNCLOSED_WIRE, FAULT_CONTROL, FAULT_OWNER_LOST, FAULT_INTERNAL, FAULT_CRITICAL_DEADLINE, FAULT_CFS_MOTION_UNCERTAIN,
    FAULT_CFS_TOPOLOGY_UNCERTAIN, FAULT_UNVERIFIED_TRAILING_EVENT };
enum job_kind { JOB_NONE, JOB_INVENTORY, JOB_STATE, JOB_WORK };
enum wire_state { WIRE_IDLE, WIRE_TX, WIRE_DRAIN, WIRE_RX, WIRE_CLOSING };
struct pending_work {
    bool used;
    uint64_t id, sequence, enqueued_ns, expiry_ns;
    struct k2_work work;
    struct k2_context context;
};
struct outbound {
    uint16_t size;
    bool quiesce_ack;
    uint64_t deadline;
    uint8_t bytes[IPC_MAX];
};
struct client {
    int fd;
    uint64_t generation, last_id, request_id, quiesce_id;
    enum job_kind job;
    bool hello, cancelled, klipper;
    struct k2_context context;
    struct pending_work pending[WORK_SLOTS];
    uint8_t address;
    unsigned out_head,out_count;
    struct outbound out[OUT_SLOTS];
};
/* Reactor-owned, bounded observations. Counts are evidence, not recovery
 * predicates; saturating counters never wrap on a noisy wire. */
enum lease_observation {
    OBS_CRC, OBS_FRAMING, OBS_NOISE, OBS_PARTIAL, OBS_UNMATCHED,
    OBS_DUPLICATE, OBS_LATE, OBS_POST_CLOSE, OBS_REJECTED,
    OBS_CONFLICT, OBS_FOREIGN_EVENT, OBS_COUNT
};
enum lease_detail_reason {
    DETAIL_OWNER=1u, DETAIL_AUTHORITY=2u, DETAIL_SCOPE=4u,
    DETAIL_CLOSURE=8u, DETAIL_IDENTITY=16u, DETAIL_LIFECYCLE_REJECT=32u,
    DETAIL_FOREIGN_RECOVERY_BLOCKED=64u
};
struct lease_diagnostics {
    uint64_t first_rx,last_rx,first_match,first_bad,last_bad;
    uint16_t counts[OBS_COUNT],overflow;
    unsigned reasons;
    bool emitted;
};
struct lease {
    enum wire_state state;
    unsigned owner;
    uint64_t generation, id;
    struct k2_operation op;
    struct k2_frame tx, response;
    size_t written;
    uint64_t deadline, estimated_end, tx_start, rx_start, close_deadline;
    bool malformed, rx_corruption, got_reply, cancelled, generic, lifecycle, tx_verified;
    bool post_reply_unrelated, post_reply_unknown, post_reply_unverified_event;
    bool post_reply_crc_noise;
    bool held_for_unrelated, reply_within_deadline;
    enum journal_dirty journal_scope;
    struct k2_work work;
    struct k2_context admitted_context;
    uint64_t lifecycle_id;
    struct k2_frame collection[K2_DEVICE_MAX];
    unsigned collection_count;
    enum probe_result outcome;
    struct lease_diagnostics diagnostics;
};
enum refusal_reason {
    REFUSAL_QUEUED_SCOPE_OR_FENCE,
    REFUSAL_IDLE_LINE_BUSY,
    REFUSAL_STALE_OR_FENCED_EVENT,
    REFUSAL_CRITICAL_QUEUE_DEADLINE,
    REFUSAL_QUEUE_EXPIRED,
    REFUSAL_INVALID_DESCRIPTOR,
    REFUSAL_IDLE_AUTHORITY_OR_SESSION,
    REFUSAL_FENCED_KEY,
    REFUSAL_SCOPE_OR_AUTHORITY,
    REFUSAL_IDLE_MUTATION_OR_SESSION,
    REFUSAL_IDLE_WIRE_BUSY,
    REFUSAL_EXISTING_JOB,
    REFUSAL_QUEUE_FULL,
    REFUSAL_REASON_COUNT
};
struct bus {
    int ep, listener, uart, timer, device_lock;
    char socket_path[108];
    dev_t socket_device;
    ino_t socket_inode;
    struct watchdog watchdog;
    struct journal journal;
    struct recovery_policy recovery;
    uint32_t motor_xy_driver_ready_ms,cfs_topology_ready_ms;
    uint64_t cfs_deadline;
    struct bus_logger *logger, *trace_logger;
    bool log_requested, trace_requested;
    struct client clients[MAX_CLIENTS];
    uint64_t next_generation, last_activity, quiet_ns;
    uint64_t idle_busy_since;
    uint64_t epoch, session_token, session_owner, session_revision, work_sequence;
    uint64_t session_deadline, waiting_session_deadline;
    struct k2_context session_context;
    uint64_t waiting_session_id, waiting_session_token, waiting_session_generation, waiting_session_revision;
    unsigned waiting_session_owner;
    bool waiting_session_priority;
    bool session_priority, protocol_mode, synthetic_pty, capabilities_bound, fixture_capabilities, strict_temt;
    uint8_t expected_motors, expected_belts, verified_motors, verified_belts;
    int klipper_owner;
    struct lease lease;
    struct inventory inventory;
    struct cfs_lifecycle cfs;
    bool cfs_active, prefer_lifecycle, global_transition_pending;
    uint64_t cfs_request_id, cfs_owner_generation, inventory_generation;
    uint64_t cfs_progress_seq, cfs_progress_generation;
    uint8_t cfs_progress_mask;
    unsigned cfs_owner;
    struct k2_identity cfs_verified[K2_DEVICE_MAX];
    uint8_t cfs_verified_mask, cfs_retained_mask;
    bool inventory_current;
    int inventory_owner;
    uint8_t quarantined_a2, quarantined_state;
    bool quarantined_a1;
    struct wire_key quarantine[QUARANTINE_SLOTS];
    unsigned quarantine_count;
    unsigned next_client;
    struct k2_parser parser;
    uid_t uid;
    bool healthy, trace_enabled, diagnostic_trace;
    enum bus_fault_reason fault_reason;
    uint64_t tx_count, rx_count, invalid_count, unmatched_count;
    uint64_t read_recovered, periodic_recovered, pre_tx_deferred, read_fenced;
    uint64_t event_conflicts, request_refusals;
    uint64_t refusal_by_cause[REFUSAL_REASON_COUNT][2];
    uint64_t finite_chatter_closed, trailing_crc_closed;
    uint64_t max_critical_queue_ns,max_ordinary_queue_ns,max_wire_ns,queue_expiries;
};
uint64_t mono_ns(void);
bool bus_init(struct bus *s, const char *tty, const char *socket_path, uint64_t quiet_ns, bool protocol_mode, uint8_t expected_motors, uint8_t expected_belts, bool synthetic_pty, bool capabilities_bound, bool strict_temt);
int bus_run(struct bus *s,int ready_fd);
void bus_close(struct bus *s);
#endif
