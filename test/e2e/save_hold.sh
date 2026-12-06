#!/bin/bash
# A port's save hold (cloud_sync.h set_save_hold), headless: while the hold
# is on, the menu's NEW GAME row starts nothing; when it lifts, the same
# press starts a game. NEWTONIA_TEST_SAVE_HOLD=<file> holds while the file
# exists. A started game is seen by its replay recording.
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
REC="$X/cc.gfm/newtonia/replays/current.nrp"
win() { xdotool search --name Newtonia | tail -1; }
P=""
trap 'kill -9 $P 2>/dev/null' EXIT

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

kill -9 $P 2>/dev/null; wait $P 2>/dev/null
[ $FAIL = 0 ] && echo "SAVE-HOLD-OK" || exit 1
