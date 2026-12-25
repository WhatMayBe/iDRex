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

For a faster game check, `make test-bundled` launches each title and first level in a disposable terminal, sends a menu key, checks for another frame, and quits. The checks cover Doom Shareware, Freedoom Phase 1, Freedoom Phase 2, FreeDM, and Hacx. Hacx also starts MAP02. The tests cover startup and input. The engine still omits [Hacx’s embedded gameplay changes](04_audio_streaming_and_sync.md).

After installing a candidate, run `make check-install` with the same `PREFIX` and `REX_CONFIG_DIR` used for installation. It compares the binaries and launcher byte for byte with the local build. It reports missing or different files without modifying the installation.

## Remote gameplay

Use a test host running Rex with the candidate installed, the launcher enabled, and Freedoom Phase 1 available. Run this from a client checkout built at the same revision.

```sh
python3 -B tests/smoke_rex.py --server myhost
```

The [smoke test](../tests/smoke_rex.py) creates a temporary session and a private save directory. It checks the version and save path in the telemetry pane before playing. It starts E1M1, fires three times, checks for 47 bullets in the saved player record, and verifies that quitting closes both panes. It removes the temporary slot and session. To check a different server build deliberately, pass its exact version with `--version`.

For a release candidate, record the host and client platforms, Rex versions, iDRex version, connection type, and outcome. On a physical client, check the appearance of the frames and play through a focus change. On a Mac, run two **Play with Audio** sessions at once, verify that each receives its own effects, then close one and check that the other keeps playing. The silent transport tests cannot establish perceived latency or sound quality.
