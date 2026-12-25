# Video Rendering Pipeline

`idrex` renders native `320×200` Doom frames (`fb_scaling=1`) into Rex via the Kitty Graphics Protocol, letting `libghostty` handle GPU scaling and compositing. All rendering lives in [`../src/kitty_gfx.c`](../src/kitty_gfx.c) with zero external dependencies beyond `zlib`.

## 1. End-to-End Pipeline

[`../Makefile`](../Makefile) compiles with `-DDOOMGENERIC_RESX=320 -DDOOMGENERIC_RESY=200`, keeping Doom's software renderer at its native `320×200` (`fb_scaling=1` in upstream `i_video.c`). Sending raw source pixels instead of CPU-upscaled frames keeps payload size small and avoids wasted work on remote links.

```text
DG_ScreenBuffer (320×200, 0x00RRGGBB, 256 KB)
   │
   ▼  pack RGB (drop unused alpha byte)
RGB24 buffer (192,000 B / 187.5 KB)
   │
   ├─▶ FNV-1a 64-bit hash ──▶ match prev_hash? ──▶ skip (return 0)
   │
   ├─▶ rex_tty_can_write() ──▶ PTY full?       ──▶ drop (return 0)
   │
   ▼  [kitty mode]                             ▼  [--halfblock mode]
compress2(..., Z_BEST_SPEED)                24-bit ANSI FG/BG + '▀' (U+2580)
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
| `rgb24_buf` | `width × height × 3` (`192,000 B`) | Packed RGB24 pixels and FNV-1a hash input |
| `z_buf` | `compressBound(rgb24_len)` | `zlib` (`Z_BEST_SPEED`) output buffer |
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

1. The renderer packs RGB24 and compares the FNV-1a hash against the last accepted frame. Duplicates increment `skipped`. A pending resize bypasses this check.
2. If another frame is in flight or the terminal cannot accept bytes, the draw increments `dropped`. A dropped resize retains the clear-and-redraw request.
3. A successful submission copies the whole encoded frame to [rex_tty.c](../src/rex_tty.c). The writer preserves the offset of a partial write, resumes on subsequent polls and existing engine sleeps, and serializes control messages behind it.
4. Only the final byte of the frame advances `sent` and the byte counters. Terminal delivery time includes any pauses caused by a full PTY.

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
| `sent` / `skipped` / `dropped` | Frames transmitted, FNV-1a skipped, or backpressure-dropped this interval |
| `payload_bytes` / `wire_bytes` | Post-`zlib` (or raw) payload bytes and final escaped PTY bytes |
| `encode_us` | Monotonic (`CLOCK_MONOTONIC`) time for pack + hash + `zlib` + base64/ANSI |
| `write_us` | Elapsed time from submission until the final byte reaches `/dev/tty` |
| `max_frame_us` | Worst single-frame total (`encode_us + write_us`) in the interval |

When `stderr` is redirected (`rex_tty_log_enabled()`), both [`../src/rex_gfx_bench.c`](../src/rex_gfx_bench.c) and [`../src/doomgeneric_rex.c`](../src/doomgeneric_rex.c) emit one line per second:

```text
[idrex] fps=... sent=... skip=... drop=... wire=...KB (...KB/s) enc=...ms wr=...ms max=...ms
[bench] fps=... sent=... skip=... drop=... wire=...KB (...KB/s) enc=...ms wr=...ms max=...ms
```

At exit, `rex_gfx_bench` also prints `[bench] SUMMARY ...` with `avg_fps`, `avg_payload`, `avg_wire`, `throughput` (MB/s), `avg_enc`, `avg_wr`, and `max`.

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
