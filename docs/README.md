# Hardware Bus architecture

These pages are an implementation guide for developers maintaining the native Hardware Bus daemon and Klipper client. They describe the development implementation and its contracts. The native source is not published in this repository yet; source paths name the modules developers will encounter in that implementation.

The defining boundary is ownership: one daemon coordinates peripheral traffic, while Klipper owns printer motion and protection. This design document is not a claim of printer compatibility or a printer installation guide.

| Section | What you'll find |
| --- | --- |
| [Runtime and ownership](architecture/runtime.md) | Component diagram, responsibility boundaries, reactor entry points, runtime state, and source map. |
| [Peripheral lifecycle](architecture/lifecycle.md) | Stage dependencies, inventory and assignment state machines, device readiness, and reconnect behavior. |
| [Scheduling and recovery](architecture/scheduling-and-recovery.md) | Admission, work priorities, wire lease states, cancellation, timeouts, and quarantine. |
| [Device contracts and policy](architecture/device-contracts.md) | Adapter interfaces, operation scopes, authorization, recovery configuration, and outcome matrix. |
| [Klipper integration](architecture/klipper-integration.md) | Local IPC message contract, client entry points, request flow, sessions, and context validation. |
| [Failure and error handling](architecture/failure-handling.md) | Error taxonomy, integrity and interference recovery, application responses, and a bus-storm diagnosis walkthrough. |
| [Observability](architecture/observability.md) | Log fields, health counters, retention, and evidence boundaries. |
