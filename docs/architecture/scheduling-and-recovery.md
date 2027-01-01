# Scheduling and recovery

The scheduler arbitrates eligible work from local clients. Critical work has priority at legal transaction boundaries. Ordinary work uses bounded queues; work cannot bypass an active wire lease.

## Transaction lifecycle

`src/scheduler.c` takes admitted work through idle, transmission, transmitter drain, reply collection, and closure. The parser validates incoming frames before matching them to the admitted operation. A response must match the expected operation and current scope. Transmission completion and response closure are distinct.

Operation-specific descriptions in `src/operation.c` connect device rules to the generic scheduler. The scheduler enforces ownership, deadlines, context, and wire closure; the adapters determine which operations are supported and how their replies are interpreted.

## Recovery

The version-1 `config/recovery-v1.conf` policy maps supported read classes to permitted recovery flags. `prevalid` enables bounded handling before a valid response; selected healthy routine observations (periodic motor protection, CFS state, and optional side-cache reads) also allow `complete-trailing-noise` and `finite-chatter`. The parser rejects invalid policy entries. The policy cannot grant mutation authority, change immutable transaction deadlines, weaken response matching, or override verified wire closure.

The daemon executes one admitted transmission. A deferred request has not transmitted; an admitted ambiguous outcome fences affected work. READ_FENCED refuses a later request before transmission. Neither result authorizes a blind same-key repeat. Recovery can accept a valid response within the original transaction and closure boundary. Uncertain mutations are never replayed implicitly.

`src/journal.c` records bounded transaction ownership in protected runtime storage. Dirty or ambiguous ownership does not become clean merely because a process restarts. Process-crash recovery within a boot is distinct from physical power loss or remote controller reset.

An ambiguous or fenced response is a typed request result, not a successful reply. Klipper applies its motion protection policy to unverified protection observations. Unrecoverable transport or ownership faults are separate daemon-level fault events.
