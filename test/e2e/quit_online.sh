#!/bin/bash
# Quitting with something online still open: the process must END.
#
# The window's close button (and SIGTERM, the same path: SDL_QUIT ->
# glutLeaveMainLoop -> exit) leaves through exit() with the room, join or
# game it interrupted still alive, and the atexit handler then stops the
# transport library (net_shutdown). libdatachannel's cleanup deadlocks on a
# handle the game has not closed, so on Windows, where that handler runs,
# the process stayed behind with no window (2026-12-21, NETPLAY.md).
# NEWTONIA_TEST_NET_SHUTDOWN=1 makes this build take the Windows path.
#
# Three quits, each with different handles open:
#   1. a host alone in its room            (the signalling socket)
#   2. both sides of a running game        (connection + channels + socket)
#   3. both sides of a join in progress    (a connection still pairing)
# Each must exit within QUIT_LIMIT seconds and log that the library stopped
# after closing at least one handle. Prints QUIT-ONLINE-E2E-OK. See
# TESTING.md.
set -u
if [ -z "${DISPLAY:-}" ]; then
  exec xvfb-run -a -s "-screen 0 1280x800x24" "$0" "$@"
fi
. "$(dirname "$0")/lib.sh"
relay_check
export NEWTONIA_TEST_NET_SHUTDOWN=1

QUIT_LIMIT=15   # net_shutdown gives up by itself after 10 s; a hang never ends

# gone PID: the process has ended (a zombie nobody reaped counts as ended)
gone() {
  kill -0 "$1" 2>/dev/null || return 0
  grep -q "^State:[[:space:]]*Z" "/proc/$1/status" 2>/dev/null
}

# quit_check PID LOGNAME WHAT: ask the instance to quit, and fail unless it
# ends and its log shows the library stopping with something still open.
quit_check() {
  local pid=$1 log="$OUT/$2.log" what=$3 i
  kill -TERM "$pid" 2>/dev/null
  for i in $(seq 1 $((QUIT_LIMIT * 2))); do
    gone "$pid" && break
    sleep 0.5
  done
  if ! gone "$pid"; then
    echo "FAIL: $2 still running ${QUIT_LIMIT}s after quitting $what"
    tail -5 "$log"
    kill -9 "$pid" 2>/dev/null
    exit 1
  fi
  grep -aqE "net: shutdown, transport threads stopped \([0-9]+ ms, [1-9][0-9]* open handle" "$log" || {
    echo "FAIL: $2 quit $what without closing an open handle first:"
    grep -a "net: shutdown" "$log" || echo "  (no shutdown line at all)"
    exit 1
  }
  echo "   $2 ended: $(grep -a "net: shutdown" "$log" | tail -1 | sed 's/.*net: shutdown, //')"
}

cleanup() { kill -9 ${PIDS:-} 2>/dev/null; }
trap cleanup EXIT
PIDS=""

echo "== 1. host alone in its room"
PA=$(launch host1); PIDS="$PIDS $PA"
sleep 4
A=$(newtonia_windows | tail -1)
nav_host "$A"
CODE=$(host_room_code host1)
[ -n "$CODE" ] || { echo "NO ROOM CODE"; exit 1; }
sleep 2
quit_check "$PA" host1 "an open room"
wait_no_windows

echo "== 2. both sides of a running game"
PA=$(launch host2); PIDS="$PIDS $PA"
sleep 2
PB=$(launch joiner2); PIDS="$PIDS $PB"
sleep 4
WINS=$(newtonia_windows)
A=$(echo "$WINS" | head -1); B=$(echo "$WINS" | tail -1)
[ "$A" != "$B" ] || { echo "only one window"; exit 1; }
nav_host "$A"
CODE=$(host_room_code host2)
[ -n "$CODE" ] || { echo "NO ROOM CODE"; exit 1; }
nav_join "$B" "$CODE" joiner2
for _ in $(seq 1 40); do
  grep -aq "bootstrap adopted" "$OUT/joiner2.log" && break
  sleep 1
done
grep -aq "bootstrap adopted" "$OUT/joiner2.log" || { echo "NO BOOTSTRAP"; exit 1; }
sleep 2
alive "$PA" host2; alive "$PB" joiner2
quit_check "$PB" joiner2 "a running game"
quit_check "$PA" host2 "a running game"
wait_no_windows

echo "== 3. a joiner still connecting"
# Both ends sit on the other's candidates for HOLD ms, so the pair stays
# mid-handshake (connection made, nothing open on it yet) while it quits.
HOLD=12000
# A fresh pref dir: step 2's game left a save, and a CONTINUE row would
# shift the menu rows nav_host/nav_join encode.
export XDG_DATA_HOME="$OUT/xdg3"
PA=$(launch host3 NEWTONIA_NET_TEST_CAND_HOLD_MS=$HOLD); PIDS="$PIDS $PA"
sleep 2
PB=$(launch joiner3 NEWTONIA_NET_TEST_CAND_HOLD_MS=$HOLD); PIDS="$PIDS $PB"
sleep 4
WINS=$(newtonia_windows)
A=$(echo "$WINS" | head -1); B=$(echo "$WINS" | tail -1)
[ "$A" != "$B" ] || { echo "only one window"; exit 1; }
nav_host "$A"
CODE=$(host_room_code host3)
[ -n "$CODE" ] || { echo "NO ROOM CODE"; exit 1; }
nav_join "$B" "$CODE" joiner3
sleep 3
alive "$PB" joiner3
grep -aq "bootstrap adopted" "$OUT/joiner3.log" &&
  { echo "joiner3 connected before the quit - not a join in progress"; exit 1; }
quit_check "$PB" joiner3 "a join in progress"
quit_check "$PA" host3 "a join in progress"

assert_clean "$OUT"/host*.log "$OUT"/joiner*.log
echo "QUIT-ONLINE-E2E-OK"
