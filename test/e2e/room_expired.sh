#!/bin/bash
# Room-ended-by-the-server e2e: the room server ends a room that already
# exists (its age limit, a day on the real one) with {t:"err",
# reason:"expired"}. The host must treat that as the room being lost
# ("room <code> lost (expired)", the THE ROOM WAS LOST screen for an empty
# room), not as a server that never answered: no manual codes, and on a
# build without them (NEWTONIA_NET_TEST_NO_MANUAL_CODES=1) no "host failed"
# screen either. A stand-in server (fake_expiring_relay.mjs) plays the room
# server, since the real age limit cannot be reached in a test. Runs the
# host twice, once as each kind of build.
# The lost room's LAN door must shut with it: a LAN joiner answering the
# beacon of a host that is on THE ROOM WAS LOST would pull it off that
# screen into a connection nobody asked for. So in the first run a joiner
# opens the JOIN screen after the room is lost and must find no LAN host;
# a control host (its relay pointed at a dead port, so it sits in the
# manual fallback with its door open) is what that joiner then does find,
# which shows its browse was live all along.
# Prints ROOM-EXPIRED-OK on success. Requires node on PATH.
set -u
if [ -z "${DISPLAY:-}" ]; then
  exec xvfb-run -a -s "-screen 0 1280x800x24" "$0" "$@"
fi
PORT="${NEWTONIA_TEST_RELAY_PORT:-8799}"
export NEWTONIA_SIGNAL_URL="ws://127.0.0.1:$PORT/ws"
export NEWTONIA_LAN_PORT="${NEWTONIA_LAN_PORT:-42631}"
. "$(dirname "$0")/lib.sh"

PORT=$PORT EXPIRE_MS=4000 node "$(dirname "$0")/fake_expiring_relay.mjs" \
  > "$OUT/relay.log" 2>&1 &
FR=$!
trap 'kill $FR 2>/dev/null' EXIT
for i in $(seq 1 20); do
  grep -aq "LISTENING" "$OUT/relay.log" && break
  sleep 0.5
done
grep -aq "LISTENING" "$OUT/relay.log" ||
  { echo "FAIL: the stand-in room server did not start"; cat "$OUT/relay.log"; exit 1; }

wait_log() {  # wait_log NAME PATTERN SECONDS
  local i
  for i in $(seq 1 $(($3 * 2))); do
    grep -aq "$2" "$OUT/$1.log" && return 0
    sleep 0.5
  done
  return 1
}

PIDS=""
fail() { echo "FAIL: $*"; kill $PIDS 2>/dev/null; exit 1; }

# start NAME [VAR=VAL ...]: launch an instance; its pid lands in PID and its
# window id (the one that was not there before) in WIN.
start() {
  local before after i
  before=$(newtonia_windows)
  PID=$(launch "$@")
  PIDS="$PIDS $PID"
  WIN=""
  for i in $(seq 1 20); do
    sleep 0.5
    after=$(newtonia_windows)
    WIN=$(comm -13 <(echo "$before" | sort) <(echo "$after" | sort) | head -1)
    [ -n "$WIN" ] && break
  done
  [ -n "$WIN" ] || fail "no window for $1"
  sleep 3  # the attract screen is up and taking keys
}

# lan_door_check: with the host (pid $1) on THE ROOM WAS LOST, a joiner on
# the JOIN screen must not find it on the LAN.
lan_door_check() {
  local host_pid=$1 pj pc i
  grep -aq "lan announce up" "$OUT/host.log" ||
    fail "the host never opened its LAN door (the closed-door check would prove nothing)"
  start joiner
  pj=$PID
  # attract -> menu -> ONLINE -> JOIN: the code entry screen, LAN browse on.
  key $WIN Return; sleep 1; key $WIN s; key $WIN Return; sleep 1
  key $WIN s; key $WIN Return
  echo "== watching for a (forbidden) discovery of the lost room's host for 8s"
  for i in $(seq 1 8); do
    sleep 1
    grep -aq "lan host found" "$OUT/joiner.log" &&
      fail "the lost room's LAN door is still open (a joiner found the host)"
  done
  alive $host_pid host; alive $pj joiner
  start control NEWTONIA_SIGNAL_URL="ws://127.0.0.1:9/ws"
  pc=$PID
  nav_host $WIN
  wait_log joiner "lan host found" 40 ||
    { tail -20 "$OUT/control.log"
      fail "the joiner never found the control host (its browse was not running, so the empty 8 s proved nothing)"; }
  alive $host_pid host
  kill $pj $pc 2>/dev/null; wait $pj $pc 2>/dev/null
}

run_host() {  # run_host NAME [VAR=VAL ...]
  local name=$1
  local pid win
  PIDS=""
  start "$@"
  pid=$PID; win=$WIN
  nav_host "$win"
  if ! wait_log "$name" "\[lobby\] room QXKZV (" 20; then
    tail -20 "$OUT/$name.log"
    fail "$name never got its room from the stand-in server"
  fi
  if ! wait_log "$name" "\[lobby\] room QXKZV lost (expired)" 20; then
    tail -20 "$OUT/$name.log"
    fail "$name did not treat the ended room as a lost room"
  fi
  sleep 1
  alive $pid "$name"
  shot "$win" "room-expired-$name"
  [ "$name" = host ] && lan_door_check $pid
  if grep -aq "manual fallback" "$OUT/$name.log"; then
    fail "$name fell back to the manual codes"
  fi
  if grep -aq "\[lobby\] host failed:" "$OUT/$name.log"; then
    fail "$name showed the could-not-reach screen for a room that existed"
  fi
  if grep -aq "lan joiner completed" "$OUT/$name.log"; then
    fail "$name took a LAN joiner after its room was lost"
  fi
  kill $pid 2>/dev/null; wait $pid 2>/dev/null
  wait_no_windows
}

run_host host
run_host host-nocodes NEWTONIA_NET_TEST_NO_MANUAL_CODES=1
echo "ROOM-EXPIRED-OK"
