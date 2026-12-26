#!/usr/bin/env bash
# End-to-end test of idrex-block against an isolated Rex server in ./state.
# Needs `rex` (1.1+) and python3; run via `make block-test`. Exits non-zero
# if any check fails.
set -u
DOOM="$(cd "$(dirname "$0")/.." && pwd)"
cd "$DOOM" || exit 1
S="unix://$DOOM/state/rex.sock"
LOG="$DOOM/state/server.out"
PASS=0; FAIL=0
ok()   { echo "  PASS: $*"; PASS=$((PASS+1)); }
bad()  { echo "  FAIL: $*"; FAIL=$((FAIL+1)); }
plog() { LC_ALL=C /usr/bin/grep -a 'idrex-block:' "$LOG" | sed 's/ command="rex server run".*//; s/^.*idrex-block: //'; }
games() { pgrep -f "$DOOM/idrex " | wc -l | tr -d ' '; }
state_of() { ps -o stat= -p "$1" 2>/dev/null | cut -c1; }
pid_for() { plog | /usr/bin/grep "started idrex pid=.* for $1" | tail -1 | sed 's/.*pid=\([0-9]*\).*/\1/'; }
start_server() {
  (make -s block-server >> "$LOG" 2>&1 &)
  for _ in $(seq 1 50); do [ -S "$DOOM/state/rex.sock" ] && rex -S "$S" whoami >/dev/null 2>&1 && return 0; sleep 0.2; done
  return 1
}
stop_server() { pkill -f "rex server run --listen $S"; for _ in $(seq 1 50); do pgrep -f "rex server run --listen $S" >/dev/null || return 0; sleep 0.2; done; }
new_doom_window() { # session opts -> "window block"
  rex -S "$S" api call session.new_window \
    "{\"session_id\":\"$1\",\"layout\":{\"block\":{\"flavor\":\"io.github.whatmaybe.idrex.doom\",\"options\":$2}}}" \
    | python3 -c "import json,sys; d=json.load(sys.stdin); print(d['window_id'], d['block_ids'][0])"
}
open_term() { rex -S "$S" block call -b "$1" resize '{"columns":100,"rows":30}' >/dev/null; }

stop_server; rm -rf state; mkdir -p state; : > "$LOG"
start_server || { echo "server did not start"; exit 1; }
SID=$(rex -S "$S" api call session.create '{}' | python3 -c "import json,sys; print(json.load(sys.stdin)['session_id'])")

echo "1. Two Doom blocks at once"
read -r W1 B1 < <(new_doom_window "$SID" '{"wad":"freedoom1.wad"}')
read -r W2 B2 < <(new_doom_window "$SID" '{"wad":"freedoom2.wad","fps":20}')
open_term "$B1"; open_term "$B2"; sleep 3
[ "$(games)" = 2 ] && ok "two idrex processes running" || bad "expected 2 games, got $(games)"
P1=$(pid_for "$B1"); P2=$(pid_for "$B2")
ps -o args= -p "$P2" | /usr/bin/grep -q -- '--fps 20 -iwad freedoom2.wad' && ok "block 2 got its own options" || bad "block 2 args: $(ps -o args= -p "$P2")"
D1=$(find state -type d -path "*blocks/${B1/:/_}"); D2=$(find state -type d -path "*blocks/${B2/:/_}")
[ -n "$D1" ] && [ -n "$D2" ] && [ "$D1" != "$D2" ] && ok "separate per-block directories" || bad "block dirs: '$D1' '$D2'"

echo "2. Visibility: only the active window's game runs"
rex -S "$S" window focus -s "$SID" "$W2"; sleep 2.5
[ "$(state_of "$P1")" = T ] && [ "$(state_of "$P2")" != T ] && ok "W2 active: game 1 paused, game 2 running" || bad "states: $(state_of "$P1") $(state_of "$P2")"
rex -S "$S" window focus -s "$SID" "$W1"; sleep 2.5
[ "$(state_of "$P1")" != T ] && [ "$(state_of "$P2")" = T ] && ok "W1 active: game 1 running, game 2 paused" || bad "states: $(state_of "$P1") $(state_of "$P2")"

echo "3. Game exit and restart prompt"
rex -S "$S" send -b "$B1" $'\x11'; sleep 2   # Ctrl+Q (legacy byte) quits idrex
plog | /usr/bin/grep -q "idrex pid=$P1 .*exited" && ok "Ctrl+Q exits the game, prompt shown" || bad "no exit logged for $P1"
rex -S "$S" block call -b "$B1" format '{}' | /usr/bin/grep -q 'Press Enter' && ok "prompt text on screen" || bad "prompt not on screen"
rex -S "$S" send -b "$B1" $'\r'; sleep 2
NP1=$(pid_for "$B1")
[ -n "$NP1" ] && [ "$NP1" != "$P1" ] && kill -0 "$NP1" 2>/dev/null && ok "Enter starts a new game (pid $NP1)" || bad "no new game after Enter"

echo "4. Closing one block leaves the other"
rex -S "$S" block close "$B2"; sleep 3
kill -0 "$P2" 2>/dev/null && bad "game 2 still running after close" || ok "closed block's game exited (even while paused)"
kill -0 "$NP1" 2>/dev/null && ok "other game unaffected" || bad "game 1 died"

echo "5. Full server restart"
stop_server; sleep 1
[ "$(games)" = 0 ] && ok "server stop ended all games" || bad "$(games) games left after server stop"
start_server || bad "server did not restart"
sleep 2; open_term "$B1"; sleep 3
RP=$(pid_for "$B1")
[ -n "$RP" ] && [ "$RP" != "$NP1" ] && ps -o args= -p "$RP" | /usr/bin/grep -q 'freedoom1.wad' && ok "block restored with its options and game restarted" || bad "restore: pid=$RP args=$(ps -o args= -p "$RP" 2>/dev/null)"
[ -d "$D1/.savegame" ] && [ -f "$D1/idrex.log" ] && ok "per-block directory survived (.savegame/, idrex.log)" || bad "block dir contents: $(ls -A "$D1")"

echo "6. Input resumes a paused game"
read -r W3 B3 < <(new_doom_window "$SID" '{"wad":"freedoom1.wad"}')
open_term "$B3"; sleep 3
RP=$(pid_for "$B1")
rex -S "$S" window focus -s "$SID" "$W3"; sleep 2.5
[ "$(state_of "$RP")" = T ] || bad "game 1 not paused before the input test"
rex -S "$S" send -b "$B1" "w"; sleep 1
[ "$(state_of "$RP")" != T ] && ok "typing into a paused game resumes it" || bad "game 1 still stopped after input"
sleep 1.5
[ "$(state_of "$RP")" = T ] && ok "it pauses again (the view says it is hidden)" || bad "game 1 not re-paused: $(state_of "$RP")"

echo "7. Server crash leaves no frozen games"
pkill -9 -f "rex server run --listen $S"; sleep 3
[ "$(games)" = 0 ] && ok "games exited, including the paused one" || bad "$(games) games left: $(pgrep -fl "$DOOM/idrex ")"
pkill -9 -f "$DOOM/idrex" 2>/dev/null
start_server || bad "server did not restart"

echo "8. Clean shutdown"
stop_server; sleep 1
[ "$(games)" = 0 ] && ok "no games left" || bad "$(games) games left"
pgrep -f "$DOOM/idrex-block" >/dev/null && bad "idrex-block still running" || ok "plugin exited"
/usr/bin/grep -a -c 'did not exit within its grace time' "$LOG" | /usr/bin/grep -q '^0$' && ok "plugin always exited within grace time" || bad "plugin was force-killed"

echo "9. Plugin run through a symlink, with IDREX_BIN a bare name on PATH"
# Rex requires an absolute plugin path, but an install may symlink it, and
# execv does no PATH search, so the plugin must resolve IDREX_BIN itself.
PLUG=$(mktemp -d); mkdir "$PLUG/bin" "$PLUG/link"
ln -s "$DOOM/idrex" "$PLUG/bin/idrex"; ln -s "$DOOM/idrex-block" "$PLUG/link/idrex-block"
printf 'rex.plugin{ name = "idrex", command = { "%s" } }\n' "$PLUG/link/idrex-block" > state/bare-init.lua
HS=$(plog | /usr/bin/grep -c 'handshake ok')
(cd /; PATH="$PLUG/bin:$PATH" IDREX_BIN=idrex rex server run --listen "$S" --state-dir "$DOOM/state" \
  --config "$DOOM/state/bare-init.lua" >> "$LOG" 2>&1 &)
for _ in $(seq 1 50); do [ "$(plog | /usr/bin/grep -c 'handshake ok')" -gt "$HS" ] && break; sleep 0.2; done
plog | /usr/bin/grep 'handshake ok' | tail -1 | /usr/bin/grep -q "idrex=$PLUG/bin/idrex" \
  && ok "IDREX_BIN=idrex resolved on PATH" || bad "resolved: $(plog | /usr/bin/grep 'handshake ok' | tail -1)"
SID=$(rex -S "$S" api call session.create '{}' | python3 -c "import json,sys; print(json.load(sys.stdin)['session_id'])")
read -r _ B9 < <(new_doom_window "$SID" '{"wad":"freedoom1.wad"}'); open_term "$B9"; sleep 3
P9=$(pid_for "$B9")
[ -n "$P9" ] && kill -0 "$P9" 2>/dev/null && ok "game runs (WADs found next to the real binary)" \
  || bad "no game: $(plog | tail -3)"
stop_server; rm -rf "$PLUG"

echo; echo "passed $PASS, failed $FAIL"
[ "$FAIL" -eq 0 ]
