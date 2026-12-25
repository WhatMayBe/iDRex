# Video Rendering Pipeline

`idrex` renders native `320×200` Doom frames (`fb_scaling=1`) into Rex via the Kitty Graphics Protocol, letting `libghostty` handle GPU scaling and compositing. [kitty_gfx.c](../src/kitty_gfx.c) formats the frames and [video_rate.c](../src/video_rate.c) controls the optional adaptive pacing and compression.

## 1. End-to-End Pipeline

[`../Makefile`](../Makefile) compiles with `-DDOOMGENERIC_RESX=320 -DDOOMGENERIC_RESY=200`, keeping Doom's software renderer at its native `320×200` (`fb_scaling=1` in upstream `i_video.c`). Sending raw source pixels instead of CPU-upscaled frames keeps payload size small and avoids wasted work on remote links.

```text
DG_ScreenBuffer (320×200, 0x00RRGGBB, 256 KB)
   │
   ├─▶ Same visible pixels as last accepted frame? ──▶ skip (unless resizing)
   │
   ├─▶ Frame pending or PTY full? ──▶ drop and retry on a later draw
   │
   ▼  pack RGB (drop unused high byte)
RGB24 buffer (192,000 B / 187.5 KiB)
   │
   ▼  [kitty mode]                             ▼  [--halfblock mode]
compress2(..., level 1 or 3)                24-bit ANSI FG/BG + '▀' (U+2580)
(only if zlib shrinks payload; o=z)         with per-row color delta suppression
   │                                           │
   ▼                                           │
base64 encode (no line wrap, '=' padded)       │
   │                                           │
   ▼                                           │
4 KB Kitty APC chunks (\x1b_G...;\x1b\\)       │
   └──────────────────┬────────────────────────┘
                      ▼
       \x1b[?2026h ... \x1b[?2026l  (DEC 2026 atomic swap)
                      ▼
       one pending frame → /dev/tty
```

## 2. Reusable buffers

`kitty_gfx_create()` in [`../src/kitty_gfx.c`](../src/kitty_gfx.c) preallocates the renderer's scratch buffers. The terminal also retains a separate buffer for the single frame currently being delivered.

| Buffer | Capacity | Purpose |
|---|---|---|
| `previous_pixels` | `width × height × 4` (`256,000 B`) | Exact copy of the last accepted framebuffer |
| `rgb24_buf` | `width × height × 3` (`192,000 B`) | Packed RGB24 pixels |
| `z_buf` | `compressBound(rgb24_len)` | `zlib` output buffer |
| `b64_buf` | `((max_payload + 2) / 3) × 4 + 4` | Base64-encoded payload (reused across frames) |
| `out_buf` | `b64_cap + num_chunks × 32 + 4096` | Final wire buffer including DEC 2026 and APC framing |

`ensure_out_cap()` only grows `out_buf` with `realloc()` if a very large pane in `--halfblock` mode exceeds the initial estimate. `kitty_gfx_destroy()` releases all buffers on exit.

## 3. Kitty Graphics Protocol Flags

Every transmitted frame emits a first chunk with:

```text
\x1b_Ga=T,f=24,s=320,v=200,t=d[,o=z],i=1,q=2,C=1,c=<cols>,r=<rows>,m=<0|1>;<b64>\x1b\\
```

Continuation chunks (`KITTY_CHUNK_SIZE = 4096` base64 chars per chunk) send only `\x1b_Gm=<0|1>;<b64>\x1b\\`.

| Flag | Why it matters on Rex |
|---|---|
| `a=T` | Transmit and display immediately in one command. |
| `f=24` | RGB24 pixel format (3 bytes/px), saving 25% over 32-bit `0x00RRGGBB`. |
| `s=320, v=200` | Explicit source dimensions matching `DOOMGENERIC_RESX` / `DOOMGENERIC_RESY`. |
| `t=d` | Direct inline payload inside the PTY stream. Unlike `t=s` (POSIX shared memory), `t=d` works identically across remote Rex servers over SSH or Tailscale. |
| `o=z` | Signals `zlib`-compressed payload; omitted automatically if `compress2()` does not shrink the frame. |
| `i=1` | Fixed image slot (`KITTY_IMAGE_ID`) overwritten in place every frame, preventing terminal image-cache leaks. |
| `q=2` | Suppresses OK/error replies so protocol responses never pollute `stdin` alongside keyboard input. |
| `C=1` | Leaves the text cursor stationary after placing the image. |
| `c=<cols>, r=<rows>` | Target cell rectangle; `libghostty` GPU-scales the `320×200` image to fit. |
| `m=1 / m=0` | Marks multi-chunk continuation (`1`) vs. final chunk (`0`). |

On the first frame or after `SIGWINCH` (`force_redraw`), `idrex` clears stale border cells and deletes slot `1` (`\x1b[2J\x1b_Ga=d,d=i,i=1,q=2\x1b\\`) before placing the resized frame.

## 4. Synchronized Output (`DEC 2026`)

Both Kitty and `--halfblock` paths wrap the entire frame—optional clear/delete, cursor positioning (`\x1b[row;colH`), and all payload bytes—between `\x1b[?2026h` and `\x1b[?2026l`. This instructs `libghostty` to hold updates until the closing sequence arrives, producing atomic, tear-free frame swaps even across chunked transfers.

## 5. Exact `4:3` CRT Aspect-Ratio Placement

Classic Doom's `320×200` framebuffer was designed for a `4:3` CRT (non-square `5:6` pixels). Rendering it with square pixels looks squashed vertically.

`compute_placement()` computes the largest centered `4:3` rectangle inside the pane using Rex's reported pixel dimensions from `TIOCGWINSZ` ([`../src/rex_tty.c`](../src/rex_tty.c)):

- If `xpixel > 0` and `ypixel > 0`: `cell_aspect = (xpixel / cols) / (ypixel / rows)`.
- Otherwise, falls back to `cell_aspect = 0.5` (a `2:1` cell height-to-width ratio).
- Fits `fit_cols × fit_rows` at `target_aspect = 4.0 / 3.0`, clamped to `[1, cols] × [1, rows]`.
- Centers at 1-based terminal coordinates: `origin_col = (cols - fit_cols) / 2 + 1`, `origin_row = (rows - fit_rows) / 2 + 1`.

`rex_tty_consume_resize()` catches `SIGWINCH` and passes `force_redraw=1` so the frame immediately re-centers and re-scales when the pane changes size.

## 6. Frame deadlines and backpressure

[frame_pacer.h](../src/frame_pacer.h) tracks deadlines in milliseconds multiplied by the FPS setting. Each interval advances by exactly 1,000 of those units. Anchoring to the previous deadline avoids making each late tick the new starting point. After a long pause it starts a new schedule without issuing a burst of overdue frames.

Doom can draw the previous tick immediately before drawing a new one. The game allows 10 ms of phase tolerance at up to 35 fps and commits a deadline only when the renderer accepts a frame. The benchmark uses the same clock with no game-tick adjustment.

1. The renderer compares the visible RGB bits of each source pixel against the last accepted frame and stops at the first difference. Identical frames increment `skipped` and avoid packing and compression. A pending resize bypasses this check.
2. If another frame is in flight or the terminal cannot accept bytes, the draw increments `dropped`. A dropped resize retains the clear-and-redraw request. The renderer packs RGB24 only after these checks and updates its comparison buffer only after a successful submission.
3. A successful submission copies the whole encoded frame to [rex_tty.c](../src/rex_tty.c). The writer preserves the offset of a partial write, resumes on subsequent polls and existing engine sleeps, and serializes control messages behind it.
4. Only the final byte of the frame advances `sent` and the byte counters. Terminal delivery time includes any pauses caused by a full PTY.

### Adaptive pacing

With `--adaptive`, [video_rate.c](../src/video_rate.c) samples the time spent encoding frames and writing them to the terminal. The game starts at the lower of 35 fps and the user’s `--fps` setting. The benchmark starts at its requested rate. Each sample spans at least 250 ms and three completed frames, with a one-second timeout for slow or stalled output. The controller reads cumulative counters so sampling leaves the one-second telemetry intact.

- When writes dominate, the controller can raise zlib from level 1 to 3. If encoding becomes expensive, it returns to level 1 and waits five seconds of active output before trying again. Raw and half-block modes only change pacing.
- When delivery falls behind, the controller estimates a rate that uses about 85% of the available frame time. A full interval of rejected attempts with no deliveries halves the target. The floor is 4 fps or a lower user cap. A static screen alone leaves the target unchanged.
- The controller probes upward after two seconds of spare capacity, or after 750 ms when the current rate is well below the ceiling and delivery is fast. A sample with enough headroom for the original ceiling can restore it immediately. Changing rates preserves the fraction of time left until the next frame.

The measurements end at the game host's PTY. A remote client can still have a backlog after the host accepts the frame. A lower explicit `--fps` cap can help in that case.

## 7. `--halfblock` Fallback Mode

Passing `--halfblock` switches to pure ANSI text rendering for terminals without Kitty Graphics support:

- Uses UTF-8 `▀` (`U+2580`, `\xe2\x96\x80`) to pack 2 vertical pixels per terminal cell inside the same centered `4:3` rectangle (`virt_h = draw_rows * 2`).
- Top pixel sets 24-bit foreground (`\x1b[38;2;R;G;Bm`); bottom pixel sets 24-bit background (`\x1b[48;2;R;G;Bm`).
- **Color delta suppression:** Tracks the previous FG and BG RGB triples on each row and only emits SGR escape sequences when a color changes, sharply cutting wire size on flat walls and HUD bands.
- Still wrapped in `DEC 2026` with `\x1b[0m` reset at frame end.

## 8. Telemetry & Timing Metrics

[`../src/kitty_gfx.h`](../src/kitty_gfx.h) exposes both cumulative stats (`kitty_gfx_get_stats()`) and reset-on-read per-interval counters (`kitty_gfx_take_interval()`):

| Field (`kitty_gfx_interval_t`) | Meaning |
|---|---|
| `sent` / `skipped` / `dropped` | Completed frames, duplicate draws, and draw attempts rejected by backpressure |
| `payload_bytes` / `wire_bytes` | Post-`zlib` (or raw) payload bytes and final escaped PTY bytes |
| `encode_us` | Monotonic (`CLOCK_MONOTONIC`) time for comparison, RGB packing, `zlib`, and base64 or ANSI formatting |
| `write_us` | Elapsed time from submission until the final byte reaches `/dev/tty` |
| `max_frame_us` | Worst single-frame total (`encode_us + write_us`) in the interval |

When `stderr` is redirected (`rex_tty_log_enabled()`), both [`../src/rex_gfx_bench.c`](../src/rex_gfx_bench.c) and [`../src/doomgeneric_rex.c`](../src/doomgeneric_rex.c) report once per second. Adaptive sessions also log the current frame target, ceiling, and compression level. A level of zero means compression is disabled.

```text
[video] adaptive target=... cap=... zlib=...
[idrex] fps=... sent=... skip=... drop=... wire=...KB (...KB/s) enc=...ms wr=...ms max=...ms
[bench] fps=... sent=... skip=... drop=... wire=...KB (...KB/s) enc=...ms wr=...ms max=...ms
```

At exit, `rex_gfx_bench` also prints `[bench] SUMMARY ...` with `avg_fps`, `avg_payload`, `avg_wire`, `throughput` (MB/s), `avg_enc`, `avg_wr`, and `max`.

### Measuring recovery

Run these commands from the checkout. The benchmark can run with `--adaptive` or `--burst`. Burst mode bypasses pacing.

```sh
make -j4
./scripts/fetch_deps.sh --freedoom-only
python3 -B tests/measure_video.py --seconds 9 --recovery 4 --kib 768
```

The paired test starts Freedoom Phase 1 E1M1 twice with monsters and sound disabled. Each run holds the turn key and gives the opening transition two seconds to finish. Use `--warmup 0` to include the transition. A disposable PTY reader then limits throughput and finally drains freely. The `Limited` and `Recovery` lines count completed frames and all bytes read in those two phases. The first run uses fixed pacing, and the second enables adaptation with the same ceiling. Compare delivered fps, wire bytes per frame, encode time, write time, and the return to the original target. `drop` counts rejected draw attempts, which can include multiple retries within one game tick. The test checks that each synchronized update closes.

These sample results come from one pair per limit on an Apple M1 Max running macOS 27.0, built with Apple Clang 21 at `-O2` and the pinned engine and game data. Each pair used the settings above and a 35 fps ceiling. The first number in each cell is fixed pacing, and the second is adaptive.

| PTY limit (KiB/s) | Received during limit (KiB/s) | FPS during limit | FPS over four seconds of recovery |
| ---: | ---: | ---: | ---: |
| 512 | 454 / 395 | 8.4 / 8.7 | 35.2 / 32.7 |
| 768 | 622 / 547 | 11.7 / 12.1 | 35.1 / 32.5 |
| 1,250 | 935 / 800 | 17.4 / 17.7 | 35.2 / 34.2 |
| 2,200 | 1,798 / 1,482 | 33.7 / 32.7 | 35.1 / 35.0 |

Adaptive mode transferred fewer bytes at each limit. It delivered one less frame per second at the highest limit and took time to return to 35 fps after the reader sped up. A frame already in flight can finish during recovery, so short windows can slightly exceed the cap. These results measure local PTY delivery. Actual remote display latency depends on the tunnel and the client.

## 9. Historical Rex 1.0.1 benchmarks

Measured on Rex 1.0.1 (macOS) as documented in [`../README.md`](../README.md).

### Synthetic 2-second burst (`rex_gfx_bench --burst 2`)

Local Unix socket, `291×86` pane (`4074×2408` px), centered `4:3` placement `229×86@32,1`:

| Mode | Avg FPS | Avg Payload | Avg Wire | Throughput | Drops |
|---|---:|---:|---:|---:|---:|
| `kitty+zlib` | **1355.5** | **9.6 KB** | **12.9 KB** | 17.13 MB/s | 0 |
| `kitty+raw` | 647.0 | 187.5 KB | 250.6 KB | 158.35 MB/s | 1 |
| `halfblock` | 294.9 | 187.5 KB | 171.8 KB | 49.46 MB/s | 0 |

### Live Freedoom Phase 1 E1M6 demo (`kitty+zlib`)

| Target | Pane / Placement | FPS | Avg Payload | Avg Wire | Drops | Notes |
|---|---|---:|---:|---:|---:|---|
| Local (Unix socket) | `144×54@1,17` | ~25–29 | ~46–50 KB | ~62–68 KB | 0 | ~3.8–4.6× smaller than raw `187.5 KB`; title screen skips via FNV-1a |
| `jd-m2-14` (over Rex SSH tunnel) | `64×24@9,1` | ~29–32 | ~48–51 KB | ~64–68 KB | 0 | Synthetic 2s burst: `1490.0 FPS`, `9.6 KB` payload, `12.9 KB` wire, `18.83 MB/s`, `0` drops |

`kitty+zlib` is the default because it cuts live Doom bandwidth by ~4× (and synthetic scenes by ~19×) with zero dropped frames. Use `--no-zlib` on fast local links to trade bandwidth for lower CPU, `--fps N` to cap bandwidth over mobile links, or `--halfblock` on terminals without Kitty Graphics.
