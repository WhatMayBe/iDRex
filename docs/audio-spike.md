# iDRex Audio Spike (`spike/audio`)

Because Rex 1.0.1 has no PTY audio escape sequence or native audio block type,
audio rides out-of-band over `com.superlogical.tunnel` (Rex's `/api/data`
WebSocket). This spike implements one shared server-side PCM producer and
compares two client playback paths:

- **Spike A — Browser (`rex open` + Web Audio API `AudioWorklet`)**
- **Spike B — Native macOS (`rex forward` + CoreAudio `idrex_audio` / `ffplay`)**

## Architecture

```text
┌──────────────────────── Rex Server (local or jd-m2-14) ────────────────────────┐
│  [idrex --audio]                                                               │
│    ├─ Doom i_sound.h -> src/rex_sound.c (16-ch stereo DMX mixer, 20 ms tick)   │
│    │    22.05 kHz, stereo, S16LE PCM (441 frames = 1,764 B/chunk = 88.2 KB/s)  │
│    └─ src/rex_audio_srv.c                                                      │
│         ├─ 127.0.0.1:1994  HTTP + RFC 6455 WS (AudioWorklet player)  [Spike A] │
│         └─ 127.0.0.1:1993  Raw TCP S16LE PCM                         [Spike B] │
└───────────────────────────────┬────────────────────────────────────────────────┘
                                │ com.superlogical.tunnel (/api/data WebSocket)
             ┌──────────────────┴──────────────────┐
             ▼                                     ▼
  [Spike A: Browser tab]               [Spike B: macOS idrex_audio]
  rex open http://127.0.0.1:1994       rex forward new -L 1993:127.0.0.1:1993
  AudioWorklet + linear resample       AudioToolbox AudioQueueNewOutput
  (Mac Safari/Chrome + iOS Safari)     (70 ms jitter buf, zero browser tab)
```

### Shared Producer Details
- Replaces upstream `i_sound.o` (which carries an unused `#include <SDL_mixer.h>`)
  directly with [`src/rex_sound.c`](../src/rex_sound.c) — zero SDL deps and zero
  edits to `third_party/doomgeneric`.
- Decodes Doom's format-`0x0003` DMX SFX lumps (strips 16-byte DMX lead/trail
  padding, linearly resamples 8-bit unsigned mono to 22.05 kHz signed 16-bit PCM).
- Drift-free `CLOCK_MONOTONIC` 20 ms mixer `pthread` with 16 stereo-panned voices
  and gentle soft-clipping above ~75% full scale so loud 6–8 voice firefights
  don't harshly crackle.
- Opt-in only (`--audio`): when omitted, zero background threads or sockets start.
- Non-blocking `send()` with `SIGPIPE` ignored and `TCP_NODELAY`: a slow or
  disconnected audio client drops a frame rather than stalling Doom.

## Empirical Benchmarks (Real Freedoom E1M6 Demo — 100% Non-Silent SFX)

Measured over 5-second windows against live Freedoom E1M6 combat (4–8 active
voices, `0` server-side client drops).

### Local (`127.0.0.1`)

| Spike | Throughput | Buffer | Jitter p50 / p95 / max | Gaps / Underruns | Non-silent |
|---|---:|---:|---:|---:|---:|
| **A: HTTP + WS (`1994`)** | 87.0 KB/s (50.1 pkt/s) | 70 ms target (UI slider 40–160 ms) | **2.88 / 14.62 / 24.00 ms** | 0 gaps | 100.0% |
| **B: CoreAudio `idrex_audio` (`1993`)** | 86.4 KB/s | 60–80 ms (`--buffer-ms 70`) | **1.91 / 8.70 / 14.25 ms** | 0 ur / 0 ov | 100.0% |

### Remote (`jd-m2-14` over `rex -S jd-m2-14 forward new` → `com.superlogical.tunnel`)

| Spike | Throughput | Buffer | Jitter p50 / p95 / max | Gaps / Underruns | Non-silent |
|---|---:|---:|---:|---:|---:|
| **A: HTTP + WS (`11994 → 1994`)** | 86.9 KB/s (50.1 pkt/s) | 70 ms target | **4.29 / 11.96 / 23.17 ms** | 0 gaps | 100.0% |
| **B: CoreAudio `idrex_audio` (`11993 → 1993`)** | 86.0 KB/s | 80–100 ms (`--buffer-ms 70`) | **3.98 / 11.22 / 38.27 ms** | 0 ur / 0 ov | 100.0% |

## Side-by-Side Comparison

| Dimension | Spike A (`rex open` + `AudioWorklet`) | Spike B (`rex forward` + `idrex_audio`) |
|---|---|---|
| **Latency budget** | ~20 ms mix + ~5–20 ms WS/tunnel + 70 ms buf + ~10–15 ms browser out ≈ **105–125 ms** (slider down to ~75 ms on LAN) | ~20 ms mix + ~5–15 ms tunnel + 70 ms buf + ~20 ms AudioQueue ≈ **115 ms** (`--buffer-ms 40` cuts to ~80 ms) |
| **Jitter resilience** | `70 ms` buffer comfortably absorbs 23 ms max spike (`0` gaps) | `70 ms` buffer absorbs 38 ms max spike (`0` underruns / `0` overruns) |
| **Setup ergonomics** | **Best**: zero client install; `idrex --audio-open` auto-forwards via `rex open`. Needs 1 browser tab + 1 click on **Start Audio** (autoplay policy). | Requires `rex forward new -L 1993:127.0.0.1:1993` + running `idrex_audio`, but zero browser tab. |
| **iOS compatibility** | Works on **Rex for iOS** via `rex open` → Safari (`AudioWorklet` on `127.0.0.1` secure context + 22.05→48 kHz resample; note iOS may suspend Safari audio if backgrounded). | **macOS-only** (CoreAudio daemon). |
| **Quick baseline** | N/A | `ffplay -nodisp -f s16le -ar 22050 -ch_layout stereo -i tcp://127.0.0.1:1993` (works, though FFmpeg 8 uses `-ch_layout stereo` instead of `-ac 2` and adds higher/unpredictable buffering). |

## Recommendation

Keep **both** sinks on top of the shared `rex_sound.c` producer — raw TCP adds
only ~80 lines alongside HTTP/WS:
- Default interactive UX to **Spike A (`--audio-open`)** for zero-install Mac +
  iOS playback with live jitter tuning.
- Keep **Spike B (`idrex_audio`)** for macOS users who prefer zero browser tabs.

## How to Try Both

### Build
```sh
make -j8
```

### Spike A (Browser `AudioWorklet` — zero client install)
```sh
# Local or inside a remote Rex session:
./idrex --audio-open -iwad wads/freedoom1.wad
# Click "Start Audio" in the opened browser tab.
```

### Spike B (Native CoreAudio — no browser tab)
```sh
# 1. Start idrex with audio on the local or remote Rex host:
./idrex --audio -iwad wads/freedoom1.wad

# 2. If running on jd-m2-14, forward port 1993 locally:
rex -S jd-m2-14 forward new -L 1993:127.0.0.1:1993

# 3. Play on your Mac:
./idrex_audio --port 1993 --buffer-ms 70
```

### Flags added in `spike/audio`
- `--audio` — enable SFX mixer and bind `127.0.0.1:1993` (TCP PCM) + `127.0.0.1:1994` (HTTP/WS)
- `--audio-pcm-port PORT` — override TCP PCM port (`0` disables; implies `--audio`)
- `--audio-ws-port PORT` — override HTTP/WS port (`0` disables; implies `--audio`)
- `--audio-open` — implies `--audio` and spawns `rex open http://127.0.0.1:<ws_port>`
