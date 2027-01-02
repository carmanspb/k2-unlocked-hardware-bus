# Klipper integration

This reference describes the local application programming interface used by the thin Klipper client. The interface coordinates existing application calls with the native daemon. It does not expose a general-purpose UART tunnel or duplicate Klipper printer-state policy.

## IPC transport and identity

`src/ipc.h` defines the version-4 packet contract, bounded packet size and message/result types. The daemon uses an AF_UNIX sequence-packet socket so one local message has a defined boundary. It checks peer credentials and maintains one authenticated Klipper control owner.

Each client has a current generation. The daemon epoch, request ID, context revision, and session token tie requests, progress, completion, and fault notifications to the originating scope. A different connection cannot inherit the earlier owner's token or stale completion. The client validates response and generation evidence before delivering it to the application.

## Message contract

The following lists the abstract messages rather than a vendor wire format. The native codec in `src/ipc.c` and the Python client implement the packet validation.

| Message | Direction and purpose |
| --- | --- |
| `HELLO` | Establish recognized role, configured motor/belt address masks and current daemon/client identity. |
| `PING` | Client checks transport liveness through the control channel. |
| `CONTEXT` | Authenticated owner publishes a current revision and generation-scoped Klipper facts. |
| `REQUEST` | Client submits a typed operation with its response budget and required context/session. |
| `SESSION_BEGIN`, `SESSION_END` | Client requests or releases bounded exclusive multi-operation authority. |
| `CFS_INIT` | Client requests the authorized initial or retained lifecycle according to current context. |
| `CFS_RECLAIM` | Client requests scoped reclaim of daemon-retained identities. |
| `CANCEL` | Client withdraws a request; a transmitted lease still needs closure. |
| `HEALTH` | Client reads daemon health, ownership, and bounded diagnostic counters. |
| `INVENTORY`, `QUERY_STATE` | Laboratory observation operations. |
| `QUIESCE` | Authenticated owner requests orderly handoff under safe conditions. |
| `COMPLETE` | Daemon returns the typed terminal result for a request ID. |
| `CFS_PROGRESS` | Daemon publishes contiguous lifecycle progress and applicable generation-scoped observations. |
| `FAULT_EVENT` | Daemon reports latched transport or ownership failure independently of ordinary request completion. |

The result set includes OK, BUSY, INVALID, TIMEOUT, AMBIGUOUS, CANCELLED, FAULT, BLOCKED_LOADER, DEFERRED, READ_FENCED, LEASE_CONFLICT, NOT_READY, and PERIODIC_CLOSED_SILENCE. These are not interchangeable: for example, DEFERRED means the request has not transmitted, while AMBIGUOUS may describe a completed but unverified wire outcome.

## Client implementation

The following source paths refer to the K2 Unlocked Klipper repository.

`klippy/extras/k2_hardware_bus_client.py` implements the nonblocking local connection and Klippy reactor integration. It preserves existing application call semantics where compatible, without retaining a second physical UART worker.

| Client entry or internal path | Purpose |
| --- | --- |
| `_handle_connect()`, `_start_hello()`, `_hello_completed()` | Establish current channel identity and fail incompatible or unverified connection setup. |
| `_queue()`, `_write_ready()`, `_read_ready()` | Bounded nonblocking message submission, socket readiness, and correlated completion. |
| `_rpc()`, `_submit_wire()`, `_do_wire()` | Convert existing operation calls to authorized typed requests, including context/session and deadline. |
| `cmd_send_data_with_response()`, `send_periodic_protection()`, `try_send_data_with_response()` | Compatibility entry points for the existing application behavior and critical/optional observation intent. |
| `request_session()`, `priority_requests()` | Request a related operation scope or priority where the native contract permits it. |
| `authority_transition()`, `authority_commit()`, `authority_observed()` | Keep application context synchronized with transitions, commit and observation evidence. |
| `cfs_startup()`, `_deliver_cfs_progress()`, `_validate_cfs_terminal()` | Connect CFS lifecycle with application facts and reject stale progress or invalid generation transitions. |
| `_deliver_fault()`, `_transport_failure()`, `_disconnect()` | Deliver typed failure, revoke affected readiness and handle connection loss without replay. |
| `_quiesce_if_safe()`, `_handle_firmware_restart()` | Coordinate eligible orderly handoff and restart behavior. |

`klippy/extras/k2_hardware_bus_context.py` derives authoritative context facts from actual Klipper state and operation transitions. The CFS adaptation in `klippy/extras/k2_hardware_bus_cfs.py` interprets lifecycle facts, while `klippy/extras/k2_hardware_bus_codec.py` supplies compatibility helpers. `klippy/extras/serial_485.py` retains compatible imports without opening the UART.

## Application call sequence

```mermaid
sequenceDiagram
    participant K as Klipper operation
    participant C as Thin client / reactor
    participant D as Daemon control
    participant S as Scheduler / adapter
    K->>C: Operation + current intent
    C->>D: CONTEXT (where revision changed)
    D-->>C: Context completion
    C->>D: REQUEST (scope, token, generation)
    D->>S: Validate and enqueue typed work
    S->>S: Legal admission, original TX, match, close
    S-->>D: Typed outcome
    D-->>C: COMPLETE (correlated request)
    C-->>K: Observation or typed failure
    Note over K,C: Klipper retains printer-state and protection decisions
```

CFS progress can arrive before the terminal completion. The client validates contiguous progress and accepted inventory generation transitions; invalidated topology must be represented before replacement verified facts. A stalled connection or corrupt progress cannot make stale identity ready.

Cancellation and timeout at the caller are not wire-closure acknowledgments. The daemon retains active transaction ownership. The client does not retry an ambiguous mutation or infer remote reset from a local epoch change. A new connection validates fresh authority before accepting work.

## Safety boundary

Klipper decides whether a motor protection observation is acceptable, whether a print continues, how a filament workflow proceeds, and what motion is permitted. Hardware Bus enforces transport ownership, context eligibility, response validation, and typed failure delivery. It cannot replace MCU-level protection or make optional metadata readiness a motor-safety condition.

See [Device contracts and policy](device-contracts.md) for adapter authorization and [Observability](observability.md) for fault and health interpretation.
