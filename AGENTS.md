# K2 Unlocked Hardware Bus agent instructions

Hardware Bus is part of K2 Unlocked. Follow the [main AGENTS.md](https://github.com/carmanspb/k2-unlocked/blob/main/AGENTS.md). Prefer `../k2-unlocked/AGENTS.md` after verifying the sibling's Git remote is `carmanspb/k2-unlocked`. Use GitHub if the local file is unavailable. Report when neither source is accessible.

## Hardware Bus rules

- Keep peripheral UART ownership, typed device operations, and scheduling in Hardware Bus. Keep Klipper's motion, print protection, and standard MCU transport separate.
- Verify that `origin` identifies `carmanspb/k2-unlocked-hardware-bus`. Open standalone PRs against `develop`; follow [CONTRIBUTING.md](CONTRIBUTING.md).
- Keep resources bounded, stage transitions completion-driven, and failure propagation explicit. Preserve qualified hardware fixtures and distinguish host, emulator, and physical results.
- After implementation is available, run `make check`, `make check-faults`, `make sanitize`, and `make arm` for runtime changes. Do not claim native checks for documentation-only work.
- Keep architecture contracts in `docs/architecture/`. Do not commit raw captures, vendor firmware, private diagnostic data, device identifiers, credentials, or internal review records.
