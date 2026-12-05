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

echo "== the owner changes with their replay highlighted"
# Owner B has REPLAYS open with the recorded run under the cursor when the
# player changes (to A, who has none). The list is B's: it has to close,
# and the confirm that follows must not start B's recording.
export XDG_DATA_HOME="$B"
NEWTONIA_TEST_ACCOUNT="TEST PILOT" NEWTONIA_TEST_ACCOUNT_DIR="$A" \
  NEWTONIA_TEST_ACCOUNT_TRIGGER="$OUT/switch-now" \
  "$ROOT/newtonia" > "$OUT/replays.log" 2>&1 & P=$!
sleep 2; W=$(win)
key "$W" Return; sleep 0.5                 # attract
# REPLAYS sits one to three rows above SWITCH PROFILE (STATS and, on a
# netplay build, LEADERBOARD lie between); the rows in between open
# read-only screens that one Escape closes.
open_replays() {
  local i k before
  for i in $(seq 1 10); do key "$W" s; done
  for k in 1 2 3; do
    key "$W" w
    before=$(grep -c "menu: replays open" "$OUT/replays.log")
    key "$W" Return; sleep 0.7
    [ "$(grep -c "menu: replays open" "$OUT/replays.log")" != "$before" ] && return 0
    key "$W" Escape; sleep 0.5
  done
  return 1
}
# Control: the run under the cursor does play from this list.
open_replays || fail "control: REPLAYS did not open for owner B"
key "$W" Return; sleep 1.5
grep -q "replay: playback started" "$OUT/replays.log" || fail "control: owner B's replay did not play"
STARTS=$(grep -c "replay: playback started" "$OUT/replays.log")
key "$W" Escape; sleep 2                   # leave the playback
key "$W" Return; sleep 0.5                 # attract
kill -0 $P 2>/dev/null || fail "died leaving the control playback"
open_replays || fail "REPLAYS did not open the second time"
shot "$W" replays-open
touch "$OUT/switch-now"; sleep 1.0
key "$W" Return; sleep 1.5                 # the confirm that would play it
grep -q "menu: closed for the storage move (replays=1" "$OUT/replays.log" \
  || fail "owner B's replay list stayed open over the move"
grep -q "menu: storage moved (save=0 stats=[01] replays=0)" "$OUT/replays.log" \
  || fail "the storage did not move with the replay list open"
[ "$(grep -c 'replay: playback started' "$OUT/replays.log")" = "$STARTS" ] \
  || fail "the outgoing owner's recording started after the owner changed"
stop_hard $P

echo "== a switch with the outgoing stats unwritten, and their New game? question open"
# Owner C plays a little with stats.dat unwritable (a directory sits where
# the atomic writer's temporary file goes), leaves a save, and the profile
# switches to D while C's "New game?" question is open. The move must not
# wait on C's disk, nothing may start from C's rows for D, and C's counters
# must reach C's file once it can be written.
C="$OUT/xdg-c"; D="$OUT/xdg-d"
mkdir -p "$C" "$D"
export XDG_DATA_HOME="$C"
NEWTONIA_TEST_ACCOUNT="TEST PILOT" NEWTONIA_TEST_ACCOUNT_DIR="$D" \
  NEWTONIA_TEST_ACCOUNT_TRIGGER="$OUT/switch-now" \
  "$ROOT/newtonia" > "$OUT/hold.log" 2>&1 & P=$!
sleep 2; W=$(win)
CP="$C/cc.gfm/newtonia"
BLOCK="$CP/stats.dat.$P.tmp"
mkdir -p "$BLOCK" || fail "could not block the stats write"
key "$W" Return; sleep 0.5; key "$W" Return     # attract, NEW GAME
sleep 0.5
for i in 1 2 3 4 5 6; do key "$W" space; done   # shots: a pending batch
sleep 3
key "$W" Escape; sleep 2                        # back to the menu, saved
key "$W" Return; sleep 0.5                     # attract
[ -f "$CP/savegame.dat" ] || fail "owner C left no save"
[ -f "$CP/stats.dat" ] && fail "the stats write was not blocked"
# The player changes while C's "New game?" question is open (the trigger
# file stands in for the platform's own event): the question is about C's
# save, so it closes and the move is made without a key being pressed.
key "$W" s; key "$W" Return                     # NEW GAME -> "New game?"
touch "$OUT/switch-now"; sleep 1.5
grep -q "menu: closed for the storage move (replays=0 stats=0 question=1)" "$OUT/hold.log" \
  || fail "the outgoing owner's New game? question stayed open over the move"
grep -q "menu: storage moved" "$OUT/hold.log" || fail "the storage did not move with stats unwritten"
grep -q "menu: continue" "$OUT/hold.log" && fail "the outgoing owner's CONTINUE opened during the switch"
[ "$(grep -c 'replay: recording started' "$OUT/hold.log")" = 1 ] || fail "a game started over the outgoing owner's save"
[ -f "$CP/savegame.dat" ] || fail "the outgoing owner's save is gone"
grep -q "stats: not written before the storage moved; kept" "$OUT/hold.log" \
  || fail "the unwritten stats were not kept for their owner"
[ -e "$D/cc.gfm/newtonia/stats.dat" ] && fail "the next owner got a stats file without playing"
kill -0 $P 2>/dev/null || fail "died around the switch"
rmdir "$BLOCK" || fail "the stats blocker was replaced"
for i in $(seq 1 10); do key "$W" s; done
key "$W" Return; sleep 1.5                      # back to C
grep -q "storage switch (test hook): now $C" "$OUT/hold.log" || fail "did not move back to owner C"
grep -q "stats: changes kept for this owner are back and written" "$OUT/hold.log" \
  || fail "the kept stats did not return to their owner"
[ -s "$CP/stats.dat" ] || fail "owner C's stats.dat was not written"
stop_hard $P

echo
if [ "$FAIL" = 0 ]; then echo "STORAGE-SWITCH-OK"; else echo "STORAGE-SWITCH-FAIL"; tail -n 20 "$OUT/menu.log" "$OUT/hold.log"; exit 1; fi
