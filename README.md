# iDRex

Running Doom over [Rex](https://www.superlogical.com/rex/docs) using modern terminal protocols built into `libghostty` and Rex:

- **Kitty Graphics Protocol** (`t=d`, `o=z` zlib compression, fixed image slot `i=1`, quiet mode `q=2`)
- **Synchronized Output** (`DEC 2026`) for tear-free atomic frame swaps
- **Kitty Keyboard Protocol** (`CSI > 3 u`) for real key-down / key-up events (no OS key-repeat lag)
- **Program Status Protocol** (`OSC 7501`) for live tab-bar / session-picker HUD telemetry

## Quickstart

```sh
./scripts/fetch_deps.sh
make
./idrex -iwad wads/freedoom1.wad 2> doom.log
```

See the git commit history for step-by-step explanations of every design decision.
