# Release checks

## Identify the candidate

```sh
make -j4 release-check
./idrex --version
./rex_gfx_bench --version
# On macOS
./idrex_audio --version
```

All binaries share [VERSION](../VERSION). A Git checkout adds `+g<revision>` and appends `.dirty` for staged or unstaged edits to tracked files. A source archive outside Git reports the base version. The game also writes its version to startup telemetry.

## What the release check covers

The release check requires Python 3.9+, Node.js, and Lua 5.4 in addition to the [build tools](../README.md#1-install-on-the-game-server). It checks the pinned engine and WAD digests, runs the regression suite, and uses the verified WADs in this checkout even if `IDREX_TEST_WADS` points elsewhere. The macOS job also exercises the native receiver with output disabled.

For just the game checks, run `make test-bundled`. Both this target and `release-check` launch each title and first level in disposable terminals, exercise menu input, and verify another frame. They save and reload the first map of Doom Shareware, Freedoom Phase 1, Freedoom Phase 2, FreeDM, and Hacx. They also check the 11 Freedoom maps whose saves exceeded 176 KiB and start Hacx MAP02. The engine still omits [Hacx’s embedded gameplay changes](04_audio_streaming_and_sync.md).

Before a release or after updating game data, run `make test-maps`. This longer check reads the map directory of each verified WAD, saves on every map at skill 3, and checks that a fresh process restores the right level. The current bundle contains 131 maps.

After installing a candidate, run `make check-install` with the same `PREFIX` and `REX_CONFIG_DIR` used for installation. It compares the binaries and launcher byte for byte with the local build. It reports missing or different files without modifying the installation.

## Remote gameplay

Use a test host running Rex with the candidate installed, the launcher enabled, and Freedoom Phase 1 available. Run this from a client checkout built at the same revision.

```sh
python3 -B tests/smoke_rex.py --server myhost
```

The [smoke test](../tests/smoke_rex.py) creates a temporary session and a private save directory. It checks the version and save path in the telemetry pane before playing. It starts E1M1, switches focus to the log and back, fires three times, and checks for 47 bullets in the saved player record. It changes to E1M2, restores E1M1 from the menu, and verifies that quitting closes both panes. It removes the temporary slot and session. To check a different server build deliberately, pass its exact version with `--version`.

## Replaying audio timings

`make test` runs the native playback code with a virtual device pulling 441, 235, or 256 source frames at a time. With Node.js installed it also runs the embedded AudioWorklet with 128-frame callbacks at 48 kHz. Neither replay opens a sound device. To run just these tests from the checkout, use the following commands.

```sh
make build/test_core && build/test_core
node tests/test_player.js
```

[The timing fixture](../tests/fixtures/pcm-arrivals.csv) contains five 30-second captures from two Macs running Rex 1.0.1. Each column lists elapsed milliseconds from the first complete PCM chunk, one row per 20 ms chunk. Equal times preserve packets delivered together. The file contains no audio. The first three captures include gaps of 123, 127, and 156 ms. The final column captures a run where counting the outgoing chunk as reserve caused an underrun. Both players must render all four of these streams without underruns or discarded frames.

The stress capture includes a 348 ms gap, longer than the queue. The tests bound the interruptions and discarded audio, then require a return to a 40 ms target without further losses during 40 seconds of steady delivery.

The [startup capture](../tests/fixtures/pcm-startup.csv) contains the first 160 packet times from a separate two-Mac run. A 156 ms gap near the third second exposed early playback on some devices. Native tests replay it at 20 initial offsets for each of six callback sizes from 235 through 2,048 frames. They check for unexpected silence, underruns, and discarded samples. Additional replays start partway through the capture or span consecutive stalls with the device clock running 500 ppm fast.

## Concurrent native audio

On a Mac with an output device, run `IDREX_TEST_COREAUDIO=1 make -j4 release-check` to include silent hardware tests. They feed two receivers at the normal packet rate, stop one early, and check both reports for lost frames and underruns. They also check that `--low-latency` starts AudioUnit and recovers from a disconnect mid-packet. Leave the variable unset for headless builds.

For an acoustic comparison, hold the map, weapon, device, volume, and video settings constant. Warm up both receivers on one forwarded stream. Alternate isolated shots between receivers, sending silence to the other one. With consent, time each physical key-down and match the first PCM packet of the effect against the microphone signal on the same monotonic clock. Report the sample count, median, slowest shot, underruns, and dropped frames for each mode. Check the output path separately with simultaneous distinct reference pulses on identical packet timings.

From a Mac with `idrex_audio` built, run the [audio smoke test](../tests/smoke_audio.py) against a Rex host with `~/.local/bin/idrex` and Freedoom Phase 1 installed.

```sh
python3 -B tests/smoke_audio.py --server myhost
```

The test starts two games without monsters in a disposable session. It runs the launcher's forwarding script with two native receivers in `--no-output` mode. The receivers must use different ports. Firing in the first game must leave the second stream silent. After the first game closes, the second must keep receiving packets and register its own shot.

For a release candidate, record the host and client platforms, Rex versions, iDRex version, connection type, and outcome. On a physical client, check the appearance of the frames and play through a focus change. On a Mac, run two **Play with Audio** sessions at once, verify that each receives its own effects, then close one and check that the other keeps playing. The silent transport tests cannot establish perceived latency or sound quality.

## Verify a replayed stack

Keep the reviewed tip and its base available while preparing a new integration branch. Replay the linear stack once in order. For an unsigned rehearsal, use an isolated clone and disable both signing and automatic branch updates. Compare the original and replayed ranges, then compare every tree in order. Set `base`, `reviewed`, and `candidate` to the three commit IDs in that clone.

```sh
git range-diff "$base..$reviewed" "$base..$candidate"
git diff --exit-code "$reviewed" "$candidate"
test "$(git log --reverse --format=%T "$base..$reviewed")" = \
     "$(git log --reverse --format=%T "$base..$candidate")"
```

Once the commits are signed, run the comparisons again and verify each signature with `git verify-commit $(git rev-list "$base..$candidate")`. Rebuild and repeat the release and installation checks on the new revision because the executable version includes its commit ID. Preserve those commit IDs when merging.
