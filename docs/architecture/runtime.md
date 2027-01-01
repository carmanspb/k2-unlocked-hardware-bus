# Runtime and ownership

Hardware Bus separates the vendor peripheral UART from Klipper's standard MCU transport. A native daemon owns the peripheral file descriptor, serial transaction state, and local client connections. Klipper retains motion decisions, printer-state interpretation, and protection policy.

## Runtime components

The implementation design separates responsibilities by source module:

| Module | Responsibility |
| --- | --- |
| `src/main.c` | Entry point, explicit execution mode, argument and policy validation. |
| `src/daemon.c`, `src/daemon.h` | Event loop, file descriptor ownership, monotonic timers, fault state, and bounded runtime storage. |
| `src/control.c`, `src/ipc.c` | Local client admission, requests, responses, and typed notifications. |
| `src/scheduler.c` | Transaction arbitration, transmission, reply matching, closure, and recovery. |
| `src/protocol.c` | Frame construction, validation, and incremental parsing. |
| `src/operation.c` | Typed operation descriptions and device-specific matching. |
| `src/inventory.c`, `src/cfs_lifecycle.c` | Identity observations and CFS lifecycle progress. |
| `src/motor.c`, `src/cfs_ops.c` | Supported motor and CFS operations. |
| `src/recovery_policy.c`, `src/journal.c` | Validated recovery policy and crash-time transaction ownership. |
| `src/logger.c`, `src/watchdog.c` | Asynchronous diagnostic logging and reactor liveness. |

## Ownership boundaries

One reactor coordinates UART work and local client sockets. It serializes the half-duplex wire, but device lifecycle stages can advance independently when their prerequisites are satisfied.

An admitted transaction retains its lease until verified transport closure. A client cancellation or disconnect does not prove that a response can no longer arrive. Klipper continues to own the decision to allow motion; the daemon admits only operations whose current authority and device scope permit them.
