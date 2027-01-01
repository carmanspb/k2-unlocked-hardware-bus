# Klipper integration and diagnostics

The Klipper client uses version-2 local Unix sequence-packet IPC instead of opening the peripheral UART. The daemon checks peer credentials and authenticates the Klipper owner. Request IDs, client generations, context revisions, and session tokens bind authority and responses to their originating work. The protocol represents typed requests, responses, lifecycle events, health and faults; it is not a general-purpose raw serial forwarding interface.

## Call flow

1. Klipper submits a typed operation with its current session and context.
2. The daemon validates identity, authority, generation, operation scope, and queue admission.
3. The scheduler obtains a wire lease and executes the operation.
4. The daemon verifies the reply and closure or reports a typed failure.
5. Klipper applies its own readiness, motion protection, and printer-state policy.

`client/k2_hardware_bus_client.py` owns request and response coordination; `client/k2_hardware_bus_codec.py` contains compatibility frame helpers, `client/k2_hardware_bus_context.py` models current authority, and `client/k2_hardware_bus_cfs.py` adapts CFS behavior. The `client/serial_485.py` alias keeps compatible imports without retaining an in-process physical UART owner.

## Faults and diagnostics

Request completion reports statuses such as OK, BUSY, DEFERRED, TIMEOUT, AMBIGUOUS, READ_FENCED, CANCELLED, or FAULT. A daemon fault event reports transport or ownership failure separately. Klipper uses the typed result when applying its existing protection policy. Optional device readiness and transport health remain distinct. Loss of the authenticated owner or invalidated generation revokes applicable authority.

The logger records bounded diagnostic events through an independent writer rather than blocking the transport reactor on persistent output. Its persistent sink uses the Klipper log directory, rotates by local date, and keeps five dated backups with a bounded daily file size. The health response distinguishes requested, active, and degraded logging and reports dropped records and rotation conflicts. Sink degradation does not delay protocol work. The watchdog checks reactor liveness independently.

Diagnostics record operation scope, timing, and failure state; public reports should omit real peripheral identities, raw captures, and private device information.
