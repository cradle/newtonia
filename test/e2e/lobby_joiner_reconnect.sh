#!/bin/bash
# A joiner seated in the waiting room loses its link to the host and gets
# back in by itself. Field, 2026-12-10: an Xbox dev kit hosting a waiting
# room had its network cable out for 10 s; the kit kept its room, and the
# PC joiner read "SOMETHING WENT WRONG / CONNECTION LOST" ~15 s later with
# no way back but typing the code again (a first join had no reconnect
# before the game starts; the mid-game rejoin did).
#
# The joiner goes deaf 3 s after being seated (test hook) and reads its
# link as failed 12 s later. The host frees the silent seat meanwhile. The
# joiner must wait on the reconnect screen, join the room again and be
# seated, and the host must then be able to start the game with it.
# Prints LOBBY-JOINER-RECONNECT-E2E-OK on success.
set -u
if [ -z "${DISPLAY:-}" ]; then
  exec xvfb-run -a -s "-screen 0 1280x800x24" "$0" "$@"
fi
cd "$(dirname "$0")"
. ./lib.sh

relay_check
export NEWTONIA_NET_TEST_SEATS=4

wait_log() {  # wait_log LOG PATTERN SECS
  local i
  for i in $(seq 1 "$3"); do
    grep -aq "$2" "$OUT/$1.log" && return 0
    sleep 1
  done
  return 1
}
count_log() { grep -ac "$2" "$OUT/$1.log"; }

ROOM_PIDS=(); ROOM_WINS=(); ROOM_CODE=
ROOM_PIDS[0]=$(launch host)
wait_for_menu host || room_fail "HOST NEVER REACHED THE MENU" host
ROOM_WINS[0]=$(newtonia_windows | head -1)
before=$(newtonia_windows)
ROOM_PIDS[1]=$(launch joiner1 NEWTONIA_NET_TEST_LOBBY_JOINER_STALL_MS=3000)
sleep 4
ROOM_WINS[1]=$(new_window_since "$before")
[ -n "${ROOM_WINS[1]}" ] || room_fail "NO WINDOW FOR joiner1" joiner1

nav_host "${ROOM_WINS[0]}"
ROOM_CODE=$(host_room_code host)
[ -n "$ROOM_CODE" ] || room_fail "NO ROOM CODE" host
echo "room code: $ROOM_CODE"
nav_join "${ROOM_WINS[1]}" "$ROOM_CODE" joiner1
wait_log host "seat 2 filled" 40 || room_fail "JOINER NEVER SEATED" host

wait_log joiner1 "TEST joiner link stalled" 20 ||
  room_fail "JOINER NEVER STALLED" joiner1
wait_log host "seat 2 stopped answering pre-start" 20 ||
  room_fail "HOST NEVER FREED THE SILENT SEAT" host
wait_log joiner1 "lost the host in the waiting room" 20 ||
  room_fail "JOINER DID NOT START A RECONNECT" joiner1
shot "${ROOM_WINS[1]}" joiner-reconnecting
wait_log joiner1 "rejoin retry: joining room $ROOM_CODE" 10 ||
  room_fail "JOINER DID NOT JOIN THE ROOM AGAIN" joiner1
for _ in $(seq 1 40); do
  [ "$(count_log host "seat 2 filled")" -ge 2 ] && break
  sleep 1
done
[ "$(count_log host "seat 2 filled")" -ge 2 ] ||
  room_fail "JOINER WAS NOT SEATED AGAIN" host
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
room_kill_all
assert_clean "$OUT/host.log" "$OUT/joiner1.log"
echo "LOBBY-JOINER-RECONNECT-E2E-OK"
