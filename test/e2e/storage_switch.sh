#!/bin/bash
# The menu after a storage switch (cloud_sync.h), headless: ONE menu
# instance moves between two owners' files and must offer REPLAYS only
# while the current owner has one. The list the constructor scanned used
# to stand, so a switch from a player with no replays to one with a
# watchable run never showed the row (and the reverse kept it).
#
# Owner A (the launch pref dir) has nothing; owner B has a recorded run.
# NEWTONIA_TEST_ACCOUNT shows SWITCH PROFILE, and NEWTONIA_TEST_ACCOUNT_DIR
# makes picking it swap XDG_DATA_HOME to B and back.
set -u
if [ -z "${DISPLAY:-}" ]; then
  exec xvfb-run -a -s "-screen 0 1280x800x24" "$0" "$@"
fi
. "$(dirname "$0")/lib.sh"
export NEWTONIA_REPLAY_ENABLE=1

FAIL=0
fail() { echo "FAIL: $*"; FAIL=1; }

A="$OUT/xdg-a"; B="$OUT/xdg-b"
mkdir -p "$A" "$B"
win() { xdotool search --name Newtonia | tail -1; }
stop_hard() { kill -9 "$1" 2>/dev/null; wait "$1" 2>/dev/null; sleep 0.5; }
P=""
trap 'kill -9 $P 2>/dev/null' EXIT

echo "== owner B records a short run"
export XDG_DATA_HOME="$B"
"$ROOT/newtonia" > "$OUT/rec.log" 2>&1 & P=$!
sleep 2; W=$(win)
key "$W" Return; sleep 0.5; key "$W" Return
sleep 0.5; key "$W" space; sleep 4
key "$W" Escape; sleep 2
stop_hard $P
[ -f "$B/cc.gfm/newtonia/replays/current.nrp" ] || fail "owner B recorded no replay"
rm -f "$B/cc.gfm/newtonia/savegame.dat"   # keep the row layout the same for both

echo "== one menu: A (no replays) -> B (a replay) -> A"
export XDG_DATA_HOME="$A"
NEWTONIA_TEST_ACCOUNT="TEST PILOT" NEWTONIA_TEST_ACCOUNT_DIR="$B" \
  "$ROOT/newtonia" > "$OUT/menu.log" 2>&1 & P=$!
sleep 2; W=$(win)
key "$W" Return; sleep 0.5                 # attract

# SWITCH PROFILE is the bottom row on desktop (EXIT is a car-display row),
# and the cursor clamps there; a move that changes the rows puts it back on
# the top one.
switch_profile() {                         # $1 = how many switches so far
  local i
  for i in $(seq 1 10); do key "$W" s; done
  key "$W" Return; sleep 1.5
  local n
  n=$(grep -c "menu: storage moved" "$OUT/menu.log")
  [ "$n" = "$(( $1 + 1 ))" ] || fail "switch $(( $1 + 1 )) did not move the storage (moves=$n)"
}

shot "$W" owner-a
switch_profile 0
shot "$W" owner-b
sed -n '/menu: storage moved/p' "$OUT/menu.log" | sed -n 1p | grep -q "replays=1" \
  || fail "REPLAYS not offered after the move to the owner with a replay"
switch_profile 1
shot "$W" owner-a-again
sed -n '/menu: storage moved/p' "$OUT/menu.log" | sed -n 2p | grep -q "replays=0" \
  || fail "REPLAYS still offered after the move back to the owner with none"
# Back on B once more, the row must be reachable and open the list.
switch_profile 2
for i in $(seq 1 10); do key "$W" s; done
kill -0 $P 2>/dev/null || fail "died after the switches"
stop_hard $P

echo
if [ "$FAIL" = 0 ]; then echo "STORAGE-SWITCH-OK"; else echo "STORAGE-SWITCH-FAIL"; cat "$OUT/menu.log" | tail -20; exit 1; fi
