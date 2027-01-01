# Device contracts and policy

This reference explains how device-specific rules connect to the generic scheduler. Adapters classify supported operations and observations; they do not own the wire, grant their own authority, or determine printer motion.

## Adapter interface

`struct k2_work` in `src/operation.h` describes an admitted candidate. It carries the operation family, response kind, safety classification, critical and mutation flags, recovery class, request, and device-specific description.

| Adapter interface | Responsibility |
| --- | --- |
| `k2_work_describe()` | Validate the typed operation and derive the device-specific description, scope, and safety classification. |
| `k2_work_match()` | Classify incoming frames against that operation. |
| `k2_work_recovery_healthy()` | Establish whether a matched observation satisfies the narrower healthy-read contract. |
| `k2_work_recovery_scope()` | Verify that current context still permits the original observation. |
| `k2_work_recovery_identity()` | Check identity evidence where needed for recovery. |
| `k2_recovery_foreign()` | Distinguish recognized unrelated chatter, events, and unknown traffic. |

These interfaces provide evidence to the scheduler. They cannot release an active lease or authorize transmission.

Response contracts include a single expected response, collection of multiple applicable observations, no expected verified reply, and optional response. Each uses the appropriate original response and closure boundary. An optional reply is not proof that a device completed an application transition.

## Motor and side-cache adapter

`src/motor.c` classifies supported motor operations and their response types. Runtime observations and protection requests have distinct contracts from service writes, startup probes, and wake operations. Configured capability scope, actual wire presence and current Klipper context are required where applicable.

A protection response is checked for an exact correlated, applicable reply; the surrounding application interprets the protection state. The transport never converts an invalid protection response to a healthy result.

The same adapter includes supported belt observations and optional side-reader cache observations. Side-cache access requires current eligibility and a legal idle/admission boundary appropriate to the operation. It cannot inject an arbitrary RFID write or commandeer a protected CFS path.

## CFS adapter

`src/cfs_ops.c` classifies CFS typed operations into read-only, policy mutation, path mutation, topology mutation, and global mutation. It distinguishes a correlated valid response from an invalid or unrelated response. Identity, expected response kind, and operation scope determine what an observation establishes.

For CFS state recovery, a structurally valid reply is insufficient on its own. The healthy observation contract includes applicable normal state and no reported fault or stall. An unrelated recognized CFS event remains an event, not verification of the transaction that owns the wire.

CFS assignment and application transition are distinct from ordinary status reads and print-time transport operations. The lifecycle coordinates their dependencies; the adapter supplies only typed operation descriptions and reply evidence.

## Context and authorization

The daemon validates current context in `src/safety.c`. The relevant context fields include the owner generation, revision, motor and CFS generations, operation, path, and identity epochs, and state flags.

The following table describes representative authorizations. All rows also require the common authenticated ownership, valid operation description, and legal lease admission.

| Operation family | Context requirement | Why it is distinct |
| --- | --- | --- |
| Observation | Current authenticated revision | Read-only evidence cannot grant mutation authority. |
| Idle mutation | Idle, startup terminal | Prevent an unrelated startup step from authorizing mutation. |
| Motor runtime | Current motor generation, restored strap, valid startup or terminal state | Preserve the physical startup proof and Klipper motor ownership. |
| Motor startup and strap probe | Current startup generation and appropriate held/restored strap proof; not printing, homing, or active CFS path | The probe does not itself release the strap or establish readiness. |
| Motor service | Idle, restored strap and applicable current motor generation; no print, homing, or CFS path | Distinguish service writes from runtime observation. |
| CFS policy or reclaim | Current CFS generation, restored strap, no homing; eligible idle or explicitly safe paused recovery context | A pause alone is not unconditional topology permission. |
| CFS path | Current CFS generation, restored strap and active path authority | Related transport work must belong to the actual path. |
| CFS stop | Current CFS generation, restored strap, scoped release permission | Do not treat a stop operation as generic topology mutation. |
| RFID/cache | Explicit side eligibility and restored strap | Optional observation cannot take over an unrelated path. |
| Discovery | Restored strap and no printing, homing, or CFS path | Discovery is not ordinary active-print work. |

A new device adapter must describe its actual operations and evidence. Unknown operations or capabilities are rejected rather than mapped onto an existing family by resemblance. Future hardware support requires a separately validated adapter.

## Versioned recovery configuration

The test policy example `config/recovery-v1.conf` has a required `version=1` and one entry per supported recovery class. `src/recovery_policy.c` parses the schema, checks valid flags and class limits, and records a fingerprint. Configuration is explicitly supplied to the daemon; the policy controls tolerances within the original lease, not safety or transmission ownership.

The test policy example uses these combinations:

| Recovery class | Applicable flags |
| --- | --- |
| `motor-read`, `motor-protection`, `belt-read`, `cfs-read`, `cfs-identity` | `prevalid` |
| `motor-periodic-protection`, `side-cache`, `cfs-state` | `prevalid`, `complete-trailing-noise`, `finite-chatter` |

- `prevalid` permits bounded recovery of a unique, attributable valid response within the original lease before a valid observation has been accepted, with no conflicting safety evidence.
- `complete-trailing-noise` permits one complete discarded bad-CRC frame after a unique healthy applicable reply. It excludes matching duplicates, partial frames, and recognized foreign safety events, and requires current scope and the original deadline and closure rules.
- `finite-chatter` applies only to eligible healthy routine-read observations with bounded recognized unrelated traffic and established closure.

No flag authorizes a second transmission, an altered response deadline, arbitrary foreign traffic, replay of a mutation, or acceptance of an unknown safety event. The scheduler's ownership and closure invariants are enforced regardless of the policy.

## Readiness deadlines

The test-only `config/readiness-v1.conf` illustrates the version 1 readiness
schema. The external service supervisor supplies both required integer bounds:
`motor_xy_driver_ready_ms` (50–5000) and `cfs_topology_ready_ms` (1–60000).
Readiness observations complete early if the adapter establishes the required
fact. A cutoff is a terminal failure to establish that fact, never a success
delay. Physical strap settling, no-ACK receive closure, UART turnaround and
belt constraints are separate from readiness. The inherited 8 ms inter-frame quiet guard remains in physical mode; only explicit lab modes accept a quiet override. No physical motor-arm timing or CFS filament preload completion is inferred from a deadline. The initial
readiness sample values are not qualified physical timing minima.

## Outcome matrix

Use this table when tracing a failed operation. The distinction is whether a transmission occurred and what evidence exists, not whether the caller asks again.

| Situation | Result or boundary | Consequence |
| --- | --- | --- |
| No legal admission / deferred before TX | `DEFERRED` or applicable refusal | No transaction on the wire; caller may reassess eligibility. |
| Invalid context or unsupported operation | `INVALID` | No authority to transmit. |
| Valid correlated reply, verified closure | `OK` | Return observation; application interprets it. |
| Valid healthy read recovered inside original lease | `OK`, recovery counter | No replay; original operation satisfied the policy and closure contract. |
| Original response absent or ambiguous | `TIMEOUT` or `AMBIGUOUS` as applicable | Unverified observation; retain applicable fencing and application protection. |
| Subsequent same-key request blocked by fence | `READ_FENCED` | Refuse before transmission; a fresh authoritative recovery path is required. |
| Uncertain mutating operation | `AMBIGUOUS` or daemon fault, according to scope | Never implicitly replay; revoke affected authority. |
| Unverified or conflicting foreign protection/path/topology event | Typed fault where required by safety scope | Do not suppress a real safety indication as benign noise. |
| Cancellation after transmission | Cancelled caller; lease remains owned until closure | No other request can claim the active wire. |
| UART, ownership, critical deadline, or closure failure | Daemon-level typed fault | Klipper receives immediate failure and applies its protection policy. |

See [Scheduling and recovery](scheduling-and-recovery.md) for lease transitions and [Klipper integration](klipper-integration.md) for how the caller consumes these results.
