# 04 — Audio streaming and synchronization

## Transport

The optional effects mixer runs on the game host. Audio uses separate loopback sockets, so the terminal graphics stream carries no audio samples. With audio disabled the game starts neither the mixer nor the listeners.

```text
Doom sound events → DMX decoder → 16-voice stereo mixer
                                      │
               ┌──────────────────────┴──────────────────────┐
               ▼                                             ▼
       Raw TCP on 127.0.0.1:1993                   HTTP + WS on 127.0.0.1:1994
               │                                             │
        Rex port forwarding                          rex open / browser
               ▼                                             ▼
      idrex_audio → CoreAudio                       PCM ring → AudioWorklet
```

[rex_sound.c](../src/rex_sound.c) reads DMX samples, excludes their leading and trailing padding, resamples to 22,050 Hz, and caches decoded effects. The mixer pans voices into a stereo accumulator and soft-clips loud mixes. The backend disables music. The build patch for `S_ChangeMusic` skips song lookups when no music device is active, so Hacx can start without Doom II's title and level music. The pinned engine does not apply Hacx's embedded DeHackEd changes, so gameplay can differ from Hacx 1.2.

The producer sends one 20 ms chunk of 441 stereo frames every 20 ms. Each chunk is 1,764 bytes of interleaved signed 16-bit little-endian PCM. A monotonic clock limits scheduling drift and resets the schedule after long stalls. The mixer releases its voice lock before calling the network sink.

[rex_audio_srv.c](../src/rex_audio_srv.c) accepts up to eight connections per listener. Reads, writes, and accepts use nonblocking sockets. HTTP headers and body bytes resume at the last write offset. WebSocket audio starts only after the full upgrade response has been sent. Each binary message carries a 32-bit sequence number, a 32-bit monotonic server timestamp in milliseconds, and the PCM chunk. The native stream contains the raw PCM bytes alone.

A slow client can miss a chunk when the socket accepts no bytes. A partial audio packet closes that connection to prevent framing errors. Shutdown stops and joins the mixer, clears the sink, and stops the listener thread. Setting `--audio-pcm-port 0` or `--audio-ws-port 0` disables that listener. The listeners bind independently. If neither is available, startup fails before the game takes over the terminal. `--audio-open` needs a WebSocket listener and leaves PCM disabled unless a port was requested explicitly. The browser uses a free loopback port if the default is busy. Explicit ports are never silently substituted. The launcher opens only a URL bound by this process.

## Receivers

| Behavior | Native macOS | Browser |
| --- | --- | --- |
| Source | [idrex_audio.c](../src/idrex_audio.c) and [audio_playback.c](../src/audio_playback.c) | [player.html](../web/player.html), embedded by the Makefile |
| Output | Three 20 ms AudioQueue buffers by default, or direct CoreAudio output with `--low-latency` | AudioWorklet with linear interpolation to the browser's sample rate |
| Start | `idrex_audio --port 1993` | `idrex --audio-open`, then click **Start Audio** |
| Manual buffer | `--buffer-ms N` from 20 to 500 ms | Disable automatic adjustment and select 40 to 160 ms |
| Diagnostics | `--no-output` measures transport without opening an audio device. `--duration N` limits the run. | The player shows buffer depth, packet rate, jitter, gaps, underruns, and overruns. |

Both receivers start in automatic mode with a **120 ms target**. Six 20 ms packets normally arrive over just 100 ms. On each new connection, the default native and browser players fill to the target and wait for one more packet or 20 ms, whichever comes first. Manual playback and refills after an underrun start as soon as the target is full.

[The native policy](../src/audio_jitter.h) and the browser's `adapt` function respond to each late arrival before queuing its samples. Each full 10 ms beyond the expected 20 ms interval calls for another 20 ms above the 40 ms minimum, up to 160 ms. An underrun requests at least one step up, subject to the same ceiling. Early catch-up packets never raise the target. Four consecutive windows of 50 intervals with lower demand and no underruns let the target fall by 20 ms. The reported jitter percentiles still describe absolute timing deviations. A small percentile can hide a gap long enough to drain the queue.

The native receiver starts CoreAudio before connecting and reports how long startup took. Starting the device can take longer than the entire jitter buffer. The device plays silence until enough samples arrive. It stays active during connection retries, so use `--connect-timeout` to bound the wait. Callbacks returning buffers during shutdown do not count as playback underruns. With `--no-output`, the receiver skips device setup entirely.

During playback, interpolation adjusts consumption by up to 0.5% based on the distance from the target. Automatic mode estimates how much audio will remain after each output callback. This excludes the current output block. Automatic playback normally keeps at most 220 ms of audio and discards only the oldest samples above that limit. This lets the queue drain gradually when the target falls. Gaps longer than the available audio can still interrupt playback. Manual mode normally trims back to the selected target if the queue exceeds it by more than 60 ms.

The buffer target describes only the receiving queue. Mixing, tunnel traffic, and device scheduling add latency. Reducing video traffic with `--fps 25` can help on a congested link.

### Direct Mac output

`idrex_audio --low-latency` lets the default output AudioUnit request samples directly, bypassing the three queued output buffers. The [packet inbox](../src/audio_inbox.h) passes original arrival times and PCM to the device callback without taking a lock. Reconnecting invalidates pending packets. If AudioUnit setup fails, the receiver reports the failure and starts AudioQueue.

When the device block size differs from a network packet, the receiver can begin playback partway through a block. Smaller blocks allow one extra packet at startup unless jitter has already raised the target. Automatic mode leaves room for a partial packet during bursts (240 ms total for small blocks) and corrects a deficit faster within the same 0.5% limit. Large blocks get extra space for packets that arrive between callbacks. In manual mode the effective minimum for these devices is one output block plus one packet. Leave automatic adjustment on when testing latency over a tunnel.

## Recovery and lifetime

The native client retries by default. `--connect-timeout N` limits how long it waits for the first complete packet of a new stream. The default is unlimited, or 15 seconds with `--exit-on-eof`. An established stream with no complete packet for five seconds is treated as disconnected. On reconnection both receivers discard the previous stream’s buffered audio and restart adaptation. The native client also discards any partial packet. `--exit-on-eof` stops the receiver after the established stream ends.

The browser starts a five-second watchdog for complete packets and retries a disconnected socket up to six times, with delays from 250 ms to four seconds. A valid packet clears the retry count. Stop and page exit cancel pending timers, close the socket, and release the audio context. Safari may suspend playback when a tab moves into the background.

The [Rex launcher](../rex/idrex.lua) prefers native audio on supported Mac clients with a receiver and a process launcher. It starts the game with `--audio-pcm-port auto --audio-ws-port 0`. The host binds a free loopback port and announces it in a `pcm.<port>` child record of the game block’s Rex program status. The supervisor reads that record even on servers without process port inspection. Local receivers connect directly. For a remote game, `rex forward open --url-only` allocates a free port on the client. The receiver starts only after Rex reports the bound loopback URL.

A block watcher stops both processes when the game closes. The supervisor retries a failed forward up to three times and connects a fresh receiver to the new local port. Without a session watcher the receiver uses `--exit-on-eof`. Other clients use the browser player. A host that lacks the requested audio options offers to start the game silently.

## Historical measurements

The original five-second Freedoom E1M6 runs used a fixed 70 ms target, four to eight active voices, and no server-side drops. These are baseline transport measurements. See the [release checks](05_release_checks.md#concurrent-native-audio) for measuring latency at the speakers.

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
