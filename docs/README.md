# iDRex Design Docs

Concise architecture notes for each major area of **iDRex (`idrex`)**, grounded in the real codebase and Rex 1.0.1 measurements.

| Doc | Scope |
| --- | --- |
| [Architecture Overview](ARCHITECTURE.md) | High-level system diagram, key design decisions, Rex 1.0.1 benchmarks, and worktree layout. |
| [01 — TTY & Runtime](01_tty_and_runtime.md) | Two-pipe PTY model, `/dev/tty` stream isolation, raw `termios`, macOS `select(2)` vs `poll(2)`, `SIGWINCH`, 6-hook `doomgeneric` seam, IWAD auto-discovery, build/install. |
| [02 — Video Rendering](02_video_rendering.md) | Native `320×200` Kitty Graphics pipeline (`zlib` `o=z`, `t=d`, `i=1`, `q=2`), `DEC 2026`, `4:3` CRT placement, FNV-1a skip, backpressure drop, `--halfblock`, telemetry, benchmarks. |
| [03 — Input & Rex Integration](03_input_and_rex_integration.md) | Kitty Keyboard `CSI > 11 u` (why bit 3 matters), physical-key refcounting, 120 ms legacy fallback, `OSC 7501` status HUD, cross-host `rex/idrex.lua`, SSH tunnel hygiene. |
| [04 — Audio Streaming & A/V Sync](04_audio_streaming_and_sync.md) | Out-of-band PCM over `com.superlogical.tunnel`, DMX mixer (`spike/audio`), Spike A (`AudioWorklet`) vs Spike B (`CoreAudio`), benchmarks, and A/V sync design (`10 ms` + adaptive jitter + PLL). |
