# 04 — Audio Streaming and A/V Sync

> **Status:** Audio streaming currently lives on the `spike/audio` branch/worktree (`../spike-audio/`) and has **not** yet been merged into `main`. All code references below point to files on `spike/audio` (e.g. [src/rex_sound.c](https://github.com/WhatMayBe/iDRex/blob/spike/audio/src/rex_sound.c)).

## 1. Why Audio Runs Out-of-Band

Rex 1.0.1 has no PTY escape sequence for audio and no native audio block type. To keep `iDRex` working cleanly over local and remote Rex sessions without modifying Rex itself, audio rides **out-of-band** over `com.superlogical.tunnel` (Rex's `/api/data` WebSocket tunnel), alongside the Kitty graphics video stream.

```text
+----------------------- Rex Server (local or jd-m2-14) -----------------------+
| idrex --audio                                                                |
|   |- Doom i_sound.h -> src/rex_sound.c (16-ch DMX mixer, 20 ms tick)         |
|   |    22.05 kHz, stereo, S16LE PCM (441 frames = 1,764 B = 88.2 KB/s)       |
|   `- src/rex_audio_srv.c (non-blocking loopback listeners)                   |
|        |- 127.0.0.1:1994  HTTP + RFC 6455 WS  (AudioWorklet)     [Spike A]   |
|        `- 127.0.0.1:1993  Raw TCP S16LE PCM                      [Spike B]   |
+---------------------------------------+--------------------------------------+
                                        | com.superlogical.tunnel (/api/data WS)
                 +----------------------+----------------------+
                 v                                             v
   [Spike A: Browser tab]                        [Spike B: macOS idrex_audio]
   rex open http://127.0.0.1:1994                rex forward new -L 1993:...
   AudioWorklet + linear resample                AudioToolbox AudioQueue
   (Mac Safari/Chrome + iOS Safari)              (70 ms jitter buf, no tab)
```

## 2. Shared Server-Side Producer

Both playback paths share one server-side audio engine ([src/rex_sound.h](https://github.com/WhatMayBe/iDRex/blob/spike/audio/src/rex_sound.h), [src/rex_sound.c](https://github.com/WhatMayBe/iDRex/blob/spike/audio/src/rex_sound.c), [src/rex_audio_srv.h](https://github.com/WhatMayBe/iDRex/blob/spike/audio/src/rex_audio_srv.h), [src/rex_audio_srv.c](https://github.com/WhatMayBe/iDRex/blob/spike/audio/src/rex_audio_srv.c)):

- **Zero SDL dependencies:** Replaces upstream `i_sound.o` directly (skipping its unused `#include <SDL_mixer.h>`) with zero edits to `third_party/doomgeneric`.
- **DMX SFX decoding:** `decode_dmx_lump()` parses Doom format-`0x0003` lumps, strips the 16-byte DMX lead and trail padding (`data + 24`, `length - 32`), converts unsigned 8-bit mono (center `128`) to signed 16-bit PCM, and linearly resamples to 22,050 Hz (`REX_AUDIO_RATE`).
- **16-channel stereo mixer:** `NUM_MIX_CHANNELS` (`16`) voices using Doom's `0..254` stereo separation range, scaled with slight headroom.
- **Soft-clipping** (gentle compression instead of harsh flat-top distortion): Samples above ~75% full scale (`24576`) curve smoothly toward `32767` via `24576 + (excess * 8191) / (excess + 8191)`, preventing crackle during 6–8 voice firefights.
- **Drift-free 20 ms pacing:** A `CLOCK_MONOTONIC` thread (`mixer_thread_main`) ticks every `20 ms` (`441` stereo frames = `1,764 B` = `88.2 KB/s`) and resyncs cleanly if suspended/stalled. Music callbacks are currently no-op stubs (spike targets low-latency SFX).
- **Opt-in only:** Controlled by `--audio` (`rex_sound_set_enabled`). Default `idrex` starts zero background threads or sockets.
- **Non-blocking delivery:** `rex_audio_srv_push_pcm()` ignores `SIGPIPE`, enables `TCP_NODELAY`, and writes via non-blocking `send()` (`write_nonblock_all`). A slow client drops a frame (`client_drops`) rather than stalling Doom. Partial WebSocket writes close the socket cleanly so framing stays valid.
- **WebSocket framing:** Serves unmasked RFC 6455 binary frames (`0x82`, `0x7E`) using a minimal built-in SHA-1 (`sha1_digest`) for `Sec-WebSocket-Accept`, each prefixed by an 8-byte header (`uint32_t seq` + `uint32_t now_ms` from `rex_tty_now_ms()`).

## 3. Client Paths: Spike A vs Spike B

| Dimension | Spike A — Browser (`rex open`) | Spike B — Native macOS (`rex forward`) |
|---|---|---|
| **Transport / port** | HTTP + WebSocket on `127.0.0.1:1994` (`REX_AUDIO_DEFAULT_WS_PORT`) | Raw TCP S16LE PCM on `127.0.0.1:1993` (`REX_AUDIO_DEFAULT_PCM_PORT`) |
| **Player** | Self-contained HTML page (`GET /`) + **AudioWorklet** (`PcmRingProcessor` — a dedicated browser audio thread) with linear resampling to device rate | [src/idrex_audio.c](https://github.com/WhatMayBe/iDRex/blob/spike/audio/src/idrex_audio.c) using macOS `AudioToolbox` `AudioQueueNewOutput` (3 × 20 ms buffers, 1 s ring buffer) |
| **Default jitter buffer** | `70 ms` (live UI slider `40–160 ms`) | `70 ms` (`--buffer-ms 70`, configurable `20–500 ms`) |
| **Current latency budget** | ~20 ms mix + ~5–20 ms WS/tunnel + 70 ms buf + ~10–15 ms browser out ≈ **105–125 ms** | ~20 ms mix + ~5–15 ms tunnel + 70 ms buf + ~20 ms AudioQueue ≈ **115 ms** |
| **Setup ergonomics** | Zero client install; `idrex --audio-open` invokes `rex open`. Needs 1 tab + 1 click on **Start Audio** (browser autoplay policy). | Zero browser tab; requires `rex forward new -L 1993:127.0.0.1:1993` + `./idrex_audio`. |
| **Platform support** | Mac Safari/Chrome + **iOS Safari** (`127.0.0.1` secure context; iOS may suspend backgrounded Safari audio). | **macOS only** (CoreAudio). |
| **Quick baseline** | N/A | `ffplay -nodisp -f s16le -ar 22050 -ch_layout stereo -i tcp://127.0.0.1:1993` (FFmpeg 8 uses `-ch_layout stereo`, not `-ac 2`; higher/unpredictable buffering). |

> **CLI flags on `spike/audio`:** `--audio` (enable mixer + bind `1993`/`1994`), `--audio-pcm-port PORT` (`0` disables), `--audio-ws-port PORT` (`0` disables), `--audio-open` (implies `--audio` and spawns `rex open http://127.0.0.1:<ws_port>`).

## 4. Empirical Benchmarks & Recommendation

Measured over 5-second windows against live Freedoom E1M6 combat (4–8 active voices, `0` server-side drops). See [docs/audio-spike.md](https://github.com/WhatMayBe/iDRex/blob/spike/audio/docs/audio-spike.md) on `spike/audio` for full commands.

### Local (`127.0.0.1`)

| Spike | Throughput | Buffer | Jitter p50 / p95 / max | Gaps / Underruns | Non-silent |
|---|---:|---:|---:|---:|---:|
| **A: HTTP + WS (`1994`)** | 87.0 KB/s (50.1 pkt/s) | 70 ms target | **2.88 / 14.62 / 24.00 ms** | 0 gaps | 100.0% |
| **B: CoreAudio `idrex_audio` (`1993`)** | 86.4 KB/s | 60–80 ms (`--buffer-ms 70`) | **1.91 / 8.70 / 14.25 ms** | 0 ur / 0 ov | 100.0% |

### Remote (`jd-m2-14` over `com.superlogical.tunnel`)

| Spike | Throughput | Buffer | Jitter p50 / p95 / max | Gaps / Underruns | Non-silent |
|---|---:|---:|---:|---:|---:|
| **A: HTTP + WS (`11994 -> 1994`)** | 86.9 KB/s (50.1 pkt/s) | 70 ms target | **4.29 / 11.96 / 23.17 ms** | 0 gaps | 100.0% |
| **B: CoreAudio `idrex_audio` (`11993 -> 1993`)** | 86.0 KB/s | 80–100 ms (`--buffer-ms 70`) | **3.98 / 11.22 / 38.27 ms** | 0 ur / 0 ov | 100.0% |

**Recommendation:** Keep **both** sinks on top of `rex_sound.c` (raw TCP adds only ~80 lines). Default interactive UX to **Spike A (`--audio-open`)** for zero-install Mac + iOS playback, and keep **Spike B (`idrex_audio`)** for macOS users who prefer no browser tab.

## 5. Audio/Video Synchronization Design

Because audio and video travel over separate streams on the same tunnel, two distinct effects pull them out of sync:

1. **Static offset:** Video arrives in **~15–25 ms local / ~30–60 ms remote**, whereas current audio lands at **~105–125 ms**. Humans notice audio lagging video once the gap exceeds **~40–50 ms** (so gunshots feel slightly late today).
2. **Quartz crystal clock drift:** The server's `CLOCK_MONOTONIC` clock and the client's DAC (audio hardware) clock naturally differ by **~20–100 ppm** (~1.2–6 ms/min). Without correction, the **jitter buffer** (a small holding queue that absorbs network arrival wobble) slowly fills until it drops frames (clicks/pops) or drains until it underruns (glitches).

```text
Server (CLOCK_MONOTONIC)                     Client (DAC clock)
  mixer 10 ms ──► WS/TCP tunnel ──► jitter buf (~35 ms) ──► PLL (±0.5%) ──► speakers
                                          ▲                      │
                                          └── (buffered_ms - target_ms) ──┘
```

### Step 1 — Shrink Audio Latency (~55–65 ms total)
- Cut mixer chunks and `AudioQueue` buffers from **`20 ms → 10 ms`** (saves ~20–30 ms across producer + playback queue).
- Replace the fixed `70 ms` queue with an **adaptive `~35 ms` jitter buffer** that grows only when observed p95 jitter spikes and eases back down during calm periods.
- Result: **~55–65 ms** end-to-end audio latency — within **~25 ms** of video, well inside the ~40–50 ms perception threshold.

### Step 2 — Eliminate Clock Drift Without Clicks (PLL)
- Run a **PLL** (phase-locked loop — a tiny feedback loop that keeps playback rate matched to arrival rate) driving a micro-resampler in both `PcmRingProcessor` and `idrex_audio`.
- Nudge playback speed smoothly by up to **±0.5%** proportional to `(buffered_ms - target_ms)`.
- ±0.5% is inaudible in game SFX yet provides 50× headroom over typical 20–100 ppm crystal drift, holding buffer depth steady indefinitely with zero dropped or duplicated samples.

### Shared-SSH Bufferbloat Awareness
Video frames and audio packets share the same SSH/WebSocket tunnel. If video saturates link bandwidth, **bufferbloat** (queued video bytes piling up in tunnel/OS buffers) stalls audio behind large image frames. Keep video below link capacity — e.g. `--fps 25` over WAN — so audio stays uncongested.

### Why FPS Games Avoid Delaying Video
Holding video back to match audio adds input-to-photon lag, which makes aiming and dodging feel sluggish. Keep video as fast as possible by default; only expose an optional `--video-delay-ms` flag for high-latency Bluetooth headphones where audio lags by 150–250 ms.

### Future Lossy-WAN Path
TCP/WebSocket head-of-line blocking hurts both latency and sync when packets drop over cellular or congested Wi-Fi. For lossy WANs, move audio to **WebRTC + Opus over UDP** (packet-loss tolerant, ~20–40 ms codec/transport latency). Measure true round-trip time via **client-side WebSocket RTT pings**, not terminal DSR probes (`\x1b[5n` is answered locally by `libghostty` on Rex Server, not by the remote client display).
