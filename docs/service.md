# Runtime service contract

The native executable accepts the ordinary service mode:

```text
k2-hardware-bus --serve TTY SOCKET --model plus|pro --policy PATH --log-file PATH
```

The installed OpenRC service resolves the verified factory model, creates
the private socket directory and a dedicated persistent log directory, and
starts the daemon as the same service account as its Klipper client. The
service definition, configured recovery policy and model selection are owned
by K2 Unlocked Platform Services, not this repository. The packaged executable
does not choose an implicit UART or configuration. No emulator flag is used
for a physical service.

The log directory is `logs/hardware-bus` beneath the persistent printer
data logs root, mode 0750 and owned by `klipper:klipper`. Summary files
and dated rotations use mode 0640. Moonraker can download them through
its existing supplementary Klipper group, without write access. The
process retains its private umask for other files; no unrelated log,
socket, journal or diagnostic is made group-readable.

The daemon has exclusive UART ownership, actual transmit-empty closure checks,
one authorized Klipper principal and bounded request scheduling. Unsupported
model or invalid policy fails before normal traffic. Klipper supervises
motion and receives typed transport failures; never retry an ambiguous
mutation.

The local `config/recovery-v1.conf` is a sample for native tests only; package
assembly never installs it. Lab modes and fault shims are isolated test
interfaces, never production launch commands.
