#!/bin/bash
# A joiner seated in the waiting room loses its link to the host and gets
# back in by itself. Field, 2026-12-10: an Xbox dev kit hosting a waiting
# room had its network cable out for 10 s; the kit kept its room, and the
# PC joiner read "SOMETHING WENT WRONG / CONNECTION LOST" ~15 s later with
# no way back but typing the code again (a first join had no reconnect
# before the game starts; the mid-game rejoin did).
#
#   A. The joiner goes deaf 3 s after being seated (test hook) and reads
#      its link as failed 12 s later. The host frees the silent seat
#      meanwhile. The joiner must wait on the reconnect screen, join the
#      room again and be seated, and the host must then be able to start
#      the game with it.
#   B. A FULL room (3 seats, two joiners, held from starting by a hook), and the
#      joiner knocks a second after the loss (hook: it normally waits out
#      the host's silent-seat limit) while the host still counts its old seat, so
#      the host only notes the knock (room full). Once the host's
#      heartbeat frees the seat nothing would tell the joiner, so it
#      knocks again by itself and is seated.
#   C. Every reconnect attempt answers the host's offer over a path that
#      never connects. The time those attempts take counts toward the
#      60 s on screen: the joiner gives up about 60 s after the loss, not
#      minutes later.
#   D. One seat spare and auto-start on: the knock is given a second
#      seat beside the stale one, the room looks full, and it must not
#      start by itself, also when the stale link answers an old ping late.
#   E. The old seat never answered a ping. The reconnect's answer names
#      the old link, the host drops that seat before admitting the new
#      one, and a START right after takes only the live link.
#   F. The same loss in a FULL room: the knock is still answered, the old
#      seat is replaced, and the room starts with everyone.
#   G. Three joiners, and the relay still counts the lost joiner's old
#      socket: it answers the knock room-full, which must mean "knock
#      again", not "the room is gone".
# Prints LOBBY-JOINER-RECONNECT-E2E-OK on success.
set -u
if [ -z "${DISPLAY:-}" ]; then
  exec xvfb-run -a -s "-screen 0 1280x800x24" "$0" "$@"
fi
cd "$(dirname "$0")"
. ./lib.sh

relay_check

wait_log() {  # wait_log LOG PATTERN SECS
  local i
  for i in $(seq 1 "$3"); do
    grep -aq "$2" "$OUT/$1.log" && return 0
    sleep 1
  done
  return 1
}
count_log() { grep -ac "$2" "$OUT/$1.log"; }

# start_room SEATS JOINER_ENV...: a host, one joiner seated in its room.
start_room() {
  local seats=$1; shift
  export NEWTONIA_NET_TEST_SEATS=$seats
  ROOM_PIDS=(); ROOM_WINS=(); ROOM_CODE=
  ROOM_PIDS[0]=$(launch host)
  wait_for_menu host || room_fail "HOST NEVER REACHED THE MENU" host
  ROOM_WINS[0]=$(newtonia_windows | head -1)
  local before; before=$(newtonia_windows)
  ROOM_PIDS[1]=$(launch joiner1 "$@")
  sleep 4
  ROOM_WINS[1]=$(new_window_since "$before")
  [ -n "${ROOM_WINS[1]}" ] || room_fail "NO WINDOW FOR joiner1" joiner1
  nav_host "${ROOM_WINS[0]}"
  ROOM_CODE=$(host_room_code host)
  [ -n "$ROOM_CODE" ] || room_fail "NO ROOM CODE" host
  echo "room code: $ROOM_CODE"
  nav_join "${ROOM_WINS[1]}" "$ROOM_CODE" joiner1
  wait_log host "seat 2 filled" 40 || room_fail "JOINER NEVER SEATED" host
}
seated_again() {  # the host seated seat 2 a second time, within $1 s
  local i
  for i in $(seq 1 "$1"); do
    [ "$(count_log host "seat 2 filled")" -ge 2 ] && return 0
    sleep 1
  done
  return 1
}
next_case() {  # keep this case's logs, start the next from a clean menu
  room_kill_all
  local f
  for f in host joiner1; do mv "$OUT/$f.log" "$OUT/$f-$1.log"; done
  fresh_menu_state 2>/dev/null || true
}

echo "== A: the host frees the seat, then the joiner finds out"
start_room 4 NEWTONIA_NET_TEST_LOBBY_JOINER_STALL_MS=3000
wait_log joiner1 "TEST joiner link stalled" 20 ||
  room_fail "JOINER NEVER STALLED" joiner1
wait_log host "seat 2 stopped answering pre-start" 20 ||
  room_fail "HOST NEVER FREED THE SILENT SEAT" host
wait_log joiner1 "lost the host in the waiting room" 20 ||
  room_fail "JOINER DID NOT START A RECONNECT" joiner1
shot "${ROOM_WINS[1]}" joiner-reconnecting
wait_log joiner1 "rejoin retry: joining room $ROOM_CODE" 10 ||
  room_fail "JOINER DID NOT JOIN THE ROOM AGAIN" joiner1
seated_again 40 || room_fail "JOINER WAS NOT SEATED AGAIN" host
echo "joiner seated again"
room_alive
grep -aq "CONNECTION LOST\|rejoin gave up" "$OUT/joiner1.log" &&
  room_fail "JOINER GAVE UP" joiner1

# The room still works: the host starts and the joiner enters the game.
sleep 2
xdotool key --window "${ROOM_WINS[0]}" Return
wait_log host "waiting room: starting with 1 peer" 15 ||
  room_fail "HOST COULD NOT START WITH THE RECONNECTED JOINER" host
wait_log joiner1 "presence: .*level\|Presence.*[Ll]evel" 30 ||
  room_fail "JOINER NEVER ENTERED THE GAME" joiner1
room_alive
assert_clean "$OUT/host.log" "$OUT/joiner1.log"
next_case a

echo "== B: full room, the joiner knocks before the host frees its seat"
export NEWTONIA_NET_TEST_LOBBY_NO_AUTOSTART=1  # a full room that waits
# The host here is one from before a full room answered a knock (hook):
# it offers only a free seat and passes the answer's extra line through
# unread, which must not break the join.
export NEWTONIA_NET_TEST_LOBBY_OLD_HOST=1
start_room 3   # joiner1 is the bystander here, in seat 2
before=$(newtonia_windows)
ROOM_PIDS[2]=$(launch joiner2 NEWTONIA_NET_TEST_LOBBY_JOINER_STALL_MS=3000 \
                              NEWTONIA_NET_TEST_LOBBY_JOINER_ABANDON=1)
sleep 4
ROOM_WINS[2]=$(new_window_since "$before")
[ -n "${ROOM_WINS[2]}" ] || room_fail "NO WINDOW FOR joiner2" joiner2
nav_join "${ROOM_WINS[2]}" "$ROOM_CODE" joiner2
unset NEWTONIA_NET_TEST_LOBBY_NO_AUTOSTART NEWTONIA_NET_TEST_LOBBY_OLD_HOST
wait_log host "seat 3 filled" 40 || room_fail "SECOND JOINER NEVER SEATED" host
wait_log joiner2 "lost the host in the waiting room" 20 ||
  room_fail "JOINER DID NOT START A RECONNECT (B)" joiner2
wait_log host "waits (room full)" 15 ||
  room_fail "THE KNOCK DID NOT LAND WHILE THE SEAT WAS HELD (not a test)" host
[ "$(count_log host "seat 3 filled")" -eq 1 ] ||
  room_fail "SEATED AGAIN BEFORE THE OLD SEAT WAS FREED (not a test)" host
wait_log host "seat 3 stopped answering pre-start" 20 ||
  room_fail "HOST NEVER FREED THE HELD SEAT" host
wait_log joiner2 "rejoin retry in 100 ms (no offer from the host)" 20 ||
  room_fail "JOINER DID NOT KNOCK AGAIN" joiner2
for _ in $(seq 1 30); do
  [ "$(count_log host "seat 3 filled")" -ge 2 ] && break
  sleep 1
done
[ "$(count_log host "seat 3 filled")" -ge 2 ] ||
  room_fail "JOINER WAS NOT SEATED AGAIN (B)" host
echo "joiner seated again after the held seat opened"
grep -aq "answer names 1 earlier link" "$OUT/joiner2.log" ||
  room_fail "THE ANSWER CARRIED NO LINE FOR THE OLD HOST TO PASS (not a test)" joiner2
room_alive
grep -aq "rejoin gave up" "$OUT/joiner2.log" &&
  room_fail "JOINER GAVE UP (B)" joiner2
assert_clean "$OUT/host.log" "$OUT/joiner1.log" "$OUT/joiner2.log"
mv "$OUT/joiner2.log" "$OUT/joiner2-b.log"
next_case b

echo "== C: attempts that never connect still end at the 60 s limit"
start_room 4 NEWTONIA_NET_TEST_LOBBY_JOINER_STALL_MS=3000 \
             NEWTONIA_NET_TEST_SEAT_RECONNECT_DEAD_PATH=1
wait_log joiner1 "lost the host in the waiting room" 30 ||
  room_fail "JOINER DID NOT START A RECONNECT (C)" joiner1
wait_log joiner1 "rejoin gave up (budget expired)" 80 ||
  room_fail "JOINER STILL RECONNECTING 80 s AFTER THE LOSS" joiner1
stamp() { grep -a "$1" "$OUT/joiner1.log" | head -1 |
          sed -E 's/^[^0-9]*([0-9]+)\.[0-9]+ .*/\1/'; }
t0=$(stamp "lost the host in the waiting room")
t1=$(stamp "rejoin gave up (budget expired)")
tries=$(count_log joiner1 "answer sent to room")
echo "gave up after $((t1 - t0)) s, $tries answers sent in all"
[ $((t1 - t0)) -ge 55 ] && [ $((t1 - t0)) -le 66 ] ||
  room_fail "RECONNECT LASTED $((t1 - t0)) s, NOT THE 60 ON SCREEN" joiner1
# One answer joined the room; the rest are attempts made over the dead
# path. Fewer than two of those and the clock was never tested.
[ "$tries" -ge 3 ] ||
  room_fail "ONLY $((tries - 1)) ATTEMPT(S) ANSWERED AN OFFER (not a test)" joiner1
# Giving up leaves the room on the relay: the host is told about one
# departure per knock. A socket kept open under the failure screen holds
# one of the room's joiner places against a new player.
knocks=$(count_log host "gathering an offer for")
sleep 3
left=$(count_log host "relay: .* left the room")
[ "$left" -ge "$knocks" ] ||
  room_fail "RELAY STILL COUNTS THE JOINER THAT GAVE UP ($left of $knocks left)" host
echo "relay socket released ($left of $knocks knocks left the room)"
room_alive
next_case c

echo "== D: a second seat beside the stale one must not start the game"
# Three seats, auto-start on, and a joiner that does not tell the host its
# new seat replaces the old one (hook: what an older build does). It
# knocks while the host still holds its old seat 2, so it is given seat 3
# and the room LOOKS full. Half a second later the abandoned link answers
# a ping the host sent BEFORE that: a reply to an old ping must not count
# the stale seat as present.
start_room 3 NEWTONIA_NET_TEST_LOBBY_JOINER_STALL_MS=3000 \
             NEWTONIA_NET_TEST_LOBBY_JOINER_ABANDON=2 \
             NEWTONIA_NET_TEST_NO_SEAT_REPLACES=1
wait_log host "seat 3 filled" 30 ||
  room_fail "THE REPLACEMENT WAS NOT SEATED BESIDE THE OLD SEAT (not a test)" host
grep -aq "seat 2 stopped answering" "$OUT/host.log" &&
  room_fail "THE OLD SEAT WAS ALREADY FREED (not a test)" host
wait_log joiner1 "TEST late pong from the abandoned seat" 10 ||
  room_fail "NO LATE PONG WAS SENT (not a test)" joiner1
wait_log host "seat 2 stopped answering pre-start" 25 ||
  room_fail "HOST NEVER FREED THE STALE SEAT" host
sleep 3
grep -aq "waiting room: starting" "$OUT/host.log" &&
  room_fail "THE ROOM STARTED BY ITSELF WITH A STALE SEAT" host
grep -aq "is replaced by its player" "$OUT/host.log" &&
  room_fail "THE HOOK DID NOT HOLD THE REPLACEMENT LINE BACK (not a test)" host
room_alive
# One real joiner, one free seat: the host's START still works.
xdotool key --window "${ROOM_WINS[0]}" Return
wait_log host "waiting room: starting with 1 peer" 15 ||
  room_fail "HOST COULD NOT START AFTER THE STALE SEAT WENT" host
room_alive
next_case d

echo "== E: START right after the reconnect takes only the live link"
# The joiner loses the host before it has answered one ping, so the host's
# heartbeat never frees the old seat (a seat that never answered is taken
# for an older build, which sends no replies). The answer of its reconnect
# names the old link, and the host must drop that seat BEFORE it gives the
# new link one: there is then no moment with two seats for one player, so
# a START at any point hands over only the live link.
start_room 4 NEWTONIA_NET_TEST_LOBBY_JOINER_STALL_MS=1 \
             NEWTONIA_NET_TEST_LOBBY_JOINER_ABANDON=1
seated_again 30 || room_fail "JOINER WAS NOT SEATED AGAIN (E)" host
grep -aq "seat 2 is replaced.*it never answered a ping" "$OUT/host.log" ||
  room_fail "THE OLD SEAT WAS NOT REPLACED UNANSWERED (not a test)" host
grep -aq "seat 2 stopped answering\|seat 3 filled" "$OUT/host.log" &&
  room_fail "THE HOST HELD TWO SEATS FOR ONE PLAYER" host
# Order in the host's log: old seat dropped, then the new link's handshake.
order=$(grep -an "seat 2 is replaced\|handshaking for seat" "$OUT/host.log" |
        tail -2 | sed -E 's/.*(is replaced|handshaking).*/\1/' | tr '\n' ' ')
[ "$order" = "is replaced handshaking " ] ||
  room_fail "THE NEW LINK WAS ADMITTED BEFORE THE OLD SEAT WENT ($order)" host
xdotool key --window "${ROOM_WINS[0]}" Return
wait_log host "waiting room: starting with" 15 ||
  room_fail "HOST COULD NOT START" host
grep -aq "waiting room: starting with 1 peer" "$OUT/host.log" ||
  room_fail "THE STALE SEAT WAS HANDED TO THE GAME" host
wait_log joiner1 "presence: .*level\|Presence.*[Ll]evel" 30 ||
  room_fail "JOINER NEVER ENTERED THE GAME" joiner1
room_alive
assert_clean "$OUT/host.log" "$OUT/joiner1.log"
next_case e

echo "== F: a FULL room takes its last joiner back before its first reply"
# Three seats, auto-start on. The last joiner loses the host right after
# it is seated, before answering a ping: the room is full, it does not
# start (that seat never answered), and the heartbeat never frees the
# seat. The knock must still be answered, the old seat replaced, and the
# room then starts by itself with both joiners.
start_room 3   # joiner1 in seat 2
before=$(newtonia_windows)
ROOM_PIDS[2]=$(launch joiner2 NEWTONIA_NET_TEST_LOBBY_JOINER_STALL_MS=1 \
                              NEWTONIA_NET_TEST_LOBBY_JOINER_ABANDON=1)
sleep 4
ROOM_WINS[2]=$(new_window_since "$before")
[ -n "${ROOM_WINS[2]}" ] || room_fail "NO WINDOW FOR joiner2" joiner2
nav_join "${ROOM_WINS[2]}" "$ROOM_CODE" joiner2
wait_log host "seat 3 filled" 40 || room_fail "SECOND JOINER NEVER SEATED" host
wait_log joiner2 "lost the host in the waiting room" 20 ||
  room_fail "JOINER DID NOT START A RECONNECT (F)" joiner2
wait_log host "seat 3 is replaced.*it never answered a ping" 20 ||
  room_fail "THE FULL ROOM DID NOT TAKE ITS JOINER BACK" host
grep -aq "waiting room: starting" "$OUT/host.log" &&
  [ "$(count_log host "seat 3 filled")" -lt 2 ] &&
  room_fail "THE ROOM STARTED WITH THE DEAD SEAT" host
wait_log host "waiting room: starting with 2 peer" 20 ||
  room_fail "THE ROOM DID NOT START ONCE THE JOINER WAS BACK" host
[ "$(count_log host "seat 3 filled")" -ge 2 ] ||
  room_fail "THE ROOM STARTED WITHOUT SEATING THE JOINER AGAIN" host
wait_log joiner2 "presence: .*level\|Presence.*[Ll]evel" 30 ||
  room_fail "THE RETURNING JOINER NEVER ENTERED THE GAME" joiner2
room_alive
room_kill_all
for f in host joiner1 joiner2; do mv "$OUT/$f.log" "$OUT/$f-f.log"; done
fresh_menu_state 2>/dev/null || true

echo "== G: the relay still counts the old socket and says the room is full"
# Four seats, three joiners. The last one loses the host before its first
# reply and its old relay socket stays open another 6 s (hook), so the
# relay holds three joiner sockets and refuses the knock as room-full. The
# joiner must knock again, not read the room as gone, and the room starts
# with all three once it is back.
start_room 4   # joiner1 in seat 2
join_more() {  # join_more INDEX NAME ENV...
  local idx=$1 name=$2; shift 2
  local before; before=$(newtonia_windows)
  ROOM_PIDS[$idx]=$(launch "$name" "$@")
  sleep 4
  ROOM_WINS[$idx]=$(new_window_since "$before")
  [ -n "${ROOM_WINS[$idx]}" ] || room_fail "NO WINDOW FOR $name" "$name"
  nav_join "${ROOM_WINS[$idx]}" "$ROOM_CODE" "$name"
}
join_more 2 joiner2
wait_log host "seat 3 filled" 40 || room_fail "SECOND JOINER NEVER SEATED" host
join_more 3 joiner3 NEWTONIA_NET_TEST_LOBBY_JOINER_STALL_MS=1 \
                    NEWTONIA_NET_TEST_LOBBY_JOINER_ABANDON=1 \
                    NEWTONIA_NET_TEST_SEAT_RECONNECT_KEEP_SOCKET_MS=6000
wait_log host "seat 4 filled" 40 || room_fail "THIRD JOINER NEVER SEATED" host
wait_log joiner3 "rejoin retry in 3000 ms (room-full)" 20 ||
  room_fail "THE RELAY NEVER SAID ROOM-FULL (not a test)" joiner3
wait_log host "seat 4 is replaced" 30 ||
  room_fail "THE JOINER DID NOT GET BACK AFTER ROOM-FULL" host
wait_log host "waiting room: starting with 3 peer" 20 ||
  room_fail "THE ROOM DID NOT START ONCE THE JOINER WAS BACK (G)" host
grep -aq "ROOM IS GONE" "$OUT/joiner3.log" &&
  room_fail "THE JOINER READ THE ROOM AS GONE" joiner3
wait_log joiner3 "presence: .*level\|Presence.*[Ll]evel" 30 ||
  room_fail "THE RETURNING JOINER NEVER ENTERED THE GAME (G)" joiner3
room_alive
room_kill_all
echo "LOBBY-JOINER-RECONNECT-E2E-OK"
