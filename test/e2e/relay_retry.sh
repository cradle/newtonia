#!/bin/bash
# A join whose relay never arrives retries once by itself, at once.
#
# Field, Xbox dev kit 2026-11-02: a relay-only join's TURN Allocates went
# unanswered, libjuice gave up after 23.5 s, ICE failed at 63 s and the
# player read "COULD NOT CONNECT"; joining again by hand worked straight
# away. The transport now reports a relay-only pairing with no relay after
# 10 s (RtcTransport::relay_unavailable) and the lobby joins again once
# with a fresh transport and signalling socket (retry_join_after_relay_failure).
#
# The local relay mints no TURN credentials, so a relay-only transport here
# can never get a relay. NEWTONIA_NET_TEST_RELAY_FAIL_ONCE=1 makes only the
# joiner's FIRST attempt relay-only; the retry joins normally and must
# connect. A 4-seat room, so the host runs the waiting room (what every
# shipped build does) and offers the retry a fresh pairing; the 2-seat
# test room makes a single offer and cannot.
#
# MODE 3 is the other end (kit host, 2026-11-08): the HOST's transport for
# the joiner's first attempt gets no relay, so the host drops that pairing
# and the joiner, its answer sent, sat on FOUND THE HOST / CONNECTING until
# ICE gave up at ~40 s and said COULD NOT CONNECT. The joiner now joins
# again once when its first room join has not connected in 15 s
# (retry_join_after_connect_failure). Prints RELAY-RETRY-E2E-OK.
set -u
if [ -z "${DISPLAY:-}" ]; then
  exec xvfb-run -a -s "-screen 0 1280x800x24" "$0" "$@"
fi
. "$(dirname "$0")/lib.sh"
relay_check
export NEWTONIA_NET_TEST_SEATS=4

# MODE 1: no relay ever arrives, caught by the 10 s wait (after the answer).
# MODE 2: gathering ends at once with no relay and the answer is held back,
# so the failure is found before a session exists (the pre-session path).
run_mode() {
  MODE=$1; LIMIT=$2
  echo "== mode $MODE"
  # Fresh prefs per mode: the first run's save would add a CONTINUE row
  # and shift the menu the key presses below expect.
  export XDG_DATA_HOME="$OUT/xdg$MODE"
  if [ "$MODE" = 3 ]; then
    PA=$(launch host$MODE NEWTONIA_NET_TEST_HOST_RELAY_FAIL_ONCE=1)
    sleep 2
    PB=$(launch joiner$MODE)
  else
    PA=$(launch host$MODE)
    sleep 2
    PB=$(launch joiner$MODE NEWTONIA_NET_TEST_RELAY_FAIL_ONCE=$MODE)
  fi
  sleep 4

  WINS=$(newtonia_windows)
  A=$(echo "$WINS" | head -1); B=$(echo "$WINS" | tail -1)
  [ "$A" != "$B" ] || { echo "only one window"; kill $PA $PB; exit 1; }

  key $A Return; sleep 1; key $A s; key $A Return; sleep 1; key $A Return
  CODE=$(host_room_code host$MODE)
  [ -n "$CODE" ] || { echo "NO ROOM CODE"; kill $PA $PB; exit 1; }
  echo "room code: $CODE"

  nav_join $B "$CODE" joiner$MODE
  T0=$(date +%s)
  RETRIED=""
  for i in $(seq 1 40); do
    sleep 1; alive $PA host; alive $PB joiner
    grep -aq "joining room $CODE again with a fresh transport" "$OUT/joiner$MODE.log" && {
      RETRIED=$(( $(date +%s) - T0 )); break; }
  done
  [ -n "$RETRIED" ] || { echo "NO RETRY"; tail -30 "$OUT/joiner$MODE.log"; kill $PA $PB; exit 1; }
  echo "== retried after ${RETRIED}s"
  RELAY_LOG="$OUT/joiner$MODE.log"
  [ "$MODE" = 3 ] && RELAY_LOG="$OUT/host$MODE.log"
  grep -aq "relay-only - no TURN relay after" "$RELAY_LOG" || {
    echo "NO RELAY-FAILURE LINE"; kill $PA $PB; exit 1; }
  # 10 s relay wait plus the time the offer took; the old path took ~63 s.
  [ "$RETRIED" -le $LIMIT ] || { echo "RETRY TOO SLOW (${RETRIED}s)"; kill $PA $PB; exit 1; }

  for i in $(seq 1 30); do
    grep -aq "seat 2 filled" "$OUT/host$MODE.log" && break; sleep 1
  done
  grep -aq "seat 2 filled" "$OUT/host$MODE.log" || {
    echo "RETRY NEVER SEATED"; tail -30 "$OUT/joiner$MODE.log"; kill $PA $PB; exit 1; }
  echo "== seated after the retry; host starts"
  key $A Return; sleep 2
  for i in $(seq 1 30); do
    grep -aq "bootstrap adopted" "$OUT/joiner$MODE.log" && break; sleep 1
  done
  alive $PA host; alive $PB joiner
  grep -aq "bootstrap adopted" "$OUT/joiner$MODE.log" || {
    echo "RETRY DID NOT CONNECT"; tail -30 "$OUT/joiner$MODE.log"; kill $PA $PB; exit 1; }
  if [ "$MODE" = 2 ]; then
    grep -aq "transport failed during signaling" "$OUT/joiner$MODE.log" || {
      echo "MODE 2 DID NOT TAKE THE PRE-SESSION PATH"; kill $PA $PB; exit 1; }
  fi
  if [ "$MODE" = 3 ]; then
    grep -aq "first join not connected in time" "$OUT/joiner$MODE.log" || {
      echo "MODE 3 DID NOT TAKE THE CONNECT-TIMEOUT PATH"; kill $PA $PB; exit 1; }
    [ "$(grep -ac 'relay-only ICE policy ACTIVE' "$OUT/host$MODE.log")" -eq 1 ] || {
      echo "THE HOST'S SECOND TRANSPORT WAS RELAY-ONLY TOO"; kill $PA $PB; exit 1; }
  else
    [ "$(grep -ac 'relay-only ICE policy ACTIVE' "$OUT/joiner$MODE.log")" -eq 1 ] || {
      echo "THE RETRY WAS RELAY-ONLY TOO"; kill $PA $PB; exit 1; }
  fi
  grep -aq "rejoin\|LobbyFailed\|COULD NOT CONNECT" "$OUT/joiner$MODE.log" && {
    echo "THE FIRST FAILURE REACHED THE PLAYER"; kill $PA $PB; exit 1; }
  shot $B relay-retry-joiner$MODE

  kill $PA $PB 2>/dev/null; wait $PA $PB 2>/dev/null
  assert_clean "$OUT/host$MODE.log" "$OUT/joiner$MODE.log"
}

# MODE 4: a cold invite (+connect CODE, as the platform invite backends
# hand it over) whose first attempt is relay-only and so FAILS with no
# relay at ~10 s, before the 15 s connect timer. The invite rides the
# rejoin ctor but not its retry loop, so the auto-rejoin helper must not
# claim it (that retry never fired and stranded it on JOINING THE ROOM);
# its one retry is the first-join one (PR #641 review).
run_invite() {
  echo "== mode 4 (cold invite)"
  export XDG_DATA_HOME="$OUT/xdg4"
  PA=$(launch host4)
  sleep 4
  A=$(newtonia_windows | head -1)
  key $A Return; sleep 1; key $A s; key $A Return; sleep 1; key $A Return
  CODE=$(host_room_code host4)
  [ -n "$CODE" ] || { echo "NO ROOM CODE"; kill $PA; exit 1; }
  echo "room code: $CODE"
  env NEWTONIA_NET_TEST_RELAY_FAIL_ONCE=1 "$ROOT/newtonia" +connect "$CODE" \
    > "$OUT/joiner4.log" 2>&1 & PB=$!
  T0=$(date +%s)
  RETRIED=""
  for i in $(seq 1 30); do
    sleep 1; alive $PA host; alive $PB joiner
    grep -aq "first join failed after .* joining room $CODE again" "$OUT/joiner4.log" && {
      RETRIED=$(( $(date +%s) - T0 )); break; }
  done
  [ -n "$RETRIED" ] || { echo "NO RETRY"; tail -30 "$OUT/joiner4.log"; kill $PA $PB; exit 1; }
  echo "== retried after ${RETRIED}s"
  grep -aq "relay-only - no TURN relay after" "$OUT/joiner4.log" || {
    echo "NO RELAY-FAILURE LINE"; kill $PA $PB; exit 1; }
  # Failed before the 15 s timer: the transport's own failure got it.
  [ "$RETRIED" -le 15 ] || { echo "RETRY TOO SLOW (${RETRIED}s)"; kill $PA $PB; exit 1; }
  grep -aq "rejoin retry\|retrying in" "$OUT/joiner4.log" && {
    echo "THE AUTO-REJOIN LOOP CLAIMED THE INVITE"; kill $PA $PB; exit 1; }
  for i in $(seq 1 30); do
    grep -aq "seat 2 filled" "$OUT/host4.log" && break; sleep 1
  done
  grep -aq "seat 2 filled" "$OUT/host4.log" || {
    echo "INVITE RETRY NEVER SEATED"; tail -30 "$OUT/joiner4.log"; kill $PA $PB; exit 1; }
  grep -aq "cold invite failed" "$OUT/joiner4.log" && {
    echo "THE INVITE FAILED"; kill $PA $PB; exit 1; }
  echo "== invite seated after the retry"
  kill $PA $PB 2>/dev/null; wait $PA $PB 2>/dev/null
  assert_clean "$OUT/host4.log" "$OUT/joiner4.log"
}

# MODE 5: the same failure at a RUNNING game's rejoin door (field,
# 2026-12-11: a relay-only rejoin with no relay). The host has answered
# the first attempt and holds the lost seat for it; the joiner gives that
# attempt up and joins again at once. The host must drop the abandoned
# attempt when its socket leaves (it used to hold the seat until its own
# ICE timed out at ~40 s) and the relay must not refuse the second knock
# "room-full" for a seat held for the same pilot.
run_ingame() {
  echo "== mode 5 (running game's rejoin door)"
  export XDG_DATA_HOME="$OUT/xdg5"
  PA=$(launch host5)
  sleep 2
  PB=$(launch joiner5)
  sleep 4
  WINS=$(newtonia_windows)
  A=$(echo "$WINS" | head -1); B=$(echo "$WINS" | tail -1)
  [ "$A" != "$B" ] || { echo "only one window"; kill $PA $PB; exit 1; }
  key $A Return; sleep 1; key $A s; key $A Return; sleep 1; key $A Return
  CODE=$(host_room_code host5)
  [ -n "$CODE" ] || { echo "NO ROOM CODE"; kill $PA $PB; exit 1; }
  echo "room code: $CODE"
  nav_join $B "$CODE" joiner5
  for i in $(seq 1 30); do
    grep -aq "seat 2 filled" "$OUT/host5.log" && break; sleep 1
  done
  key $A Return; sleep 2
  for i in $(seq 1 30); do
    grep -aq "bootstrap adopted" "$OUT/joiner5.log" && break; sleep 1
  done
  grep -aq "bootstrap adopted" "$OUT/joiner5.log" || {
    echo "GAME NEVER STARTED"; kill $PA $PB; exit 1; }
  sleep 3
  kill -9 $PB 2>/dev/null; wait $PB 2>/dev/null
  for i in $(seq 1 30); do
    grep -aq "player 2 lost" "$OUT/host5.log" && break; sleep 1
  done
  grep -aq "player 2 lost" "$OUT/host5.log" || {
    echo "HOST NEVER NOTICED THE LOSS"; kill $PA; exit 1; }
  echo "== joiner killed; a new one knocks, first attempt relay-only"
  env NEWTONIA_NET_TEST_RELAY_FAIL_ONCE=1 "$ROOT/newtonia" +connect "$CODE" \
    > "$OUT/rejoiner5.log" 2>&1 & PB=$!
  for i in $(seq 1 40); do
    sleep 1; alive $PA host; alive $PB rejoiner
    grep -aq "player 2 rejoined" "$OUT/host5.log" && break
  done
  grep -aq "joining room $CODE again" "$OUT/rejoiner5.log" || {
    echo "NO RETRY"; tail -30 "$OUT/rejoiner5.log"; kill $PA $PB; exit 1; }
  grep -aq "room-full\|ROOM IS FULL" "$OUT/rejoiner5.log" && {
    echo "THE RETRY WAS REFUSED AS ROOM-FULL"; tail -30 "$OUT/rejoiner5.log"
    kill $PA $PB; exit 1; }
  grep -aq "left signalling after .* keeping it" "$OUT/host5.log" &&
  grep -aq "re-joined onto a stale session - re-offering" "$OUT/host5.log" || {
    echo "HOST KEPT THE ABANDONED ATTEMPT"; tail -30 "$OUT/host5.log"
    kill $PA $PB; exit 1; }
  grep -aq "player 2 rejoined" "$OUT/host5.log" || {
    echo "RETRY NEVER REJOINED"; tail -30 "$OUT/host5.log"; kill $PA $PB; exit 1; }
  echo "== rejoined after the retry"
  kill $PA $PB 2>/dev/null; wait $PA $PB 2>/dev/null
  assert_clean "$OUT/host5.log" "$OUT/rejoiner5.log"
}

# MODE 6: the other reading of the same event. A rejoiner's signalling
# socket drops after the answer and candidates have crossed, while its
# transport is still completing (both ends hold the remote candidates for
# 6 s, the socket closes at 2 s). The lobby plays that out on the transport
# it has, so the host must keep the attempt: tearing it down re-offers to a
# joiner with no socket and turns a recoverable drop into a failed attempt.
#
# "late" (mode 6 again, slower): the candidates are held past the 12 s at
# which the host gives a left attempt up for an unidentified waiter, and
# two sockets test that rule's edges. A nameless one knocks and leaves
# again: gone, it is nobody's waiter. A different pilot knocks close to
# the 12 s mark with its name announced 2 s after its socket: the host
# must wait for the name before judging. Either way the first attempt
# completes on the transport it has.
run_sigdrop() {
  LATE6=${1:-}
  T6=6; HOLD6=6000
  [ -z "$LATE6" ] || { T6=6x; HOLD6=14000; }
  echo "== mode 6 (rejoiner loses only its signalling socket${LATE6:+, slow connect})"
  export XDG_DATA_HOME="$OUT/xdg$T6"
  PA=$(launch host$T6 NEWTONIA_NET_TEST_CAND_HOLD_MS=$HOLD6)
  sleep 2
  PB=$(launch joiner$T6)
  sleep 4
  WINS=$(newtonia_windows)
  A=$(echo "$WINS" | head -1); B=$(echo "$WINS" | tail -1)
  [ "$A" != "$B" ] || { echo "only one window"; kill $PA $PB; exit 1; }
  key $A Return; sleep 1; key $A s; key $A Return; sleep 1; key $A Return
  CODE=$(host_room_code host$T6)
  [ -n "$CODE" ] || { echo "NO ROOM CODE"; kill $PA $PB; exit 1; }
  echo "room code: $CODE"
  nav_join $B "$CODE" joiner$T6
  for i in $(seq 1 30); do
    grep -aq "seat 2 filled" "$OUT/host$T6.log" && break; sleep 1
  done
  key $A Return; sleep 2
  for i in $(seq 1 30); do
    grep -aq "bootstrap adopted" "$OUT/joiner$T6.log" && break; sleep 1
  done
  grep -aq "bootstrap adopted" "$OUT/joiner$T6.log" || {
    echo "GAME NEVER STARTED"; kill $PA $PB; exit 1; }
  sleep 3
  kill -9 $PB 2>/dev/null; wait $PB 2>/dev/null
  for i in $(seq 1 30); do
    grep -aq "player 2 lost" "$OUT/host$T6.log" && break; sleep 1
  done
  grep -aq "player 2 lost" "$OUT/host$T6.log" || {
    echo "HOST NEVER NOTICED THE LOSS"; kill $PA; exit 1; }
  echo "== joiner killed; a new one knocks and drops its socket mid-connect"
  env NEWTONIA_NET_NAME=PILOTA NEWTONIA_NET_TEST_CAND_HOLD_MS=$HOLD6 \
    NEWTONIA_NET_TEST_SIGNAL_DROP_MS=2000 \
    "$ROOT/newtonia" +connect "$CODE" > "$OUT/rejoiner$T6.log" 2>&1 & PB=$!
  # A DIFFERENT pilot joins by code between the drop and the candidates'
  # release: the host offers the marked attempt's seat to the relay again
  # (mode 7), so this fresh join is admitted, and it must not end the
  # attempt that is still completing for someone else.
  PC=""; PD=""; N6=0
  for i in $(seq 1 50); do
    sleep 0.5; alive $PA host; alive $PB rejoiner
    if grep -aq "left signalling after .* not connected yet - keeping it" "$OUT/host$T6.log"; then
      N6=$((N6 + 1))
      if [ -z "$LATE6" ]; then
        [ -n "$PC" ] || { env NEWTONIA_NET_NAME=PILOTB "$ROOT/newtonia" \
          +connect "$CODE" > "$OUT/intruder$T6.log" 2>&1 & PC=$!; }
      else
        # The leave is noted ~2 s after the answer. A nameless socket
        # knocks now and is gone 2 s later; PILOTB knocks ~11 s after the
        # answer, its name held back 2 s, so it is nameless at the 12 s
        # mark.
        [ $N6 -ne 1 ] || { "$ROOT/newtonia" +connect "$CODE" \
          > "$OUT/passer$T6.log" 2>&1 & PD=$!; }
        [ $N6 -ne 5 ] || { kill -9 $PD 2>/dev/null; wait $PD 2>/dev/null; }
        [ $N6 -ne 17 ] || { env NEWTONIA_NET_NAME=PILOTB \
          NEWTONIA_NET_TEST_IDENT_DELAY_MS=2000 "$ROOT/newtonia" \
          +connect "$CODE" > "$OUT/intruder$T6.log" 2>&1 & PC=$!; }
      fi
    fi
    grep -aq "player 2 rejoined" "$OUT/host$T6.log" && break
  done
  [ -n "$PC" ] || { echo "THE SECOND PILOT NEVER JOINED"; kill $PA $PB; exit 1; }
  kill $PC 2>/dev/null; wait $PC 2>/dev/null
  if [ -n "$LATE6" ]; then
    grep -aq "left before it was identified - no longer waiting" "$OUT/host$T6.log" || {
      echo "HOST KEPT A WAITER THAT LEFT"; tail -30 "$OUT/host$T6.log"
      kill $PA $PB; exit 1; }
    grep -aq "TEST_IDENT_DELAY" "$OUT/intruder$T6.log" || {
      echo "THE SECOND PILOT'S NAME WAS NOT DELAYED"; kill $PA $PB; exit 1; }
    grep -aq "waiting unidentified - re-offering" "$OUT/host$T6.log" && {
      echo "HOST GAVE UP A LIVE ATTEMPT"; tail -30 "$OUT/host$T6.log"
      kill $PA $PB; exit 1; }
  fi
  grep -aq "is pilot 'PILOTB', not 'PILOTA' who holds the handshake - leaving it alone" "$OUT/host$T6.log" || {
    echo "HOST NEVER JUDGED THE SECOND PILOT"; tail -30 "$OUT/host$T6.log"
    kill $PA $PB; exit 1; }
  grep -aq "TEST_SIGNAL_DROP" "$OUT/rejoiner$T6.log" || {
    echo "THE SOCKET WAS NEVER DROPPED"; tail -30 "$OUT/rejoiner$T6.log"
    kill $PA $PB; exit 1; }
  grep -aq "left signalling after .* not connected yet - keeping it" "$OUT/host$T6.log" || {
    echo "HOST NEVER SAW THE LEAVE MID-CONNECT"; tail -30 "$OUT/host$T6.log"
    kill $PA $PB; exit 1; }
  grep -aq "abandoned by its joiner" "$OUT/host$T6.log" && {
    echo "HOST TORE DOWN A LIVE ATTEMPT"; tail -30 "$OUT/host$T6.log"
    kill $PA $PB; exit 1; }
  grep -aq "joining room $CODE again" "$OUT/rejoiner$T6.log" && {
    echo "THE REJOINER HAD TO START AGAIN"; tail -30 "$OUT/rejoiner$T6.log"
    kill $PA $PB; exit 1; }
  grep -aq "player 2 rejoined" "$OUT/host$T6.log" || {
    echo "NEVER REJOINED"; tail -30 "$OUT/host$T6.log"; kill $PA $PB; exit 1; }
  echo "== rejoined on the first attempt"
  kill $PA $PB 2>/dev/null; wait $PA $PB 2>/dev/null
  assert_clean "$OUT/host$T6.log" "$OUT/rejoiner$T6.log"
}

# MODE 7: the rejoiner backs out for good and comes back by code (field,
# 2026-12-14: a console joiner left its reconnect for the menu and joined
# again by code). Its second knock is a FRESH join, not a retry, so the
# relay counts it against the host's free seats: the host must stop
# counting the seat as taken once the first attempt's joiner has left
# signalling, or the relay answers "room-full" until the dead attempt's ICE
# times out ~40 s later. Both ends hold the remote candidates so the first
# attempt cannot connect before it is killed.
# With no name (and no account token) the host cannot recognise the pilot:
# it gives the left attempt 12 s from its answer to connect, then re-offers
# to whoever waits (run_backout with no argument).
run_backout() {
  NAME7=${1:-}
  T7=7; [ -n "$NAME7" ] || T7=7x
  echo "== mode 7 (rejoiner backs out, then joins again by code; pilot '${NAME7:-nameless}')"
  export XDG_DATA_HOME="$OUT/xdg$T7"
  PA=$(launch host$T7 NEWTONIA_NET_TEST_CAND_HOLD_MS=8000)
  sleep 2
  PB=$(launch joiner$T7)
  sleep 4
  WINS=$(newtonia_windows)
  A=$(echo "$WINS" | head -1); B=$(echo "$WINS" | tail -1)
  [ "$A" != "$B" ] || { echo "only one window"; kill $PA $PB; exit 1; }
  key $A Return; sleep 1; key $A s; key $A Return; sleep 1; key $A Return
  CODE=$(host_room_code host$T7)
  [ -n "$CODE" ] || { echo "NO ROOM CODE"; kill $PA $PB; exit 1; }
  echo "room code: $CODE"
  nav_join $B "$CODE" joiner$T7
  for i in $(seq 1 30); do
    grep -aq "seat 2 filled" "$OUT/host$T7.log" && break; sleep 1
  done
  key $A Return; sleep 2
  for i in $(seq 1 30); do
    grep -aq "bootstrap adopted" "$OUT/joiner$T7.log" && break; sleep 1
  done
  grep -aq "bootstrap adopted" "$OUT/joiner$T7.log" || {
    echo "GAME NEVER STARTED"; kill $PA $PB; exit 1; }
  sleep 3
  kill -9 $PB 2>/dev/null; wait $PB 2>/dev/null
  for i in $(seq 1 30); do
    grep -aq "player 2 lost" "$OUT/host$T7.log" && break; sleep 1
  done
  grep -aq "player 2 lost" "$OUT/host$T7.log" || {
    echo "HOST NEVER NOTICED THE LOSS"; kill $PA; exit 1; }
  echo "== joiner killed; a new one knocks and is killed mid-connect"
  env ${NAME7:+NEWTONIA_NET_NAME=$NAME7} NEWTONIA_NET_TEST_CAND_HOLD_MS=8000 \
    "$ROOT/newtonia" +connect "$CODE" > "$OUT/rejoiner7a.log" 2>&1 & PB=$!
  for i in $(seq 1 20); do
    grep -aq "rejoin answer for seat 2" "$OUT/host$T7.log" && break; sleep 0.5
  done
  grep -aq "rejoin answer for seat 2" "$OUT/host$T7.log" || {
    echo "HOST NEVER ADOPTED THE FIRST ATTEMPT"; tail -30 "$OUT/host$T7.log"
    kill $PA $PB; exit 1; }
  kill -9 $PB 2>/dev/null; wait $PB 2>/dev/null
  for i in $(seq 1 20); do
    grep -aq "left signalling after .* not connected yet - keeping it" "$OUT/host$T7.log" && break
    sleep 0.5
  done
  grep -aq "left signalling after .* not connected yet - keeping it" "$OUT/host$T7.log" || {
    echo "HOST NEVER SAW THE BACK-OUT"; tail -30 "$OUT/host$T7.log"; kill $PA; exit 1; }
  sleep 1
  echo "== the same pilot joins again by code (a fresh join)"
  env ${NAME7:+NEWTONIA_NET_NAME=$NAME7} "$ROOT/newtonia" +connect "$CODE" \
    > "$OUT/rejoiner7b.log" 2>&1 & PB=$!
  LIMIT7=12; [ -n "$NAME7" ] || LIMIT7=22
  for i in $(seq 1 $LIMIT7); do
    sleep 1; alive $PA host; alive $PB rejoiner
    grep -aq "player 2 rejoined" "$OUT/host$T7.log" && break
  done
  grep -aq "room-full\|ROOM IS FULL" "$OUT/rejoiner7b.log" && {
    echo "THE FRESH JOIN WAS REFUSED AS ROOM-FULL"; tail -30 "$OUT/rejoiner7b.log"
    kill $PA $PB; exit 1; }
  grep -aq "player 2 rejoined" "$OUT/host$T7.log" || {
    echo "NEVER REJOINED INSIDE $LIMIT7 s"; tail -30 "$OUT/host$T7.log"
    tail -30 "$OUT/rejoiner7b.log"; kill $PA $PB; exit 1; }
  if [ -n "$NAME7" ]; then
    grep -aq "abandoned by its joiner" "$OUT/host$T7.log" || {
      echo "THE HOST DID NOT RECOGNISE ITS PILOT"; tail -30 "$OUT/host$T7.log"
      kill $PA $PB; exit 1; }
  else
    grep -aq "is waiting unidentified - re-offering" "$OUT/host$T7.log" || {
      echo "THE HOST DID NOT GIVE THE LEFT ATTEMPT UP"; tail -30 "$OUT/host$T7.log"
      kill $PA $PB; exit 1; }
  fi
  echo "== rejoined by code"
  kill $PA $PB 2>/dev/null; wait $PA $PB 2>/dev/null
  assert_clean "$OUT/host$T7.log" "$OUT/rejoiner7b.log"
}

if [ "${ONLY_MODE:-}" = 7 ]; then
  run_backout PILOTA
  sleep 2
  run_backout
  echo "RELAY-RETRY-E2E-OK"
  exit 0
fi
if [ "${ONLY_MODE:-}" = 6 ]; then
  run_sigdrop
  sleep 2
  run_sigdrop late
  echo "RELAY-RETRY-E2E-OK"
  exit 0
fi
if [ "${ONLY_MODE:-}" = 5 ]; then
  run_ingame
  echo "RELAY-RETRY-E2E-OK"
  exit 0
fi
run_mode 1 25
sleep 2
run_mode 2 12
sleep 2
run_mode 3 22
sleep 2
run_invite
sleep 2
run_ingame
sleep 2
run_sigdrop
sleep 2
run_sigdrop late
sleep 2
run_backout PILOTA
sleep 2
run_backout
echo "RELAY-RETRY-E2E-OK"
