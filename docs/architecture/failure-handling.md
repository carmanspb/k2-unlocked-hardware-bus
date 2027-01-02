# Failure and error handling

This reference is for developers tracing a Hardware Bus failure from its original request to the application decision.

## Responsibility and detection

| Layer | Detects | Decides |
| --- | --- | --- |
| Native transport and scheduler | UART I/O, parser integrity, deadlines, unclosed leases, owner loss, and invalid runtime state | Refusal, lease retention, quarantine, or a latched daemon fault. |
| Operation and lifecycle adapters | Correlated invalid replies, unsupported operations, identity conflict, incorrect device state, and recognized events | Whether observations establish required evidence, their affected scope, and applicable recovery class. |
| Klipper client and application | Invalid IPC, connection loss, stale CFS state, unverified motor protection, application-level device errors | Revoke readiness, protectively pause and block resume, or invoke existing critical protection/shutdown. |

A transport fault is not an acknowledgment that an axis or feeder mechanically stopped. Neither cancellation, disconnect, timeout, nor a local process restart establishes remote closure.

## Error taxonomy and outcomes

The scheduler distinguishes a request refused before transmission from the outcome of an admitted wire transaction. A request-level failure does not automatically declare the shared transport unhealthy.

| Category | Detection | Result and scope |
| --- | --- | --- |
| Admission not possible | Ineligible context, active session, busy wire, or expired ordinary queued work | INVALID, BUSY, DEFERRED, or cancellation as applicable. No TX; no new response ambiguity. |
| Uncertain admitted read | Missing applicable reply, invalid correlated response, or incomplete evidence | TIMEOUT or AMBIGUOUS as appropriate; retain the affected response-key fence. |
| Protection verification blocked by a conflicting admitted lease | Unexpected protection event cannot obtain a safe wire boundary. | LEASE_CONFLICT; no additional TX. Klipper handles unverified protection. |
| Readiness cutoff | Driver or topology readiness not established within the configured deadline and ownership is resolved. | NOT_READY or an expired topology result; no fabricated wire timeout or readiness. |
| Closed periodic silence | Ready printing, an admitted periodic protection read, no observed response bytes, verified closure and live authority. | PERIODIC_CLOSED_SILENCE. Preserve the read fence; the application may determine whether a controlled pause is safe. |
| Existing fence | Request matches unresolved response ownership | READ_FENCED before TX. This is not another device timeout. |
| Uncertain mutation | Admitted write, path, or topology change lacks a verified outcome | Quarantine applicable scope; escalate unresolved path/topology effects where required; never automatically replay. |
| Transport-wide fault | UART or control failure, unclosed wire, critical deadline, or invalid invariant | Latch unhealthy state; emit a daemon-level typed fault. |
| Device or metadata unavailable | An applicable identity, state, or optional fact cannot be established | Invalidate affected facts; optional absence does not establish core motor failure. |

The local IPC status set in `src/ipc.h` also includes OK, CANCELLED, FAULT, BLOCKED_LOADER, LEASE_CONFLICT, and NOT_READY. TIMEOUT is not a generic result for an uncertain write or response collection. The client rejects that result for an operation outside the safe-read contract.

The following diagram illustrates the decision, not a second runtime state machine. The actual scheduler collects replies before establishing final closure.

```mermaid
flowchart TB
    R["Operation proposed"] --> A{"Legal admission?"}
    A -->|"No"| D["Refuse / defer<br/>No transmission"]
    A -->|"Yes"| T["Journal scope<br/>Original transmission"]
    T --> E{"Required TX and<br/>wire closure proven?"}
    E -->|"No"| F["Latch daemon fault<br/>Retain unresolved ownership"]
    E -->|"Yes"| V{"Applicable evidence<br/>and current scope?"}
    V -->|"Yes"| O["Typed completion"]
    V -->|"No"| Q["Unverified outcome<br/>Fence affected scope"]
    Q --> M{"Fault escalation<br/>required?"}
    M -->|"Yes"| F
    M -->|"No"| U["Typed request failure"]
    O --> K["Klipper applies protection policy"]
    U --> K
    F --> K
```

## Admission and lease ownership

A busy wire without a granted lease does not establish that any device missed a reply. Ordinary pending work that reaches the bounded idle-busy limit returns DEFERRED. Critical and session-bound work retain their own deadline rules.

The daemon checks identity, context revision, safety authority, session, and quarantine again at admission. Cancellation removes queued work without transmitting. If a request loses its authority after admission, the original transaction still needs the applicable closure proof. A caller may re-evaluate pre-TX deferral under fresh context; it must not equate it with an admitted ambiguous operation.

The implementation paths are `defer_idle_line_busy()`, `expire_pending()`, `admit_work()`, and `admit_lifecycle()` in `src/scheduler.c`.

## Integrity and interference

The scheduler sends the original admitted operation once, recording dirty ownership before the first byte. The parser distinguishes valid frames, invalid frames, and partial frames; adapters distinguish correlated responses from unrelated traffic. An original response deadline, verified transmitter completion, and the final quiet/closure boundary are separate.

### Corruption before a valid reply

The version-1 `prevalid` flag permits limited same-lease handling for an eligible generic single-response read before a valid observation has been accepted. It excludes mutations and response collections. The parser must discard an invalid frame without leaving an unresolved partial frame.

A unique attributable valid response received within the original boundary can complete only when current scope, identity, and closure remain valid and conflicting safety evidence is absent. This counts as one recovered transaction, not another TX. Missing valid evidence leaves the operation unverified.

### Corruption after a valid reply

The `complete-trailing-noise` flag covers one complete discarded bad-CRC frame after a unique healthy applicable read. All of these conditions must hold:

- The class permits this exception and the original reply is healthy according to its adapter.
- No earlier corruption, unresolved partial frame, matching duplicate, unknown foreign traffic, or recognized conflicting safety event exists.
- No protected session is active and the original scope remains live.
- The actual quiet/closure boundary falls within the original immutable response deadline.

A second corrupt observation, incompatible trailing traffic, expired deadline, or failed context check invalidates recovery. The exception does not extend the original operation or validate a malformed correlated reply.

### Finite traffic and persistent storms

The `finite-chatter` flag permits a narrowly qualified healthy routine read to retain its original lease while recognized unrelated traffic settles. It requires a healthy applicable reply, proven transmitter completion, no protected session, no partial or unknown trailing observation, and live recovery scope.

The scheduler can hold closure only within the original response deadline. Critical work already waiting before the quiet boundary prevents the extended hold from taking precedence. A relevant unverified protection, path, or topology event prevents declaring that observation safely recovered.

Persistent interference that prevents the required quiet/closure boundary produces an unclosed-wire fault. It does not permit repeated probes, a new lease while the previous lease is unresolved, or an artificial transport reset.

The configuration in `config/recovery-v1.conf` selects tolerances per supported read class. The adapter and scheduler enforce the fixed integrity, context, deadline, and closure rules regardless of configuration. See [Device contracts and policy](device-contracts.md) for the exact class/flag matrix.

### Uncertain mutation and restart

An admitted operation whose effects remain uncertain is not replayed. For an unresolved CFS path mutation the transport preserves the affected scope and reports a protective fault rather than attempting another same-key stage or cleanup. Other mutations have their own classification; authorization for later work must come from fresh verified evidence, never from the earlier uncertainty.

The journal distinguishes uncertain reads, mutations, and global scope. A dirty read retains a response-key fence across a same-boot process restart; a dirty mutation can revoke the whole affected device scope. Unknown or corrupt global ownership blocks unsafe recovery. The runtime journal is not proof of cold-power-loss behavior or remote controller reset.

See [Scheduling and recovery](scheduling-and-recovery.md) for the lease state machine.

## Daemon fault types and deadlines

The scheduler separates queue, original response, transmitter drain, session, output, and closure deadlines. A queue or session liveness deadline is distinct from a motor protection observation.

| Native fault | Meaning |
| --- | --- |
| TX/RX and transmit deadline | Required UART I/O or transmission completion failed. |
| Unclosed wire | Required closure boundary cannot be established. |
| Control and owner lost | The local control channel or authenticated authority failed. |
| Internal | Runtime invariant or ownership record update failed. |
| Critical deadline | Required critical queue or session liveness failed. |
| CFS motion or topology uncertain | An admitted path/topology operation cannot establish required state. |
| Unverified trailing event | Relevant unresolved event prevents a qualified recovery or closure conclusion. |

`bus_fault()` records the first reason and marks the daemon unhealthy. Later errors do not replace the reason; new ordinary work is not admitted. `send_fault_event()` delivers the typed reason and current request/session scope to the owner when the control channel permits.

## Klipper application response

The client distinguishes DEFERRED, AMBIGUOUS, READ_FENCED, and TIMEOUT in `_do_wire()`. Klipper applies the resulting application policy:

| Application condition | Application response |
| --- | --- |
| Optional side metadata unavailable | Return the scoped observation as unavailable; do not imply core protection failure or trust stale metadata. |
| Non-required CFS unit or metadata unavailable | Invalidate affected facts, keep unrelated verified devices distinct, and retain required identity boundaries. |
| Required CFS path state unavailable during a print | Preserve known path identity, account for observation freshness/fences, and use the existing application protective pause and resume block. A pre-TX deferral is not a missed device reply, but a required active path still has a freshness bound. |
| CFS path mutation uncertain or global bus fault | Emit a protective daemon fault. The Klipper client revokes readiness and disconnects; existing motor transport-loss handling can shut down Klipper. This differs from a recoverable required-path observation pause. |
| Protection verification refused by an unresolved conflicting lease | Klipper invokes its unverified protection handling without waiting for a new transmission; the refusal does not itself declare a daemon-wide fault. |
| Driver or topology readiness cutoff | Preserve the affected readiness interlock; no extra request or false readiness. |
| Motor protection observation not verified | Use existing motor protection handling for an unverified-axis fault. The transport never supplies an invented healthy observation. |
| Unexpected native transport loss | Existing transport-disconnect event; Klipper's motor handler invokes shutdown for reader/send errors when it is not already shut down. |

The required-path pause preserves the resume interlock. Current device identity and required facts must be re-established; a user acknowledgment alone is not evidence of recovery.

The implementation cannot establish actual mechanical stop latency from an IPC fault, and cannot interrupt every long admitted physical operation.

## IPC loss and fault propagation

An authenticated native fault event includes daemon epoch, client generation, request/session scope, sequence, and reason. The client validates the event identity before delivering it. A malformed or stale event cannot establish authority for a new connection.

On unexpected failure, the client marks the connection unavailable, invalidates context and readiness, clears outgoing and pending requests, completes waiters as failed, and publishes the existing disconnect event. Revocation occurs before waiters resume; an authentic fault is handled without waiting for a later heartbeat. No operation is replayed.

The native watchdog and client heartbeat provide independent liveness observations. The daemon retains unresolved wire/journal state on owner loss; a new connection cannot inherit a prior session or prove the remote wire quiet.

## Diagnosis: a bus storm

Consider a print where the application reports a protection failure after a burst of peripheral traffic. The symptom does not identify the sender, prove a physical collision, or establish whether a request was transmitted.

1. Start with the first Klipper unverified motor protection report, required CFS-path pause, or transport disconnect. Correlate its timestamp with the daemon’s nearby `lease_problem`, sampled recovery/deferral records, and `transport_fault` if present. A request-scoped ambiguous or fenced motor protection observation can invoke Klipper protection while the daemon remains healthy; a daemon-wide fault record is not required. Correlate epoch, job, and operation scope. Join the retained `lease_detail` by epoch, generation, job, lifecycle task and lease start when available. If a daemon fault has job zero, do not assume a specific admitted request caused it.
2. Compare cumulative TX/RX, invalid, and unmatched counters over retained records, then inspect the failed lease’s bounded detail counters. CRC, framing, noise and partial expiry distinguish parser observations; duplicate, late, post-close, rejected, conflict and foreign-event counts identify additional response observations. These counters can overlap, saturate, or be missing if a detail record dropped; none identifies the physical sender.
3. Distinguish a sampled `pre_tx_deferred` or `read_fenced` from an admitted lease problem. A refused request is not another wire timeout. Check the proposed job/address/fn in pre-TX records (operation, lifecycle, and deadline are zero), and the original lease scope and fault reason in admitted records.
4. Trace framing in `src/protocol.c` and `parsed()` / `handle_work_frame()` / `handle_frame()` in `src/scheduler.c`. Examine the lease detail mask for owner, authority, scope, closure, identity, lifecycle or blocked foreign recovery. Determine whether the applicable outcome could satisfy the current recovery policy and adapter's healthy observation contract. Do not assume every valid frame is the expected response.
5. Trace `closure_limit()`, `tick()`, and `close_lease()` for the original deadline, transmitter drain, quiet boundary, and critical work. Finite recognized traffic may qualify for recovery; persistent unclosed traffic or an unverified relevant event cannot.
6. Follow the typed fault in `src/daemon.c`, `src/control.c`, and client `_deliver_fault()`, `_transport_failure()`, and `_disconnect()`. Compare the application outcome against the required CFS path and motor protection distinctions in this page. In the applied Klipper integration, trace `motor_control.py` through `_process_protection_poll()`, `_handle_unverified_axis_fault()`, and `_handle_transport_disconnect()`; trace `box.py` through the required-path pause (`pause_print()`) and `_native_reclaim()` for recovery.
7. State the evidence class. Default summary and a retained lease-detail record can categorize the affected operation and fault path, but cannot reconstruct every frame or exact ordering within reactor batches, electrical collision, physical controller origin, or mechanical stop time. An explicitly scoped modeled or physical investigation is needed to establish those facts.

See [Observability](observability.md) for the exact log fields and what retention permits. Use sanitized scope and counters in public reports, not raw payloads or device identity.

### Verify a proposed correction

A developer investigating a change to this failure path should compare matched inputs and original operation classes against the unchanged baseline. The current design requires the following outcomes; this is a verification guide, not a claim that all physical scenarios have passed.

| Control | Expected evidence |
| --- | --- |
| Clean attributable observation | One original TX, correct response, proven closure, successful application observation. |
| Qualified finite interference | One original TX and the same applicable healthy result only if the original deadline, scope, and closure still hold. |
| Persistent interference or incompatible duplicate | Unverified/fenced outcome or the applicable closure/fault escalation; no extra TX or silent successful result. |
| Authority or identity loss | No new unauthorized TX, affected facts invalidated, unresolved lease retained until lawful closure or fault. |
| Required-path or protection failure | Correct scope and application protection outcome, rather than a generic retry or silent continuation. |

Compare actual TX counts, admission and closure deadlines, affected identity/path scope, and the Klipper result. Verify whether the baseline and changed implementation used matching inputs and evidence classes.

## Source map

| Source | What to inspect |
| --- | --- |
| `src/scheduler.c` | Admission, parser results, response attribution, expiry, lease close, quarantine. |
| `src/protocol.c` | Bounded parser and partial-frame handling. |
| `src/operation.c`, `src/motor.c`, `src/cfs_ops.c` | Adapter response classification, healthy observations, foreign event recognition. |
| `src/safety.c`, `src/recovery_policy.c` | Authorized context and recovery-policy validation. |
| `src/journal.c` | Dirty and clean ownership, persistent same-boot quarantine. |
| `src/daemon.c`, `src/control.c` | First reason latch, `trace_lease_detail()`, `bus_run()`, health and fault notifications. |
| Klipper repository: `klippy/extras/k2_hardware_bus_client.py` | Request result handling, liveness, typed fault and disconnect. |
| Klipper repository: `klippy/extras/box.py`, `klippy/extras/motor_control.py` | Required CFS path state and motor protection. |
