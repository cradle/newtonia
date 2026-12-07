#!/bin/bash
# A port's save hold (cloud_sync.h set_save_hold), headless.
# NEWTONIA_TEST_SAVE_HOLD=<file> holds while the file exists.
#  1. While held, NEW GAME starts nothing; released, the same press starts
#     a game (seen by its replay recording).
#  2. A hold that begins while the "New game?" question is open: YES starts
#     nothing, the question closes and the save and its recording survive.
#  3. (netplay builds) An invite accepted during the hold waits on the
#     menu and opens the lobby once, after the hold lifts.
#  4. A hold the player may give up (NEWTONIA_TEST_SAVE_HOLD_CANCEL=1):
#     Back releases the rows; the next Back asks to quit.
set -u
if [ -z "${DISPLAY:-}" ]; then
  exec xvfb-run -a -s "-screen 0 1280x800x24" "$0" "$@"
fi
. "$(dirname "$0")/lib.sh"
export NEWTONIA_REPLAY_ENABLE=1

FAIL=0
fail() { echo "FAIL: $*"; FAIL=1; }

X="$OUT/xdg-hold"; rm -rf "$X"; mkdir -p "$X"
export XDG_DATA_HOME="$X"
HOLD="$OUT/hold.flag"; : > "$HOLD"
export NEWTONIA_TEST_SAVE_HOLD="$HOLD"
D="$X/cc.gfm/newtonia"
REC="$D/replays/current.nrp"
win() { xdotool search --name Newtonia | tail -1; }
P=""
trap 'kill -9 $P 2>/dev/null' EXIT

echo "== 1: NEW GAME under the hold, then released"
"$ROOT/newtonia" > "$OUT/hold.log" 2>&1 & P=$!
sleep 2; W=$(win)
key "$W" Return; sleep 0.5          # past the attract screen
shot "$W" save_hold_held
key "$W" Return; sleep 2            # NEW GAME, held
alive $P "menu under the hold"
[ -f "$REC" ] && fail "a game started while the rows were held"

rm -f "$HOLD"; sleep 0.5
key "$W" Return; sleep 3            # NEW GAME, released
alive $P "game after the hold"
[ -f "$REC" ] || fail "no game started after the hold lifted"

echo "== 2: the hold begins under the New game? question"
key "$W" Escape; sleep 2            # back to the menu, the run saved
[ -f "$D/savegame.dat" ] || fail "no save to ask about"
SUM=$(md5sum "$D/savegame.dat" "$REC" 2>/dev/null)
key "$W" Return; sleep 0.5            # past the attract screen again
key "$W" s; key "$W" Return; sleep 0.5   # NEW GAME: the question, NO marked
: > "$HOLD"; sleep 0.3
key "$W" w; key "$W" Return; sleep 3     # YES, under the hold
alive $P "menu under the question"
grep -aq "menu: confirm dropped, the rows are held" "$OUT/hold.log" ||
  fail "YES was not dropped by the hold"
[ "$SUM" = "$(md5sum "$D/savegame.dat" "$REC" 2>/dev/null)" ] ||
  fail "the save or its recording changed under the hold"
rm -f "$HOLD"
kill -9 $P 2>/dev/null; wait $P 2>/dev/null

if ldd "$ROOT/newtonia" 2>/dev/null | grep -q datachannel ||
   [ "${NEWTONIA_E2E_NETPLAY:-0}" = 1 ]; then
  echo "== 3: an invite accepted during the hold waits for it"
  : > "$HOLD"
  "$ROOT/newtonia" +connect HJKMN > "$OUT/hold_invite.log" 2>&1 & P=$!
  sleep 4
  alive $P "menu with an invite under the hold"
  grep -aq "\[lobby\] invite accepted" "$OUT/hold_invite.log" &&
    fail "the invite opened the lobby during the hold"
  rm -f "$HOLD"; sleep 3
  alive $P "lobby after the hold"
  N=$(grep -ac "\[lobby\] invite accepted - joining room HJKMN" "$OUT/hold_invite.log")
  [ "$N" = 1 ] || fail "the invite opened the lobby $N times after the hold (want 1)"
  kill -9 $P 2>/dev/null; wait $P 2>/dev/null
else
  echo "== 3: skipped (netless build)"
fi

echo "== 4: a hold the player may give up: Back releases it, then asks to quit"
: > "$HOLD"
NEWTONIA_TEST_SAVE_HOLD_CANCEL=1 "$ROOT/newtonia" > "$OUT/hold_cancel.log" 2>&1 & P=$!
sleep 2; W=$(win)
key "$W" Return; sleep 0.5          # past the attract screen
shot "$W" save_hold_cancellable
key "$W" Escape; sleep 0.5          # Back: gives the hold up
alive $P "menu after giving the hold up"
[ -f "$HOLD" ] && fail "Back did not give the hold up"
grep -aq "menu: the hold was given up, playing offline" "$OUT/hold_cancel.log" ||
  fail "giving the hold up was not logged"
shot "$W" save_hold_cancelled
key "$W" Escape; sleep 0.5          # Back again: the quit question
alive $P "quit question after the second Back"   # asked, not quit outright
key "$W" w; key "$W" Return; sleep 2   # YES
if kill -0 $P 2>/dev/null; then
  fail "the second Back did not open the quit question"
  kill -9 $P 2>/dev/null; wait $P 2>/dev/null
else
  wait $P; RC=$?
  [ $RC = 0 ] || fail "the game did not quit cleanly after YES (exit $RC)"
fi
rm -f "$HOLD"

[ $FAIL = 0 ] && echo "SAVE-HOLD-OK" || exit 1
