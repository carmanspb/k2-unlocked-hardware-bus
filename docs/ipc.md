# Local Hardware Bus IPC v4

The daemon exclusively owns one UART. Klippy and the diagnostic client use a local Linux `AF_UNIX SOCK_SEQPACKET` endpoint with a private directory and same-effective-UID peer verification. The authenticated Klipper principal owns peripheral operations; diagnostic access is read-only. It has no network listener.

All integers are unsigned little-endian. A packet is at most 2048 bytes. The 16-byte header is `<2sBBBBHQ>`: magic "K2", version 4, kind, status, reserved zero, payload size, nonzero monotonic request ID. Unknown versions, invalid size, repeated IDs, and malformed packets are rejected. A completion uses kind 128 and the original request ID; status 0 means OK, 1 BUSY, 2 INVALID, 3 TIMEOUT, 4 AMBIGUOUS, 5 CANCELLED, 6 FAULT, 7 BLOCKED_LOADER (requires idle recovery), 8 DEFERRED, 9 READ_FENCED, 10 LEASE_CONFLICT (event protection verification not transmitted). Status 11 NOT_READY is a readiness cutoff, not an admitted timeout. Status 12 PERIODIC_CLOSED_SILENCE identifies a transmitted periodic kinematic protection read with no observed response bytes and verified wire closure in a ready printing context. ABI 1–3 peers are refused at HELLO; no mixed-version operation or fallback. Never interpret an uncertain mutation as a retryable timeout.

PERIODIC_CLOSED_SILENCE preserves the exact read fence and does not establish device health or position. The application may independently determine whether a controlled pause is safe. Older ABI 4 clients reject this new result and fail closed; a newer client must not infer it from ordinary TIMEOUT. Homing, active CFS path, changed authority, malformed or foreign traffic, and unverified closure do not qualify.

| Kind | Request payload | Successful response payload |
|---|---|---|
| 1 HELLO | Empty diagnostic role; or three bytes K, configured motor-address mask, configured belt-address mask for exclusive Klipper role | Empty for diagnostic role, otherwise `<QQQBBBB>` service instance, client generation, event watermark, verified motor mask, verified CFS mask, expected motor mask, expected belt mask (new client verified masks zero) |
| 2 INVENTORY | Configured target count (1–4) | Read-only lab inventory observation |
| 3 CANCEL | `<Q>` request ID | Empty; cancellation does not relinquish an already-transmitted physical lease |
| 4 PING | Empty | Current service/client generation pair for Klipper, empty diagnostic |
| 5 QUERY_STATE | Verified addressed CFS unit (1–4) | Validated raw CFS state response frame |
| 6 REQUEST | `<QQIBBB>` session token, safety revision, post-TX response budget ms, attempts ceiling, flags, reserved zero; then `<B12sB>` exact CFS mutation address, wire-verified UID, slot bitmask (zero for unscoped work); then bounded legacy body (addr, len, header, function, payload) | Validated full response frame; collections count and length-prefixed frames |
| 7/8 SESSION_BEGIN/END | `<QQQB>` token, context revision, client generation, priority hint | Empty |
| 9 CONTEXT | `<QQIQQQQQ>` client generation, context revision, flags, motor generation, CFS generation, operation epoch, path epoch, identity epoch | Empty |
| 10 HEALTH | Empty | Ten `u64`: service instance, TX, RX, invalid, unmatched, ordinary pending, critical pending, clients, session active, wire active |
| 11 CFS_INIT | `<QBBB>` revision, target, RFID insert policy, option bits (0 metadata, 1 retained-only observation); four `<B12s>` known-address reservations | Snapshot described below |
| 12 QUIESCE | `<QQ>` client generation and current revision | Empty only when verified idle, no session/active/queued work |
| 13 CFS_RECLAIM | Revision `u64` and four `<B12s>` exact lost identities verified against retained map | One-byte recovered mask; ambiguous topology is failure |

REQUEST flags: bit0 idle-only atomic admission, bit1 bounded priority hint, bit2 collection, bit3 periodic protection, bit4 unexpected kinematic protection event verification, bit5 XY driver readiness. The adapter, not the caller hint, derives critical class, scope and wire response rules. A BUSY result never represents a transmitted timeout. The service does not replay uncertain requests automatically. The upstream caller remains responsible for explicit policy, within current authorized state.

Event verification (bit4) is restricted to the exact kinematic motor protection singleton (0x81–0x84, function 0x0c, payload 0x0b, one attempt, source 250 ms response class, no session/collection/idle-only/periodic flag), ready terminal motor context outside homing/startup. A no-payload LEASE_CONFLICT completion is only emitted before TX when an adapter-declared extended operation already owns transmitted, unresolved wire bytes. Process the normal bounded UART RX batch before deciding; a matched terminal in the processed batch or closing is not an unresolved transaction. Unparsed backlog cannot indefinitely defer verification and is not proof of either terminal absence or confirmed fault. An ordinary short lease, queue, quiet guard or session alone is not a conflict. No lease preemption or physical stop confirmation follows from this result.

Context flags: idle (0), printing/paused (1), homing (2), CFS path operation (3), motor startup (4), verified strap held (5), verified strap restored (6), side reader eligible (7), startup terminal (8), shutdown (9), paused (10), exact reclaim physically safe (11), one-hot CFS release address (12–15), independent motor terminal (16), independently verified motor-ready application state (17). Context is authoritative only from the authenticated Klipper principal using actual current module state; a host claim alone is not wire identity or physical closure proof.

CFS_INIT snapshot starts `<BQQB>`: lifecycle phase (4 settled, 5 failed, 6 retained identity changed, 7 authority cancelled, 8 loader blocked, 9 expired), service instance, inventory generation, verified count. Four addressed records follow. Each is `<8B12s>`: wire-verified, policy fact, presence fact, hub fact, cache fact, slot mask, hub mask, mode, UID; then `<H>` cache-frame length and exact bounded cache frame if observed. A verified identity is not universal printer/path readiness.

Kind 129 CFS_PROGRESS is unsolicited but tied to the active CFS_INIT or CFS_RECLAIM request ID. It carries `<QQQQB>` service instance, inventory generation, client generation, contiguous per-operation sequence, verified mask; four fixed 12-byte UID fields follow. Unknown/unverified entries are zero. The client checks generation, sequence and identity uniqueness; a progress event does not complete the request. A final terminal snapshot is still required.

The service socket rejects a second Klipper principal. An acknowledged quiesce permits a clean disconnect, with new client generation and fresh physical observations required on reconnect. Unexpected principal loss is a transport fault, not an implicit quiesce. A transient blocked control send enters a bounded FIFO; sustained backlog or expired control delivery faults rather than blocking the reactor; the Klipper client invalidates readiness and uses its existing fault paths.

## Capability registration and identity

Normal mode verifies real UART transmit closure and starts without a model
selection. The authenticated Klipper principal declares configured lanes in
HELLO: motor bits 0–3 represent addresses 0x81–0x84, X/Y bits are required by
the existing motor configuration, and optional belt bits 0–1 represent
0x21–0x22. The daemon rejects unknown masks, returns the accepted masks in its
initial snapshot, and keeps them immutable for that client generation.
Capability declaration is not device presence: mutation and runtime
operations still require current wire verification. A clean disconnect
revokes capability and verified state before another principal can register.
Explicit isolated fixtures may constrain a declared mask; the one-byte legacy
test HELLO is not admitted in normal mode. Native lifecycle is the exclusive
topology assignment owner. Reclaim cannot adopt a different UID or assign
a new identity during a retained job.

For HEALTH, an optional request byte 1 selects an extended diagnostic
response (14 u64 values): the original ten fields followed by maximum
ordinary queue age, maximum critical queue age, maximum wire lease age
(all nanoseconds), and expired queued-item count. Byte 2 selects 19
values: the preceding fields plus recovered reads, recovered periodic
reads, pre-TX deferred requests, fenced reads and finite-chatter closures.
Byte 3 selects 23 values: those fields plus trailing CRC closures, log
sink flags, dropped log records and rotation conflicts. The ordinary queue ceiling is the largest source-defined four-slot forced RFID lease
(760 seconds) plus existing 1-second control budget. Critical pending and
protected session lifetime use a separate source-cadence queue ceiling
(60 seconds, not a physical motor deadline); expiration is a typed
fail-stop, not permission to preempt a remotely occupied wire. Expired
ordinary queued work completes CANCELLED without TX. Control heartbeats do not
extend physical leases. Kind 130 FAULT_EVENT is best-effort immediate
delivery before a detected normal transport failure closes the connection:
`<QQQQB>` service instance, client generation, active request (0 absent),
active session (0 absent), typed reason (1 UART RX, 2 UART TX, 3 TX
deadline, 4 no safe wire closure, 5 control delivery, 6 owner loss, 7
internal, 8 critical queue/session deadline, 9 uncertain admitted CFS motion, 10 CFS topology could not be verified
after an admitted mutation, 11 unverified trailing event). The fatal event ID is the next
connection event sequence after the HELLO watermark. A stalled reactor may be unable to send this event; independent
watchdog closes descriptors and the client uses its existing EOF/fault path.

A global loader-to-app transition invalidates the affected CFS topology,
not the service or authenticated Klipper connection. Within the same
pending lifecycle request the service first publishes a zero verified
mask, then advances the inventory generation exactly once and publishes
another zero-mask snapshot before new app identity evidence. The
client accepts only this contiguous sequence with unchanged service and
client generations. Nonzero first snapshot in a new generation,
regressed/skipped generation, stale request or event sequence are
protocol faults. A settled terminal snapshot must agree with the latest
verified scope; reclaim success cannot claim an address absent from
validated progress. The allocation counter is monotonic across
subsequent independent lifecycle requests.

Raw diagnostic INVENTORY/QUERY_STATE wire operations are allowed only in the
separate read-only laboratory mode, never alongside a Klipper owner in the
normal or integrated emulator service. Telemetry remains read-only. Context generation changes
revoke native CFS capability; an exact retained UID/address A2 observation
re-establishes scope before further mutations. The operation/path/identity
epochs advance with explicit revocation before state changes, and admission
checks both current generations and the exact independent scope.

An admitted CFS feed/unload/tracking mutation without a verified result
quarantines the affected device and produces reason 9, which invalidates
Klipper transport/path readiness and invokes existing protective shutdown.
An explicit device-declared error and a standby read timeout remain their
original typed results. The shutdown does not prove that remote feeder
motion has physically stopped.

## Driver readiness and topology cutoffs

Flag bit5 is restricted to the addressed X/Y control-query singleton with one attempt and no session or additional operation flags except priority. Admission requires verified motor identity, restored strap, and current idle startup or actual homing authority with motor-ready state. The operation completes when a fully valid three-boolean response reports active enable input and controller and driver enabled. A uniquely matched explicit not-ready observation may continue only after verified clean lease closure, with the original service-configured deadline and current scope. No retries follow malformed, missing, ambiguous or fenced responses. Cutoff without active unresolved wire work returns NOT_READY, not verified readiness.

The service-configured CFS topology cutoff prohibits further lifecycle admission after expiry. Already admitted operations retain normal closure and fault semantics. A clean expired init returns terminal phase 9 with verified count zero; a clean expired reclaim returns NOT_READY without adopting new identities or revoking unrelated verified addresses. Unverified assignment or global transition invalidates topology and follows the protective fault path. Topology completion does not establish physical filament path readiness.
