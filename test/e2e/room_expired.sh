#!/bin/bash
# Room-ended-by-the-server e2e: the room server ends a room that already
# exists (its age limit, a day on the real one) with {t:"err",
# reason:"expired"}. The host must treat that as the room being lost
# ("room <code> lost (expired)", the THE ROOM WAS LOST screen for an empty
# room), not as a server that never answered: no manual codes, and on a
# build without them (NEWTONIA_NET_TEST_NO_MANUAL_CODES=1) no "host failed"
# screen either. A stand-in server (fake_expiring_relay.mjs) plays the room
# server, since the real age limit cannot be reached in a test. Runs the
# host twice, once as each kind of build. Prints ROOM-EXPIRED-OK on
# success. Requires node on PATH.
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

run_host() {  # run_host NAME [VAR=VAL ...]
  local name=$1; shift
  local pid win
  pid=$(launch "$name" "$@")
  sleep 4
  win=$(newtonia_windows | head -1)
  [ -n "$win" ] || { echo "FAIL: no window ($name)"; kill $pid; exit 1; }
  nav_host "$win"
  if ! wait_log "$name" "\[lobby\] room QXKZV (" 20; then
    echo "FAIL: $name never got its room from the stand-in server"
    tail -20 "$OUT/$name.log"; kill $pid; exit 1
  fi
  if ! wait_log "$name" "\[lobby\] room QXKZV lost (expired)" 20; then
    echo "FAIL: $name did not treat the ended room as a lost room"
    tail -20 "$OUT/$name.log"; kill $pid; exit 1
  fi
  sleep 1
  alive $pid "$name"
  shot "$win" "room-expired-$name"
  if grep -aq "manual fallback" "$OUT/$name.log"; then
    echo "FAIL: $name fell back to the manual codes"; kill $pid; exit 1
  fi
  if grep -aq "\[lobby\] host failed:" "$OUT/$name.log"; then
    echo "FAIL: $name showed the could-not-reach screen for a room that existed"
    kill $pid; exit 1
  fi
  kill $pid 2>/dev/null; wait $pid 2>/dev/null
  wait_no_windows
}

run_host host
run_host host-nocodes NEWTONIA_NET_TEST_NO_MANUAL_CODES=1
echo "ROOM-EXPIRED-OK"
