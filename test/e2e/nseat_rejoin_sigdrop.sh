#!/bin/bash
# Two pilots rejoin a running three-player game; the first loses only its
# signalling socket mid-connect. Both must get their seats back.
#
# The rejoin door serves one parked seat at a time. A joiner whose
# signalling socket closes after its answer and candidates have crossed
# carries on with its transport, so the host keeps that attempt
# ("left signalling ... keeping it"). A DIFFERENT pilot arriving meanwhile,
# for the other parked seat, must not end it: only the same pilot coming
# back on a new socket does (net_host_rejoin_flap_check). Both ends hold
# remote candidates for 6 s (NEWTONIA_NET_TEST_CAND_HOLD_MS) so the first
# attempt is still unconnected when the second pilot knocks.
#
# Then the other half, the field case (2026-12-11): seat 3's pilot rejoins
# with a first attempt that cannot connect (relay-only, no relay here),
# gives it up and joins again at once. The host must hand the door to that
# retry instead of holding the dead attempt until its ICE checks time out.
# Prints NSEAT-REJOIN-SIGDROP-OK.
set -u
if [ -z "${DISPLAY:-}" ]; then
  exec xvfb-run -a -s "-screen 0 1280x800x24" "$0" "$@"
fi
cd "$(dirname "$0")"

# TOKENS=1 (nseat_rejoin_sigdrop_token.sh): the same two halves with
# VERIFIED pilots who share one display name. It runs its own FAKE_VERIFY
# relay, where NEWTONIA_NET_TEST_CRED doubles as the account id
# (nseat_ban_token.sh's pattern), so each socket carries the worker's
# account token. Two accounts under one name must read as two pilots (the
# token decides, the name does not), and the same account back on a new
# socket must read as the retry.
TOKENS="${TOKENS:-}"
if [ -n "$TOKENS" ]; then
  PORT="${SIGDROP_TOKEN_RELAY_PORT:-8793}"
  export NEWTONIA_SIGNAL_URL="ws://127.0.0.1:$PORT/ws"
fi
. ./lib.sh
if [ -n "$TOKENS" ]; then
  # A private wrangler state dir: see nseat_ban_token.sh.
  WSTATE=$(mktemp -d /tmp/nseat_sigdrop_wrangler.XXXXXX) || {
    echo "FATAL: could not create private relay state"; exit 1;
  }
  ( cd ../../signal &&
    exec npx wrangler@4 dev --local --port "$PORT" --persist-to "$WSTATE" \
         --var FAKE_VERIFY:1 ) \
    > /tmp/nseat_sigdrop_wrangler.log 2>&1 &
  WPID=$!
  trap 'kill_tree "$WPID" 2>/dev/null; rm -rf "$WSTATE"' EXIT
  echo "== starting FAKE_VERIFY relay on :$PORT (pid $WPID)"
  for _ in $(seq 1 90); do
    curl -s -o /dev/null "http://127.0.0.1:$PORT/" && break
    kill -0 $WPID 2>/dev/null || {
      echo "relay died:"; cat /tmp/nseat_sigdrop_wrangler.log; exit 1; }
    sleep 1
  done
fi
relay_check

SEATS=3
export NEWTONIA_NET_TEST_SEATS=$SEATS
# pilot_env I: the identity of pilot I (1 or 2).
pilot_env() {
  if [ -n "$TOKENS" ]; then
    echo "NEWTONIA_NET_NAME=TWIN NEWTONIA_NET_TEST_CRED=ACCT$1"
  else
    echo "NEWTONIA_NET_NAME=PILOT$1"
  fi
}
room_joiner_env() { pilot_env "$1"; }
room_setup "$SEATS" NEWTONIA_NET_TEST_CAND_HOLD_MS=6000

wait_host() {  # wait_host "pattern" seconds
  local _
  for _ in $(seq 1 "$2"); do
    grep -aq "$1" "$OUT/host.log" && return 0
    sleep 1
  done
  return 1
}

fly_all 3
echo "== SIGKILL both joiners"
kill -9 "${ROOM_PIDS[1]}" "${ROOM_PIDS[2]}"
wait "${ROOM_PIDS[1]}" "${ROOM_PIDS[2]}" 2>/dev/null
ROOM_PIDS[1]=; ROOM_WINS[1]=; ROOM_PIDS[2]=; ROOM_WINS[2]=
wait_host "seat 2 lost" 45 || room_fail "SEAT 2 LOSS NEVER DETECTED" host
wait_host "seat 3 lost" 45 || room_fail "SEAT 3 LOSS NEVER DETECTED" host
sleep 2

echo "== PILOT1 rejoins and drops its signalling socket 2 s in"
env $(pilot_env 1) NEWTONIA_NET_TEST_CAND_HOLD_MS=6000 \
    NEWTONIA_NET_TEST_SIGNAL_DROP_MS=2000 \
    "$ROOT/newtonia" +connect "$ROOM_CODE" > "$OUT/rejoinerA.log" 2>&1 &
PA=$!; ROOM_PIDS[1]=$PA
wait_host "left signalling after .* not connected yet - keeping it" 20 ||
  room_fail "HOST NEVER SAW THE LEAVE MID-CONNECT" host
echo "== PILOT2 knocks while PILOT1's attempt is still connecting"
env $(pilot_env 2) "$ROOT/newtonia" +connect "$ROOM_CODE" \
    > "$OUT/rejoinerB.log" 2>&1 &
PB=$!; ROOM_PIDS[2]=$PB
wait_host "player [23] rejoined" 40 || room_fail "PILOT1 NEVER REJOINED" host
# Which seat each pilot comes back to is the host's choice, not the
# driver's, and it is only settled once they connect. The door offers the
# parked seats in the order they were lost, and one kill -9 of both joiners
# leaves that order to whose last INPUT landed first; then the pilot's name
# moves them to their OWN seat when it matches one ("identity-matched seat 2
# (door was 3)"). So neither "2 then 3" (failed both attempts of a CI run on
# 2026-12-14) nor the seat the kept attempt was for (the same on 2026-12-22)
# tells. The door is serialized and PILOT1 holds it, so the first seat back
# is PILOT1's (SA) and PILOT2 gets the other (SB).
SA=$(sed -n 's/.*net: player \([23]\) rejoined.*/\1/p' "$OUT/host.log" | head -1)
case "$SA" in
  2) SB=3 ;;
  3) SB=2 ;;
  *) room_fail "NO SEAT FOR PILOT1 ('$SA')" host ;;
esac
wait_host "player $SB rejoined" 60 || room_fail "PILOT2 NEVER REJOINED" host
room_alive
grep -aq "abandoned by its joiner\|dropping the stale adoption" "$OUT/host.log" &&
  room_fail "ANOTHER PILOT'S ARRIVAL TORE DOWN A LIVE ATTEMPT" host
grep -aq "joining room $ROOM_CODE again" "$OUT/rejoinerA.log" &&
  room_fail "PILOT1 HAD TO START AGAIN" rejoinerA
if [ -n "$TOKENS" ]; then
  grep -aq "is a different verified account" "$OUT/host.log" ||
    room_fail "THE ACCOUNT TOKENS NEVER DECIDED IT" host
else
  grep -aq "is pilot 'PILOT2', not 'PILOT1'" "$OUT/host.log" ||
    room_fail "THE RESOLVER NEVER RAN" host
fi
echo "both back (PILOT1 seat $SA, PILOT2 seat $SB), PILOT1 on its first attempt"

echo "== SIGKILL PILOT2 again; its next rejoin gives up its first attempt"
kill -9 "$PB"; wait "$PB" 2>/dev/null
ROOM_PIDS[2]=
LOSSES=$(grep -ac "player $SB lost - room" "$OUT/host.log")
for _ in $(seq 1 45); do
  [ "$(grep -ac "player $SB lost - room" "$OUT/host.log")" -gt "$LOSSES" ] && break
  sleep 1
done
[ "$(grep -ac "player $SB lost - room" "$OUT/host.log")" -gt "$LOSSES" ] ||
  room_fail "SECOND SEAT $SB LOSS NEVER DETECTED" host
sleep 2
REJOINS=$(grep -ac "player $SB rejoined" "$OUT/host.log")
START=$(date +%s)
env $(pilot_env 2) NEWTONIA_NET_TEST_RELAY_FAIL_ONCE=1 \
    "$ROOT/newtonia" +connect "$ROOM_CODE" > "$OUT/rejoinerC.log" 2>&1 &
PC=$!; ROOM_PIDS[2]=$PC
for _ in $(seq 1 45); do
  [ "$(grep -ac "player $SB rejoined" "$OUT/host.log")" -gt "$REJOINS" ] && break
  sleep 1
done
ELAPSED=$(( $(date +%s) - START ))
[ "$(grep -ac "player $SB rejoined" "$OUT/host.log")" -gt "$REJOINS" ] ||
  room_fail "THE RETRY NEVER REJOINED" host
grep -aq "joining room $ROOM_CODE again" "$OUT/rejoinerC.log" ||
  room_fail "NO RETRY" rejoinerC
grep -aq "room-full\|ROOM IS FULL" "$OUT/rejoinerC.log" &&
  room_fail "THE RETRY WAS REFUSED AS ROOM-FULL" rejoinerC
BACK="pilot 'PILOT2' back"
[ -n "$TOKENS" ] && BACK="account '(verified)' back"
grep -aq "abandoned by its joiner (jid .* gone, $BACK" "$OUT/host.log" ||
  room_fail "HOST WAITED OUT THE ABANDONED ATTEMPT" host
# 10 s relay wait + the 6 s candidate hold on the retry; the ICE timeout
# this replaces is ~40 s on top of the relay wait.
[ "$ELAPSED" -lt 35 ] || room_fail "RETRY TOOK ${ELAPSED}s (>= 35)" host
echo "retry rejoined in ${ELAPSED}s"

sleep 2
room_alive
room_kill_all
assert_clean "$OUT/host.log" "$OUT"/rejoiner*.log
echo "NSEAT-REJOIN-SIGDROP-OK"
