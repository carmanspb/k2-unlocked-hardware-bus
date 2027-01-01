# Scheduling and recovery

This guide describes the scheduler, one active wire lease, and the recovery boundary. The wire is half-duplex: one active transaction has exclusive transmission and collection ownership even when several application stages have eligible work.

## Admission

`src/control.c` validates local control packets and request context before placing typed requests in bounded queues. `src/operation.c` classifies supported work by response type, device, safety scope, criticality, mutation status, and recovery class.

Every admitted operation must satisfy these conditions:

- Live authenticated owner and matching context revision, session, and relevant device generation.
- Supported adapter operation, valid capability and identity scope, and current Klipper-derived authority.
- No applicable quarantine fence or unresolved global mutation.
- An eligible queue or session and a legal UART boundary.

The scheduler revalidates queued work at actual admission and verifies authorization as transmission progresses. Context may change between enqueue and dispatch. Failed revalidation rejects the operation rather than transmitting it under stale authority.

## Work selection

`admit()` in `src/scheduler.c` runs only when the daemon is healthy, the lease is idle, no partial frame remains, the transmitter is empty, and the quiet boundary is satisfied.

| Selection order | Rule |
| --- | --- |
| Critical work | Earliest eligible critical request first, within the current session authorization. |
| Pending exclusive session | Admit waiting session when its prerequisites and wire boundary permit it. |
| Ordinary requests and lifecycle | Alternate preference between eligible queued ordinary work and lifecycle tasks; among same-class typed requests choose the earliest queued sequence. |
| Legacy laboratory work | Round-robin across remaining eligible local inventory/state owners. |

Critical work does not preempt an active transaction halfway through transmission or reply collection. Queue deadlines and expiry are separate from wire deadlines. The policy is bounded selection with explicit priority, not a guarantee of unlimited throughput or starvation-free operation under unrestricted critical traffic. An expired critical deadline can fault the daemon. The provisional laboratory critical/session liveness limit of 60 seconds is not a physical motor-safety budget. A long admitted CFS operation remains nonpreemptible; priority only selects work at a legal boundary and does not guarantee a physical motor deadline.

The CFS coordinator can take a bounded sequence of immediate internal transitions to find a task. If the next decision depends on an external observation or context change, the scheduler waits for that event rather than polling blocked work.

## Wire lease state machine

```mermaid
stateDiagram-v2
    [*] --> IDLE
    IDLE --> TX: admit and journal ownership
    TX --> DRAIN: write complete
    DRAIN --> RX: transmitter empty / response expected
    DRAIN --> CLOSING: no verified response required
    RX --> CLOSING: reply/window outcome
    CLOSING --> IDLE: closure proven and outcome recorded
    TX --> Fault: unrecoverable transmit or authority ambiguity
    DRAIN --> Fault: transmitter closure unproven
    RX --> Fault: unrecoverable transport / critical deadline
    CLOSING --> Fault: wire closure unproven
```

| Lease state | Owner action | Completion boundary |
| --- | --- | --- |
| `WIRE_IDLE` | Select authorized work. | Exclusive lease allocated; dirty journal established before transmitting. |
| `WIRE_TX` | Write pending bytes without blocking the reactor. | Every byte submitted or explicit transport failure. |
| `WIRE_DRAIN` | Verify transmitter completion, not only the host buffer. | Actual transmitter-empty evidence or a specifically declared synthetic test model. |
| `WIRE_RX` | Parse frames, classify replies, collect applicable observations. | Original bounded observation completes; valid reply matching differs from wire closure. |
| `WIRE_CLOSING` | Establish quiet/closure boundary and resolve outcome. | Retire or quarantine ownership as appropriate; only then admit other work. |

The frame parser is bounded and validates length and integrity. An adapter distinguishes unrelated traffic, correlated valid reply, correlated invalid reply, and applicable unexpected events. An unrelated frame cannot satisfy the active operation. A valid frame by itself does not prove meaning or physical safety.

## Representative request

A periodic motor protection observation illustrates the contract:

1. Klipper sends a typed operation bound to a current authenticated context.
2. The control layer asks the motor adapter to classify the operation and checks current motor capability and scope. Invalid admissions produce a typed result with no transmission.
3. The request enters the appropriate bounded queue. The scheduler selects it when the legal wire boundary is free.
4. The daemon records dirty scope and transmits the original request once. It verifies transmitter completion and parses incoming frames.
5. The adapter checks whether a matching response is valid and whether it satisfies the bounded observation contract. A healthy response may complete under the applicable same-lease policy; unrelated traffic is not a substitute response.
6. After proven closure, the scheduler delivers the typed completion and retires the lease. Klipper decides what the protection observation means for motion.

The same queue and lease machinery serves a CFS state read or an authorized CFS path operation. The typed adapter determines operation-specific validity; the application retains the decision about next actions.

## Cancellation, sessions, and timeout

A queued request can be cancelled without transmitting. If cancellation arrives after admission, the daemon marks the operation cancelled but retains transport ownership until the original transaction closes. Disconnecting a client cannot establish remote closure; an owner loss also invalidates applicable authority and may fault the daemon.

An exclusive session associates related operations with the authenticated owner, token, revision, and bounded deadline. Requests outside that scope cannot enter the session. Ending a session is not permission to discard an outstanding lease. Waiting session admission and work selection operate at legal boundaries.

The response deadline bounds the original operation; closing a response window cannot be used to extend it. A request that receives no attributable valid reply is not a successful observation. No timer expiry, client epoch rollover, or process restart is physical evidence of remote silence.

## Recovery and quarantine

The scheduler executes one admitted transmission. A deferred request has not transmitted; an admitted ambiguous outcome fences affected work. `READ_FENCED` refuses a later same-key request before transmission. Neither result authorizes blind replay. Safe same-lease recovery can accept a valid response within the original transaction and closure boundary.

Policy-controlled tolerances never permit unrelated frames to establish readiness. Unknown or unverified safety events, stale context, and unproven closure retain fault behavior.

`src/journal.c` keeps a bounded same-boot record of dirty transaction scope and quarantine. It distinguishes clean state, uncertain reads, uncertain mutations, and uncertain global scope. A dirty unicast read fences the exact key; a dirty mutation can revoke the affected device scope. Corrupt or unknown global ownership cannot be treated as clean. The clean record is written after closure, not after a local caller timeout.

The journal belongs to protected runtime storage. Its process-restart guarantee is not a cold-power-loss or remote-controller-reset guarantee. See [Device contracts and policy](device-contracts.md) for the recovery outcomes and [Observability](observability.md) for fault classes.
