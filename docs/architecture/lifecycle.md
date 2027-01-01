# Peripheral lifecycle

The daemon separates observing a device from granting operational readiness. Inventory, identity verification, binding and state loading have distinct completion conditions.

| Stage | Completion condition |
| --- | --- |
| Transport initialization | Exclusive local ownership and valid endpoint setup. |
| Discovery | A complete bounded observation window with identities classified. |
| Assignment and verification | Current authority and independently verified identity at the intended address. |
| Driver and device state | Supported typed operations and required device observations are established. |
| Readiness | Model-specific capabilities and required state are valid for the current generation. |
| Recovery | Invalidated identity or state is re-established before affected work is admitted again. |

Stages are dependency-driven rather than a single global startup barrier. A discovered identity does not imply that an application is running or ready. CFS assignment requires current authority and verification of the assigned application identity. Loader observations do not grant application readiness. Driver binding and required state observations remain separate facts.

`src/inventory.c` collects observations; `src/cfs_lifecycle.c` owns CFS lifecycle transitions. The lifecycle and motor adapters use current device and client context. Optional unavailable peripherals do not by themselves imply a motor protection fault. Conversely, an unverified critical motor response cannot be treated as successful readiness.

The motor adapter requires verified model-specific capability and startup proof from the current Klipper context. Klipper determines readiness from those results. The Klipper context generation and daemon observations must agree. A stale event cannot revive an invalidated identity or authorize a new operation.
