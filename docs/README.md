# iDRex design notes

| Document | Scope |
| --- | --- |
| [Architecture overview](ARCHITECTURE.md) | Process boundaries, source map, and historical Rex measurements |
| [01 — Terminal and runtime](01_tty_and_runtime.md) | Terminal setup and restoration, game hooks, WAD discovery, save identity, and installation |
| [02 — Video rendering](02_video_rendering.md) | Frame pacing, Kitty Graphics, synchronized output, aspect ratio, backpressure, ANSI fallback, and timing counters |
| [03 — Input and Rex integration](03_input_and_rex_integration.md) | Kitty and legacy keyboards, text entry, program status, the launcher, and telemetry panes |
| [04 — Audio streaming and synchronization](04_audio_streaming_and_sync.md) | Loopback transports, the mixer, adaptive buffering, clock correction, and reconnection |
| [05 — Release checks](05_release_checks.md) | Build identity, bundled game checks, installed files, and a remote playtest |

[Setup and regression tests](../README.md) cover the build and local test environment.
