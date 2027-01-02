# Peripheral lifecycle

This guide explains how the daemon and Klipper coordinate startup and recovery without a global sleep sequence. Distinguish the overarching lifecycle from the individual device state machines. The former derives readiness from the latter; it is not a second wire scheduler.

## Stage dependencies

A stage becomes eligible when its inputs are valid and produces facts that dependent stages consume. Independent work can progress between completed wire transactions; physical transmissions remain serialized.

```mermaid
flowchart TD
    T["Transport initialized and owner authenticated"] --> D["Observe device identity"]
    T --> M["Klipper motor startup context"]
    M --> P["Startup probes + strap proof"]
    P --> R["Verified motor runtime capability"]
    D --> V["Verified application identity"]
    D --> A["Authorized allocation or reassignment"]
    A --> V
    A --> G["Loader application transition, when applicable"]
    G --> D
    V --> B["Driver binding"]
    B --> S["Per-device required state and permitted metadata"]
    S --> C["Derived CFS readiness / settled result"]
    R --> K["Klipper derives printer readiness"]
    C --> K
    K --> N["Normal typed operation"]
    N --> X["Scoped invalidation / disconnect"]
    X --> D
```

Motor proof and CFS lifecycle are coordinated by current Klipper context and compete for the same transport when eligible; neither may bypass a lease owned by the other.

| Stage | Inputs | Output | Failure or blocked behavior |
| --- | --- | --- | --- |
| Transport | Correct mode, valid endpoint and policy, exclusive ownership | Live reactor and authenticated control channel | No readiness when initialization fails. |
| Observation | Current context, closed collection or addressed observation | Verified identity, loader identity, not observed, or unknown | Incomplete or conflicting observations do not authorize assignment. |
| Assignment | Completed applicable inventory, current topology authority, identity map | Scoped allocation followed by application identity verification | Invalid authority cancels future mutation; an uncertain assignment fences its scope. |
| Driver binding | Verified application identity and relevant generation | Bound supported adapter | Loader-only or changed identity cannot mark a driver ready. |
| State gathering | Bound device and permitted operation | Observed, failed, skipped, or pending facts | Dependent fact stages do not run from a failed prerequisite. |
| Readiness | Required motor and applicable CFS facts | Current Klipper readiness; settled CFS result | Optional absence differs from a critical motor fault. |
| Normal operation | Current context, device capability, path/session authority | Typed transaction completion or fault | Stale scope is rejected; no implicit replay. |
| Recovery | Invalidated facts and a lawful observation or repair path | Fresh verified facts and generation | Remains unavailable if authority or physical closure is unproven. |

## Inventory state machine

`src/inventory.c` stores bounded identities, not a list of ready drivers. Its four phases are:

| Phase | Eligible action | Transition |
| --- | --- | --- |
| `INV_ADDR` | Observe supported addressed devices. | Continue until addressed scope is evaluated, then collect unassigned observations where applicable. |
| `INV_UNASSIGNED` | Collect a bounded full observation window. | Complete on closed applicable collection without unresolved conflict. |
| `INV_COMPLETE` | Expose observations to the assignment or binding stage. | No further wire work from this inventory instance. |
| `INV_FAILED` | Return failure. | A new authorized inventory is required. |

The per-address states are unknown, verified, loader, and not observed. A closed attributable negative observation may identify a candidate address; it is not a claim that every unprobed address is empty. Duplicates, overflow, and conflicting identities are explicitly represented.

`inventory_next()` chooses the observation, `inventory_observe()` adds validated evidence, and `inventory_finish()` advances phase only after the owner completes the observation. The adapter does not open the serial device.

## Assignment and CFS state machine

The CFS coordinator is implemented in `src/cfs_lifecycle.c`; assignment logic is in `src/cfs_ops.c`. It exchanges one eligible task at a time with the scheduler.

| CFS phase | Purpose | Exit condition |
| --- | --- | --- |
| `CFS_LIFE_INVENTORY` | Collect initial or retained identities. | Applicable observations complete. |
| `CFS_LIFE_ADDRESSING` | Resolve missing assignments using current authority and closed inventory. | Verified application identity or separately authorized loader transition. |
| `CFS_LIFE_REINVENTORY` | Rebuild observations after the global application transition invalidates topology. | Fresh applicable inventory and identity reconciliation. |
| `CFS_LIFE_GATHERING` | Progress bound device policy, presence, hub state, and permitted cache facts. | No remaining applicable pending facts. |
| `CFS_LIFE_SETTLED` | Return the completed stage result. | The outcome contains individual fact states, not a blanket readiness assertion. |
| `CFS_LIFE_FAILED` / `CFS_LIFE_IDENTITY_CHANGED` | Expose failure or replacement identity. | Caller re-evaluates current authority and device scope. |
| `CFS_LIFE_AUTHORITY_CANCELLED` / `CFS_LIFE_LOADER_BLOCKED` | End work whose context or loader transition is no longer eligible. | No speculative mutation. |
| `CFS_LIFE_EXPIRED` | End work at the original topology deadline with closed ownership. | No new verified topology map; unresolved topology mutations fault instead. |

The assignment plan has its own ready, assignment pending, verification pending, global transition pending, reinventory, complete, and failed states. An assignment response is not application-ready proof. The plan verifies the identity at the intended address before binding. If a loader requires a global application transition, it uses independently current idle authority, revokes old topology and obtains fresh observations before more mutations. A response to that transition is never treated as application readiness.

The lifecycle task contract is completion-driven:

1. `cfs_lifecycle_next()` returns an eligible task or waits for a prerequisite. The task remains pending when it cannot obtain a lease.
2. `cfs_lifecycle_admit()` validates current context and binds the authorized task to its generation.
3. `cfs_lifecycle_observe()` accepts only applicable replies for that task.
4. `cfs_lifecycle_finish()` advances facts after proven closure. A timeout alone does not free an address or close a lease.
5. `cfs_lifecycle_cancel()` revokes future authority without reclassifying an outstanding transaction as finished.
6. `cfs_lifecycle_expire()` terminates at the immutable service-configured topology cutoff without publishing late readiness; admitted work still needs legal closure. A clean scoped reclaim expiry preserves unrelated verified addresses.

A cancellation that follows a completed assignment differs from revocation before a future mutation. Closed identity evidence belongs to its original observation; subsequent mutations still require current authorization.

## Per-device state and concurrency

Each `cfs_device_stage` records wire verification, driver binding, inventory generation, and separate policy, presence, hub, and cache facts. Each fact is unknown, pending, observed, failed, or skipped.

For an ordinary startup, policy is established where required before presence; presence permits hub observation, and optional metadata can then be gathered. A failure marks dependent facts skipped rather than inventing data. An already bound device's eligible state reads can progress between discovery or assignment transactions for another device.

The motor adapter has separate startup evidence. Klipper drives the strap sequence and publishes the held/restored proof for the current motor generation. Probes and configured capability observations are admitted only under the corresponding context. Runtime motor operations require a verified current capability and restored strap state. Hardware Bus transports those operations; Klipper applies the motor result and protection decision.

## Reconnect and identity changes

There are three distinct CFS entry paths:

- Initial lifecycle: collect and verify identity, perform authorized topology/policy changes if needed, and gather device facts.
- Retained reconnect: observe only authenticated retained identities at exact addresses during an active-job context; no discovery reassignment or policy mutation.
- Runtime reclaim: restrict recovery to daemon-retained affected identities and the current authorized recovery context. A different identity or unknown topology cannot inherit the earlier readiness.

Klipper and the daemon track client, CFS, inventory, operation, path, and identity generations. A topology invalidation must precede acceptance of fresh facts. Stale progress cannot revive an offline device.

A clean, acknowledged idle owner release invalidates both verified and retained
CFS identities. A new Klipper principal receives a fresh generation and must
discover its topology before runtime reclaim; the previous owner's retained
identity cannot grant authority. An unacknowledged owner disconnect is still
a terminal fault, even if the last reported context was idle.

A settled lifecycle with zero observed optional CFS devices does not imply failure of the core motor path. A verified CFS identity is also not equivalent to complete state or valid filament metadata.
