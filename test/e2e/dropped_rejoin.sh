#!/bin/bash
# A player dropped from a game who types its room code again is rejoining,
# not joining afresh (field, 2026-12-25: the host's network was down, the
# dropped player's automatic rejoin had given up, and typing the code said
# THAT ROOM IS FULL - the relay still held the host's last seat count, in
# which the dropped player's own seat was taken).
#
#   1. Host + joiner pair up and play; the room reports no free seat.
#   2. The host is frozen (SIGSTOP): its relay socket stays open, so the
#      relay goes on answering from the last seat report. A knock from
#      anyone else is refused "room-full" (asserted with a probe).
#   3. The joiner's automatic rejoin runs out its budget and gives up.
#   4. The joiner goes back to JOIN and enters the same code. The relay
#      must take that knock (it carries the seat's rejoin token), and once
#      the host is running again the joiner is back in the same game.
#   5. The joiner then leaves on purpose (EXIT TO MENU). That seat is
#      given up: entering the code once more is an ordinary join.
#
# Prints DROPPED-REJOIN-E2E-OK. See TESTING.md.
set -u
if [ -z "${DISPLAY:-}" ]; then
  exec xvfb-run -a -s "-screen 0 1280x800x24" "$0" "$@"
fi
. "$(dirname "$0")/lib.sh"
relay_check

PA=""; PB=""
fail() {
  echo "FAIL: $1"
  [ -n "$PA" ] && kill -CONT "$PA" 2>/dev/null
  kill_pair $PA $PB
  exit 1
}

wait_log() {  # $1=logname $2=pattern $3=timeout_s
  local i
  for i in $(seq 1 "$3"); do
    grep -aq "$2" "$OUT/$1.log" && return 0
    sleep 1
  done
  return 1
}

wait_new_window() {
  local before="$1" w="" i
  for i in $(seq 1 30); do
    w=$(new_window_since "$before")
    [ -n "$w" ] && { echo "$w"; return 0; }
    sleep 0.5
  done
  return 1
}

# A knock on the relay from somebody who was never in the room.
probe_fresh() {
  NEWTONIA_SIGNAL_URL="$NEWTONIA_SIGNAL_URL" PROBE_QS="?role=join&code=$1&rt=1" node -e '
    const ws = new WebSocket(process.env.NEWTONIA_SIGNAL_URL + process.env.PROBE_QS);
    ws.onmessage = (m) => {
      const f = JSON.parse(m.data);
      if (f.t === "joined") { console.log("JOINED"); ws.close(); process.exit(0); }
      if (f.t === "err") { console.log("ERR:" + f.reason); ws.close(); process.exit(0); }
    };
    ws.onerror = () => { console.log("WSERR"); process.exit(1); };
    setTimeout(() => { console.log("TIMEOUT"); process.exit(1); }, 8000);
  '
}

# enter_code WINDOW CODE LOGNAME: on the code screen. The clipboard join
# fires by itself when the host can answer for the clipboard (lib.sh's
# nav_join); a frozen host cannot, and then the code is typed.
enter_code() {
  local w=$1 code=$2 log=$3 before=$4 c i
  for i in $(seq 1 12); do
    [ "$(join_count "$log")" -gt "$before" ] && return 0
    sleep 0.5
  done
  for c in $(printf '%s' "$code" | tr '[:upper:]' '[:lower:]' | grep -o .); do
    key "$w" "$c"
  done
  for i in $(seq 1 10); do
    [ "$(join_count "$log")" -gt "$before" ] && return 0
    sleep 0.5
  done
  return 1
}

fresh_menu_state
BEFORE=$(newtonia_windows)
PA=$(launch host)
A=$(wait_new_window "$BEFORE") || fail "no host window"
BEFORE=$(newtonia_windows)
PB=$(launch joiner)
B=$(wait_new_window "$BEFORE") || fail "no joiner window"
wait_for_menu host || fail "host never reached the menu"
wait_for_menu joiner || fail "joiner never reached the menu"

nav_host "$A"
CODE=$(host_room_code host)
[ -n "$CODE" ] || fail "no room code"
echo "room code: $CODE"
nav_join "$B" "$CODE" joiner
for i in $(seq 1 25); do
  grep -aq "bootstrap adopted" "$OUT/joiner.log" &&
    grep -aq "net: seats free 0 reported" "$OUT/host.log" && break
  sleep 1
done
alive $PA host; alive $PB joiner
grep -aq "bootstrap adopted" "$OUT/joiner.log" || fail "never connected"
grep -aq "net: seats free 0 reported" "$OUT/host.log" || fail "host never reported a full room"

echo "== freeze the host; the joiner's automatic rejoin must give up"
kill -STOP $PA
wait_log joiner "auto-rejoining room" 60 || fail "joiner never noticed the lost host"
wait_log joiner "rejoin gave up" 120 || fail "the automatic rejoin never gave up"
sleep 1
alive $PB joiner

R=$(probe_fresh "$CODE")
[ "$R" = "ERR:room-full" ] ||
  fail "a stranger's knock was not refused (got $R): the room is not in the state this test needs"

echo "== the dropped joiner enters the same code"
N=$(join_count joiner)
key "$B" Return; sleep 1            # failure screen -> HOST / JOIN
key "$B" s; key "$B" Return; sleep 1  # JOIN
enter_code "$B" "$CODE" joiner "$N" || fail "the joiner never sent the join"
sleep 4
alive $PB joiner
shot "$B" dropped-rejoin-waiting
grep -a "\[lobby\] relay err" "$OUT/joiner.log" | tail -1 | grep -q "room-full" &&
  fail "the dropped joiner was told THAT ROOM IS FULL"
grep -a "\[lobby\] joining room" "$OUT/joiner.log" | tail -1 | grep -q "as a rejoin" ||
  fail "the join was not sent as a rejoin"

echo "== wake the host; the joiner must land back in the same game"
kill -CONT $PA
BACK=""
for i in $(seq 1 60); do
  sleep 1; alive $PA host; alive $PB joiner
  grep -aq "player 2 rejoined" "$OUT/host.log" &&
    [ "$(grep -ac 'bootstrap adopted' "$OUT/joiner.log")" -ge 2 ] && { BACK=1; break; }
done
[ -n "$BACK" ] || { tail -30 "$OUT/joiner.log"; fail "the joiner never got back into the game"; }
echo "== back in the game"

echo "== the joiner leaves on purpose: the next join is an ordinary one"
# The host paused on the loss and the pause is shared, so the joiner is
# back on the pause menu already (Esc there would resume). s clamps on its
# last row, EXIT TO MENU.
sleep 2
grep -a "net: pause state" "$OUT/joiner.log" | tail -1 | grep -q paused ||
  fail "the joiner is not on the shared pause after the rejoin"
MENUS=$(grep -ac "Presence: In the Menu" "$OUT/joiner.log")
shot "$B" dropped-rejoin-pause
key "$B" s; key "$B" s; key "$B" s; key "$B" Return
sleep 1
shot "$B" dropped-rejoin-left
for i in $(seq 1 15); do
  [ "$(grep -ac 'Presence: In the Menu' "$OUT/joiner.log")" -gt "$MENUS" ] && break
  sleep 1
done
[ "$(grep -ac 'Presence: In the Menu' "$OUT/joiner.log")" -gt "$MENUS" ] ||
  fail "the joiner never got back to the menu"
alive $PA host; alive $PB joiner
fresh_menu_state
nav_join "$B" "$CODE" joiner
sleep 2
grep -a "\[lobby\] joining room" "$OUT/joiner.log" | tail -1 | grep -q "as a rejoin" &&
  fail "a join after leaving on purpose was sent as a rejoin"
for i in $(seq 1 30); do
  sleep 1; alive $PA host; alive $PB joiner
  [ "$(grep -ac 'bootstrap adopted' "$OUT/joiner.log")" -ge 3 ] && break
done
[ "$(grep -ac 'bootstrap adopted' "$OUT/joiner.log")" -ge 3 ] ||
  fail "the ordinary join after leaving never connected"

kill_pair $PA $PB
wait_no_windows
assert_clean "$OUT/host.log" "$OUT/joiner.log"
echo "DROPPED-REJOIN-E2E-OK"
