#!/bin/bash
# A joiner whose main thread stalls must keep taking the host's updates.
#
# Field, 2026-12-22 (Windows desktop joiner): the window stalled for 2.2 s
# and the joiner then dropped every delta and keyframe as "2300 ms behind"
# for 19 s, until a forced rejoin; the night before a 0.97 s stall did the
# same for 3 s. The stall sat between the entry point's clock read and the
# game's tick (the event pump blocks on Windows while the window is dragged
# or a controller is scanned), so the backlog was applied in a tick that
# knew nothing of the lost time, and the next tick added that time on top of
# the host clock just taken: the stale gate's estimate of the host clock ran
# a whole stall ahead, and its recovery hatch only answered under 1000 ms.
#
# Two rounds on one pairing (glut.cpp's NEWTONIA_TEST_STALL_MS hook):
#   1. SIGUSR2, a stall where the event pump runs: the entry point reads its
#      clock after the pump now, so nothing is dropped;
#   2. SIGUSR1, the same stall after the clock read, which still skews the
#      estimate: the gate must see that the staleness is not shrinking and
#      re-anchor, however large it is.
# Prints JOINER-STALL-E2E-OK.
set -u
if [ -z "${DISPLAY:-}" ]; then
  exec xvfb-run -a -s "-screen 0 1280x800x24" "$0" "$@"
fi
. "$(dirname "$0")/lib.sh"
relay_check

STALL_MS=${STALL_MS:-2200}

PA=$(launch host); sleep 2
PB=$(launch joiner NEWTONIA_TEST_STALL_MS="$STALL_MS")
sleep 4
fail() { echo "FAIL: $1"; kill -9 $PA $PB 2>/dev/null; exit 1; }

WINS=$(newtonia_windows); A=$(echo "$WINS" | head -1); B=$(echo "$WINS" | tail -1)
[ "$A" != "$B" ] || fail "only one window"

nav_host $A
CODE=$(host_room_code host)
[ -n "$CODE" ] || fail "no room code"
echo "room code: $CODE"
nav_join $B "$CODE" joiner
for i in $(seq 1 30); do
  grep -aq "bootstrap adopted" "$OUT/joiner.log" && break; sleep 1
done
grep -aq "bootstrap adopted" "$OUT/joiner.log" || fail "never connected"
sleep 4  # a few seconds of ordinary play first
alive $PA host; alive $PB joiner

drops() { grep -ac "dropped stale" "$OUT/joiner.log"; }
stalls() { grep -ac "test: stalling" "$OUT/joiner.log"; }
# stall_round SIGNAL: signal the joiner and wait for the stall to be over
stall_round() {
  local before i
  before=$(stalls)
  kill -"$1" $PB
  for i in $(seq 1 20); do
    [ "$(stalls)" -gt "$before" ] && break; sleep 0.5
  done
  [ "$(stalls)" -gt "$before" ] || fail "the stall hook never ran"
  sleep $(( STALL_MS / 1000 + 1 ))
  alive $PA host; alive $PB joiner
}

echo "== round 1: ${STALL_MS} ms stall in the event pump"
D0=$(drops)
stall_round USR2
sleep 5
D1=$(drops)
echo "== stale drops after the pump stall: $((D1 - D0))"
# One or two can be real: an update already on its way while the backlog
# was applied. A wedge drops ten a second for as long as the game runs.
[ $((D1 - D0)) -le 3 ] || fail "joiner dropped $((D1 - D0)) updates after a pump stall"

echo "== round 2: ${STALL_MS} ms stall after the clock read"
stall_round USR1
RECOVERED=""
for i in $(seq 1 20); do
  sleep 0.5
  grep -aq "stale gate wedged" "$OUT/joiner.log" && { RECOVERED=1; break; }
done
[ -n "$RECOVERED" ] || fail "the stale gate never re-anchored after a late stall"
grep -a "stale gate wedged" "$OUT/joiner.log" | tail -1
D2=$(drops)
sleep 4
D3=$(drops)
echo "== stale drops in the 4 s after re-anchoring: $((D3 - D2))"
[ $((D3 - D2)) -le 3 ] || fail "joiner still dropping updates after re-anchoring"
alive $PA host; alive $PB joiner
grep -aq "connection lost\|auto-rejoining" "$OUT/joiner.log" && fail "joiner lost the host"

kill_pair $PA $PB
assert_clean "$OUT/host.log" "$OUT/joiner.log"
echo "JOINER-STALL-E2E-OK"
