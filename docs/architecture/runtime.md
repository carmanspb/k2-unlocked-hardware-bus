# Runtime and ownership

This guide maps the runtime objects and call paths for developers working on the Hardware Bus daemon or its Klipper client. The daemon owns the shared vendor peripheral UART, not the standard Klipper MCU transport.

## Components and boundaries

Klipper has two independent communication paths. The unchanged MCU transport sends ordinary real-time motion and heater commands to the main and separate nozzle/E MCUs. The main MCU generates step/direction signals for the axis motor controllers, which perform their closed-loop feedback control internally. The vendor RS-485 path carries supported motor configuration, calibration, parameter, status, and protection operations through the thin K2 client and Hardware Bus; it does not carry ordinary step/direction motion.

The first diagram shows the process owners and physical communication paths:

```mermaid
flowchart TB
    subgraph Host["Klipper host process"]
        direction TB
        A["Klipper application"]
        A <-->|"Motion / heaters"| M["Standard MCU transport"]
        A <-->|"Peripheral operations"| B["Thin K2 client"]
    end
    subgraph Service["K2 Hardware Bus service"]
        direction TB
        C["Native daemon"] <--> G["RS-485 UART"]
    end
    M <--> X["Nozzle / E MCU"]
    M <--> Q["Main MCU"]
    B <-->|"Local IPC"| C
    Q -->|"Step / direction"| Y["Axis motor controllers<br/>Internal closed loop"]
    G <-->|"Config, calibration,<br/>status, protection"| Y
    G <-->|"Tension / position,<br/>adjustment"| T["Belt controllers<br/>(where supported)"]
    G <-->|"Identity, state,<br/>metadata, path"| H["CFS units"]
    G <-->|"Cache observations"| R["Side RFID reader"]
```

The second diagram shows the daemon's internal control and data paths:

```mermaid
flowchart TB
    subgraph Host["Klipper host process"]
        B["Thin K2 client"]
    end
    subgraph Service["K2 Hardware Bus service"]
        direction TB
        C["Control + safety admission"] <--> N["Watchdog"]
        C --> D["Scheduler<br/>Queues, deadlines, lease"]
        E["Inventory / CFS<br/>lifecycle"] <--> D
        F["Motor, CFS,<br/>side-cache adapters"] <--> D
        D <--> G["Frame parser<br/>+ UART"]
        D --> J["Ownership journal"]
        C --> K["Health / events"]
        D --> K
        K --> L["Async logger"]
    end
    B <-->|"Local IPC"| C
```

The K2 client and daemon share typed operation semantics, context generations, and completion rules for vendor peripheral traffic only. The axis controllers receive their ordinary step/direction signals from the main MCU independently of their vendor command/status communication. The thin client is not a wrapper around the standard Klipper MCU transport.

| Responsibility | Authority | Boundary |
| --- | --- | --- |
| Motion, positioning, homing, strap control, print protection | Klipper and its standard MCU path | The daemon never generates motion policy or owns the nozzle MCU. |
| Filament workflow, path permissions, metadata policy | Klipper | Hardware Bus coordinates eligible CFS transactions, not the print or spool-selection workflow. |
| UART, parser, transmission, reply collection, closure | Hardware Bus | One file descriptor owner; one active wire lease. |
| CFS identity and device stage observations | Hardware Bus adapters and lifecycle | Readiness is derived from verified facts; Klipper decides whether the printer can proceed. |
| Fault notification and diagnostics | Hardware Bus | Klipper receives failure promptly and applies its existing protection policy. |
| Side RFID/cache observation | Hardware Bus adapter when eligible | No arbitrary tag writing, raw UART service, or spool-management policy. |

## Process entry and reactor

`src/main.c` validates arguments and loads the recovery policy before opening the transport. Normal mode requires the UART, private socket, validated policies, and actual
transmitter-empty evidence. It does not select a printer model or infer device
capabilities from a board. An optional inherited readiness descriptor receives
one nonblocking newline after transport and watchdog initialization, independently
of the first client. The authenticated client supplies its actual configured
address masks during HELLO; those masks and fresh wire verification constrain
later device operations. The emulator protocol mode and synthetic PTY test path are explicitly limited to their respective test environments.

`bus_init()` in `src/daemon.c` establishes exclusive ownership, the journal, UART, listener, monotonic timer, parser, and reactor descriptors. On failed initialization, the daemon closes acquired resources instead of granting readiness. `bus_run()` uses an epoll loop to receive local client events, UART input/output events, timer expiry, and watchdog requests; `bus_close()` releases the resources and journal.

The reactor is the serial authority for state transitions. It does not delegate transmission to a second serial worker. The watchdog and diagnostic writer run separately, not as parallel UART owners.

## Runtime state

`struct bus` in `src/daemon.h` contains shared state; each client has its own bounded requests and output queue.

| State | Contents and purpose |
| --- | --- |
| `clients[]` | Four local client slots; each has an independent generation, authentication state, context, eight typed work slots (four reserved for critical work), and 16 outbound slots. |
| `lease` | One active transaction: owner, generation, request, adapter description, transmit and response state, deadlines, observed reply and closure evidence. |
| `cfs`, `inventory` | CFS lifecycle and identity observations. Per-device facts remain separate from transport state. |
| `session_token`, owner and revision | Exclusive multi-operation scope; unrelated work cannot use the session. |
| `journal`, quarantine | Crash-time scope and ambiguous response keys; admission checks consult these before transmission. |
| `epoch`, client/operation/path/identity generations | Bound permissions and results to the context that produced them. |
| `healthy`, `fault_reason`, counters | Latched transport status, failure classification, and diagnostic measurements. |

The active lease outlives the local request if cancellation or disconnection occurs after transmission. Releasing a client slot is not proof that a peripheral transaction has closed.

## Source map

Use the following files to follow a change across the native and Python sides:

| File or module | Implementation role |
| --- | --- |
| `src/main.c` | Program entry, mode and argument validation, policy configuration. |
| `src/daemon.c`, `src/daemon.h`, `src/internal.h` | Reactor, shared state, time, descriptors, event-loop internals. |
| `src/control.c`, `src/ipc.c`, `src/ipc.h` | Local admission, packet validation, typed request and reply dispatch. |
| `src/safety.c`, `src/safety.h` | Context validation and operation authority classification. |
| `src/scheduler.c` | Queues, lease transitions, deadlines, cancellation, closure, recovery. |
| `src/protocol.c`, `src/protocol.h` | Bounded frame parser, integrity checks, frame construction. |
| `src/inventory.c`, `src/cfs_lifecycle.c` | Discovery observations, stage progression, generation-scoped state. |
| `src/operation.c`, `src/motor.c`, `src/cfs_ops.c` | Typed operation description, adapter matching, safety and recovery observations. |
| `src/recovery_policy.c`, `config/recovery-v1.conf` | Versioned policy parsing and allowed recovery classes. |
| `src/journal.c` | Bounded same-boot persistent ownership and quarantine record. |
| `src/logger.c`, `src/watchdog.c` | Diagnostic sink and independent liveness. |
| Klipper: `klippy/extras/k2_hardware_bus_client.py`, `klippy/extras/k2_hardware_bus_context.py` | Klipper reactor integration, requests, context, sessions, faults. |
| Klipper: `klippy/extras/k2_hardware_bus_codec.py`, `klippy/extras/k2_hardware_bus_cfs.py` | Compatibility codec and CFS application adaptation. |
| Klipper: `klippy/extras/serial_485.py` | Compatible import and Klipper entry point. |
| `client/k2_hardware_bus.py` | Diagnostic client. |

The files are implementation paths in the native source or the companion Klipper repository. See [Peripheral lifecycle](lifecycle.md) for coordination and [Scheduling and recovery](scheduling-and-recovery.md) for the lease contract.
