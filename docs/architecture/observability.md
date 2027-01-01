# Observability

This guide explains which observations help a developer distinguish a blocked request, slow operation, wire fault, stale device state, or logging degradation without collecting private device data.

## Status and failure ownership

Request completion and daemon health are separate interfaces. A request result can report an unverified observation without declaring a global transport fault. A daemon fault identifies lost transport or authority; Klipper determines the application protection response. See [Failure and error handling](failure-handling.md) for error taxonomy and first-fault semantics.

## Persisted summary event format

The configured persistent sink stores newline-delimited text records beginning with `k2-bus`. Each record has named fields, not an arbitrary payload dump. `log_event()` in `src/daemon.c` defines their format.

| Fields | Representation and meaning |
| --- | --- |
| `event` | Event name. |
| `mono_ns`, `deadline_ns` | Unsigned integer monotonic nanoseconds; event time and applicable original lease deadline. A pre-TX request record uses zero for the deadline. An idle fault uses zero for job, operation, address, function, lifecycle, and deadline; it does not identify an admitted request. |
| `epoch`, `job` | Unsigned integer daemon epoch and operation/request identifier; idle fault uses job zero. |
| `op`, `address`, `fn` | Numeric operation classification and addressed operation fields, not a raw frame or device identity. Interpret together with event type and build. |
| `lifecycle`, `outcome`, `reason` | Numeric lifecycle flag, outcome and first fault classification. Lease outcome and direct request-status records use different enumerations. |
| `tx`, `rx`, `invalid`, `unmatched` | Unsigned cumulative traffic and parser/matching counters from the daemon instance. |
| `critical_age_ns`, `ordinary_age_ns` | Maximum observed queue durations by class in nanoseconds, not the current request's age. |
| `count` | Event-specific cumulative occurrence count; zero for ordinary summary records. |
| `build`, `abi`, `policy_version` | Build identifier text and numeric local IPC and recovery schema versions. |
| `policy_fnv64`, `policy_mask` | Fixed-width hexadecimal policy fingerprint and class-flag mask; identify the loaded configuration without dumping it. |
| `log_drops`, `rotation_conflicts` | Cumulative persistent-sink drop and rotation conflict counters. |

Default summary records include `transport_ready`, `lease_problem`, `transport_fault`, and `stopped`. Repeated `pre_tx_deferred`, `read_fenced`, `read_recovered_in_owned_lease`, `read_recovered_complete_trailing_crc`, and `read_chatter_closed_before_original_deadline` are sampled at occurrence counts 1, 2, 4, 8, and successive powers of two. Full counters remain available through HEALTH.

The explicitly enabled laboratory diagnostic trace adds events such as `lease_admit`, `tx_end_queued`, `tx_closed`, `wire_closing`, `lease_close`, and lifecycle completion details. These are not guaranteed in default persistent summaries. Neither stream includes arbitrary raw frame payloads or physical device identities.

Correlate a record using daemon epoch, job, event type, operation scope, and monotonic time, then compare the build and policy identity. For pre-TX `pre_tx_deferred` and `read_fenced` records, `trace_request()` supplies the proposed job/address/fn. The deadline, operation, and lifecycle fields are zero, not inherited from a previous lease. The IPC fault itself additionally carries client generation and session scope. The ordinary summary record does not carry every request’s generation, session token, complete context revisions, exact per-request queue duration, or every frame. For an admitted failed or uncertain lease, use the following dedicated detail record when retained.

## Admitted-lease failure detail

The development diagnostic implementation adds `event=lease_detail`, a bounded best-effort record for a failed, cancelled, or uncertain admitted lease. The reactor keeps a fixed set of counters and timestamps in `struct lease_diagnostics`. `observe_lease()` in `src/internal.h` updates them; `trace_lease_detail()` in `src/daemon.c` emits no more than one record for the lease at its problem/terminal boundary. These observations do not change admission, response matching, or recovery predicates.

| Fields | Representation and meaning |
| --- | --- |
| `epoch`, `gen`, `job`, `task`, `start_ns` | Unsigned daemon epoch, owner generation, request and lifecycle task IDs, and monotonic lease start in nanoseconds. Correlate with the summary epoch/job and start time; task identifies a lifecycle sub-operation when applicable. |
| `address`, `fn`, `state`, `outcome`, `fault`, `cancelled` | Numeric addressed operation, wire state, operation result, first daemon fault, and cancellation flag. They describe the lease at emission, not a raw frame or payload. |
| `detail` | Hexadecimal mask of additional diagnostic reason flags. |
| `tx_bytes`, `tx_verified`, `partial_bytes`, `reply_status` | Bytes queued to the transmitter, verified TX-closure flag, remaining parser partial-byte count, and available correlated reply status (−1 when unavailable). Queued bytes are not proof of physical transmission. |
| `first_rx_us`, `last_rx_us`, `tx_closed_us`, `first_match_us` | Signed microseconds relative to lease start; −1 means no recorded observation. RX and match observations use reactor-read batch or partial-expiration dispatch time, not exact wire-frame arrival ordering. TX-close time refers to the recorded transition into the response window; use the separate verified flag. |
| `crc`, `framing`, `noise`, `partial_expired`, `unmatched`, `duplicate`, `late`, `post_close`, `rejected`, `conflict`, `foreign_event` | Unsigned 16-bit per-lease observation counters. Categories can overlap; they are evidence, not mutually exclusive failure reasons. |
| `overflow` | Hexadecimal saturation bit mask. Bits 0 through 10 correspond to the counters in the table's listed order; each counter saturates at 65,535 rather than wrapping. |

The detail mask is defined in `src/daemon.h`:

| Flag value | Additional observed reason |
| --- | --- |
| 1 | Owner lost or request cancelled. |
| 2 | Current authority changed or was rejected. |
| 4 | Required recovery/context scope no longer valid. |
| 8 | Required closure evidence invalid or incomplete. |
| 16 | Identity evidence failed or changed. |
| 32 | Lifecycle completion rejected. |
| 64 | A foreign event blocked qualified recovery. |

Inspect the parser and adapter observations in `parsed()`, `handle_work_frame()`, and `handle_frame()`; completion flags and final outcome come from `close_lease()`. Daemon shutdown emits a pending lease detail through `bus_run()` when possible. An idle fault does not invent a lease detail.

The detail record follows the same bounded nonblocking writer as ordinary summaries, so it can be dropped under pressure. Terminal fault/stopped summary records have a separate bounded reserve; they do not guarantee retention of the associated detail.

## Sufficiency for diagnosis

The summary and retained lease detail provide actionable fault categorization: identify affected work, distinguish parser corruption, late or duplicate responses, conflicting events, authorization/identity failures, and unclosed transport. They record whether TX closure was verified and the relevant observation timing, without capturing a raw waveform or arbitrary payload.

It is not a complete incident replay. The ordinary cumulative counters and collapsed `PROBE_INVALID` outcome alone cannot distinguish CRC corruption from a late or duplicate reply or stale scope. The bounded lease detail adds these categories when emitted, but overlapping counters and reactor batch timestamps cannot establish exact event order or causality. For example, during a storm, increasing invalid or unmatched counters plus an unclosed-wire reason can establish the observed closure failure, but cannot establish the electrical source, exact sequence of every frame, whether an unexpected device reset caused the traffic, or when a moving mechanism stopped. Missing sampled, dropped, or saturated events do not prove absence. The diagnostic change is development instrumentation; it does not establish additional physical qualification or modify the underlying protection decision. Use a scoped diagnostic test and independent physical evidence if those distinctions matter; see [Bus-storm diagnosis](failure-handling.md#diagnosis-a-bus-storm).

## Health and measurements

The daemon health response reports bounded counters from `struct bus`, rather than exposing raw device content. `health_reply()` in `src/control.c` exposes versioned unsigned integer fields; version 3 includes logging requested/active/degraded flags, aggregate drops, and rotation conflicts. It also reports current ordinary/critical queue depth, client count, and whether a session and lease are active. Use the categories to localize a failure:

| Measurement | What it helps distinguish |
| --- | --- |
| TX and RX counts | Whether wire traffic occurred. |
| Invalid and unmatched observations | Malformed integrity checks versus traffic not attributable to the active operation. |
| Recovered reads / periodic observations | Applicable valid observation recovered in original lease rather than extra TX. |
| Pre-TX deferred and read-fenced counts | Work refused before transmission, distinct from a wire timeout. |
| Finite chatter and trailing CRC closure counters | Bounded policy-qualified closure cases; these are not blanket fault suppressions. |
| Critical and ordinary maximum queue duration | Admission pressure within each work class. |
| Maximum wire duration and queue expiries | Wire retention and deadline pressure. |
| Logger status, drops, rotation conflicts | Delivery and storage degradation, separate from transport readiness. |

When investigating latency, distinguish queue delay, transmission, response collection, and closure rather than adding them into one unexplained startup delay. Compare matched operation types and scope; a lower queue duration alone is not proof of physical motor response.

A `readiness_completion` record identifies the original request, daemon/client
generation, scope, address, cutoff, and completion status. A NOT_READY cutoff
is distinct from an admitted wire timeout; individual not-ready samples are
not emitted by default.

## Diagnostic writer

`src/logger.c` owns the bounded diagnostic sink. The reactor writes bounded events to a nonblocking producer pipe; an independent writer handles persistent output. Disk writes, date-based rotation, partial-tail repair, and compaction remain off the normal transport hot path. Initial logger setup is separate from normal request dispatch.

The persistent diagnostic file path comes from the external service supervisor. The logger restricts summary files and dated rotations to mode `0640` with the daemon's effective group; other files retain the private process umask. It rotates by local date, retains five dated backups, and caps the daily file at one MiB. The health response reports the requested, active, and degraded states separately for diagnostic output. The bounded producer pipe can drop records under pressure. Rotation conflicts and storage failures are observable; a failed persistent sink cannot introduce a serial write wait. Terminal fault/stopped records use a bounded separate reserve. Partial-tail repair and compaction preserve bounded records; neither retention nor fault delivery to disk is an unlimited guarantee.

`src/watchdog.c` runs an independent liveness worker. The reactor answers its ping on the event loop; a stalled reactor cannot declare itself healthy indefinitely.

## Evidence boundaries

The development source distinguishes host synthetic devices from modeled emulator execution and actual physical hardware. A synthetic PTY test does not establish transmitter-empty timing on a real controller. An emulator with genuine peripheral applications can exercise the modeled protocol but cannot establish electrical collisions, real final motion, or the physical motor-critical latency envelope.

Do not infer active-print safety merely from bounded queues, matching simulated replies, or a healthy watchdog. Physical response and closure evidence, motor-critical deadlines, stop behavior, and acquisition/handoff on the intended hardware are distinct qualification questions. The development implementation is not a released production transport.

Diagnostic reports should identify the applicable operation class, context and generation transitions, queue and closure outcomes, and fault type. Do not include raw wire captures, actual peripheral identifiers, or private machine data in public issues.
