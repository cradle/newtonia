#!/bin/bash
# Platform profiles for the other players in a room (net_policy.h
# net_peer_profile_available / net_peer_show_profile): the waiting room, the
# players list in the game, and the players list from the game over screen.
#
# A platform backend decides who has a profile. The default backend has
# none, so NEWTONIA_NET_TEST_PEER_PROFILE=xbox stands in for one that knows
# only the players the room server verified on its own platform and gave
# it an account for. Desktop builds claim that platform
# (NEWTONIA_NET_TEST_PLATFORM=6) against a FAKE_VERIFY relay, as in
# policy_members.sh, so this drives its own relay.
#   HOST, BOB and CAROL are verified; STEVE is a plain desktop player.
#   Waiting room (HOST, BOB, STEVE): the host's row for BOB opens on
#     PROFILE and a confirm shows it; STEVE's row has no profile. BOB's
#     waiting screen offers the host's profile; STEVE's offers nothing.
#   CAROL takes the last seat and the game starts.
#   In the game: the host's players list shows BOB's profile. BOB's pause
#     menu has a players list too, with the host's profile and CAROL's
#     (which BOB can only know through the seat identities the host relays).
#     STEVE is offered nobody's.
#   Game over: the screen has a PLAYERS row, and the list opens from it on
#     the host and on a joiner.
# Prints PEER-PROFILE-E2E-OK. See TESTING.md.
set -u
if [ -z "${DISPLAY:-}" ]; then
  exec xvfb-run -a -s "-screen 0 1280x800x24" "$0" "$@"
fi
cd "$(dirname "$0")"

PORT="${PROFILE_RELAY_PORT:-8796}"
export NEWTONIA_SIGNAL_URL="ws://127.0.0.1:$PORT/ws"
. ./lib.sh

# A private wrangler state dir, as nseat_anon.sh does.
WSTATE=$(mktemp -d /tmp/peer_profile_wrangler.XXXXXX) || {
  echo "FATAL: could not create private relay state"; exit 1;
}
( cd ../../signal &&
  exec npx wrangler@4 dev --local --port "$PORT" --persist-to "$WSTATE" \
       --var FAKE_VERIFY:1 ) \
  > /tmp/peer_profile_wrangler.log 2>&1 &
WPID=$!
trap 'kill_tree "$WPID" 2>/dev/null; rm -rf "$WSTATE"' EXIT
echo "== starting FAKE_VERIFY relay on :$PORT (pid $WPID)"
for _ in $(seq 1 90); do
  curl -s -o /dev/null "http://127.0.0.1:$PORT/" && break
  kill -0 $WPID 2>/dev/null || { echo "relay died:"; cat /tmp/peer_profile_wrangler.log; exit 1; }
  sleep 1
done

relay_check
export NEWTONIA_NET_TEST_SEATS=4   # open until the fourth player is seated
export NEWTONIA_NET_TEST_PEER_PROFILE=xbox
# The same stand-in names the players it knows an account for, as a console
# backend names its own players from its service ("TAG " + the account's
# last four characters).
export NEWTONIA_NET_TEST_PLATFORM_NAMES=1

VERIFIED="NEWTONIA_NET_TEST_PLATFORM=6"

# count_log FILE PATTERN: matching lines so far
count_log() { grep -ac "$2" "$OUT/$1.log"; }

# wait_count FILE PATTERN N SECS: poll until at least N lines match
wait_count() {
  local i
  for i in $(seq 1 "$4"); do
    [ "$(count_log "$1" "$2")" -ge "$3" ] && return 0
    sleep 1
  done
  return 1
}

# wait_log FILE PATTERN SECS: poll FILE for PATTERN
wait_log() { wait_count "$1" "$2" 1 "$3"; }

ROOM_PIDS=(); ROOM_WINS=(); ROOM_CODE=
# The kill hook ends the game for everyone, well after the in-game steps.
ROOM_PIDS[0]=$(launch host $VERIFIED NEWTONIA_NET_NAME=HOST \
               NEWTONIA_NET_TEST_CRED=XUID-HOST \
               NEWTONIA_NET_TEST_KILL_MS=45000 NEWTONIA_NET_TEST_KILL_WHO=all)
sleep 3
ROOM_WINS[0]=$(newtonia_windows | head -1)
[ -n "${ROOM_WINS[0]}" ] || room_fail "NO HOST WINDOW" host
HW=${ROOM_WINS[0]}
nav_host "$HW"
ROOM_CODE=$(host_room_code host)
[ -n "$ROOM_CODE" ] || room_fail "NO ROOM CODE" host
echo "room code: $ROOM_CODE"

# join_as SLOT NAME [VAR=VAL ...]: launch a pilot and join the room
join_as() {
  local slot=$1 name=$2 before w
  shift 2
  before=$(newtonia_windows)
  ROOM_PIDS[$slot]=$(launch "$name" NEWTONIA_NET_NAME="$name" "$@")
  sleep 4
  w=$(new_window_since "$before")
  [ -n "$w" ] || room_fail "NO WINDOW FOR $name" "$name"
  ROOM_WINS[$slot]=$w
  nav_join "$w" "$ROOM_CODE" "$name"
}

echo "== BOB (verified) and STEVE (not) are seated"
join_as 1 BOB $VERIFIED NEWTONIA_NET_TEST_CRED=XUID-BOB
wait_log host "seat 2 filled" 40 || room_fail "BOB WAS NOT SEATED" host
join_as 2 STEVE
wait_log host "seat 3 filled" 40 || room_fail "STEVE WAS NOT SEATED" host
BW=${ROOM_WINS[1]}; SW=${ROOM_WINS[2]}

echo "== waiting room: the host is offered BOB's profile, not STEVE's"
wait_log host "\[lobby\] profile offered for seats: 2$" 20 ||
  room_fail "THE HOST WAS NEVER OFFERED BOB'S PROFILE" host
grep -aq "\[lobby\] profile offered for seats:.* 3" "$OUT/host.log" &&
  room_fail "THE HOST WAS OFFERED STEVE'S PROFILE" host
wait_log host "\[lobby\] platform names shown for seats: 2=TAG " 20 ||
  room_fail "THE HOST'S WAITING ROOM DOES NOT NAME BOB" host
grep -aq "\[lobby\] platform names shown for seats:.* 3=" "$OUT/host.log" &&
  room_fail "THE HOST'S WAITING ROOM NAMES STEVE FROM THE PLATFORM" host
shot "$HW" peerprofile-lobby-host
# Up from START GAME: STEVE's row, then BOB's, which opens on PROFILE.
key "$HW" w; key "$HW" w
shot "$HW" peerprofile-lobby-host-row
key "$HW" Return
wait_log host "waiting room: showing seat 2's profile" 10 ||
  room_fail "THE HOST'S CONFIRM DID NOT SHOW BOB'S PROFILE" host
wait_log host "platform profile shown (platform 6, account given)" 10 ||
  room_fail "THE BACKEND WAS NOT GIVEN BOB'S ACCOUNT" host
grep -aq "waiting room: kicking\|waiting room: banning\|seat 2 .*pre-start" "$OUT/host.log" &&
  room_fail "THE PROFILE CONFIRM REMOVED BOB" host
# Right of PROFILE is KICK, which still arms as before; moving off the row
# disarms it (the keyboard's Esc leaves the room, so it is not used here).
key "$HW" d; key "$HW" Return
shot "$HW" peerprofile-lobby-host-kick-armed
[ "$(count_log host "waiting room: showing seat 2's profile")" = 1 ] ||
  room_fail "A CONFIRM ON KICK SHOWED THE PROFILE AGAIN" host
key "$HW" s; key "$HW" s   # back down to START GAME

echo "== waiting room: BOB is offered the host's profile, STEVE nobody's"
wait_log BOB "\[lobby\] profile offered for seats: 1$" 20 ||
  room_fail "BOB WAS NEVER OFFERED THE HOST'S PROFILE" BOB
wait_log BOB "\[lobby\] platform names shown for seats: 1=TAG " 20 ||
  room_fail "BOB'S WAITING ROOM DOES NOT NAME THE HOST" BOB
shot "$BW" peerprofile-lobby-joiner
key "$BW" Return
wait_log BOB "showing the host's profile" 10 ||
  room_fail "BOB'S CONFIRM DID NOT SHOW THE HOST'S PROFILE" BOB
wait_log BOB "platform profile shown (platform 6, account given)" 10 ||
  room_fail "BOB'S BACKEND WAS NOT GIVEN THE HOST'S ACCOUNT" BOB
# The exit band under it is the second row of that screen: the cursor walks
# down onto it and back (a drawn row the cursor cannot reach looks broken).
key "$BW" s
wait_log BOB "\[lobby\] joiner's cursor on BACK TO MENU" 10 ||
  room_fail "BOB'S CURSOR DID NOT REACH BACK TO MENU" BOB
shot "$BW" peerprofile-lobby-joiner-back
key "$BW" w
wait_log BOB "\[lobby\] joiner's cursor on VIEW PROFILE" 10 ||
  room_fail "BOB'S CURSOR DID NOT RETURN TO VIEW PROFILE" BOB
key "$BW" Return
wait_count BOB "showing the host's profile" 2 10 ||
  room_fail "BOB'S SECOND CONFIRM DID NOT SHOW THE HOST'S PROFILE" BOB
shot "$SW" peerprofile-lobby-plain
key "$SW" Return
sleep 1
grep -aq "profile offered for seats: [1-4]\|showing the host's profile\|platform profile shown\|platform names shown for seats: [1-4]" "$OUT/STEVE.log" &&
  room_fail "STEVE WAS OFFERED A PROFILE" STEVE
room_alive

echo "== CAROL (verified) takes the last seat and the game starts"
join_as 3 CAROL $VERIFIED NEWTONIA_NET_TEST_CRED=XUID-CAROL
CW=${ROOM_WINS[3]}
wait_log host "seat 4 filled" 40 || room_fail "CAROL WAS NOT SEATED" host
wait_log host "starting with 3 peer" 40 || room_fail "THE HOST DID NOT START" host
for n in BOB STEVE CAROL; do
  wait_log $n "bootstrap adopted" 30 || room_fail "$n NEVER ENTERED" $n
done

echo "== in the game: whose rows carry the platform's name"
wait_log host "net: platform names shown for seats: 2=TAG [^=]* 4=TAG " 20 ||
  room_fail "THE HOST'S GAME DOES NOT NAME BOB AND CAROL" host
wait_log BOB "net: platform names shown for seats: 1=TAG [^=]* 4=TAG " 20 ||
  room_fail "BOB'S GAME DOES NOT NAME THE HOST AND CAROL" BOB
wait_log CAROL "net: platform names shown for seats: 1=TAG [^=]* 2=TAG " 20 ||
  room_fail "CAROL'S GAME DOES NOT NAME THE HOST AND BOB" CAROL
grep -aq "platform names shown for seats: [1-4]" "$OUT/STEVE.log" &&
  room_fail "STEVE'S GAME NAMES A PLAYER FROM THE PLATFORM" STEVE
grep -aq "platform names shown for seats:.* 3=" "$OUT/host.log" "$OUT/BOB.log" "$OUT/CAROL.log" &&
  room_fail "STEVE WAS NAMED FROM THE PLATFORM"

echo "== in the game: who is offered whose profile"
wait_log host "net: profile offered for seats: 2 4$" 20 ||
  room_fail "THE HOST'S GAME DOES NOT OFFER BOB AND CAROL" host
wait_log BOB "net: profile offered for seats: 1 4$" 20 ||
  room_fail "BOB'S GAME DOES NOT OFFER THE HOST AND CAROL" BOB
wait_log CAROL "net: profile offered for seats: 1 2$" 20 ||
  room_fail "CAROL'S GAME DOES NOT OFFER THE HOST AND BOB" CAROL
grep -aq "net: profile offered for seats: [1-4]" "$OUT/STEVE.log" &&
  room_fail "STEVE'S GAME OFFERS A PROFILE" STEVE

echo "== the host's players list shows BOB's profile"
key "$HW" p; sleep 0.6
key "$HW" s                 # RESUME -> PLAYERS
key "$HW" Return; sleep 0.5 # the list, on the host's own row
key "$HW" s                 # BOB, seat 2
shot "$HW" peerprofile-game-host
key "$HW" Return
wait_log host "net: showing seat 2's profile" 10 ||
  room_fail "THE HOST'S LIST DID NOT SHOW BOB'S PROFILE" host
grep -aq "kicking player\|banning player" "$OUT/host.log" &&
  room_fail "THE PROFILE CONFIRM REMOVED A PLAYER" host
key "$HW" Escape; key "$HW" Escape   # the list, then the pause menu

echo "== BOB's players list shows the host's profile and CAROL's"
key "$BW" p; sleep 0.6
key "$BW" s
key "$BW" Return; sleep 0.5 # the list, on the host's row
shot "$BW" peerprofile-game-joiner
key "$BW" Return
wait_log BOB "net: showing seat 1's profile" 10 ||
  room_fail "BOB'S LIST DID NOT SHOW THE HOST'S PROFILE" BOB
key "$BW" s; key "$BW" s; key "$BW" s   # BOB, STEVE, CAROL
key "$BW" Return
wait_log BOB "net: showing seat 4's profile" 10 ||
  room_fail "BOB'S LIST DID NOT SHOW CAROL'S PROFILE" BOB
[ "$(count_log BOB "platform profile shown (platform 6, account given)")" -ge 3 ] ||
  room_fail "BOB'S BACKEND WAS NOT GIVEN AN ACCOUNT EACH TIME" BOB
key "$BW" Escape; key "$BW" Escape
room_alive

echo "== everyone plays until the kill hook fires"
wait_log host "TEST forcing everyone out of lives" 60 ||
  room_fail "KILL HOOK NEVER FIRED" host
for n in BOB STEVE CAROL; do
  wait_log $n "game over (all players out)" 60 ||
    room_fail "$n NEVER SAW GAME OVER" $n
done
sleep 4   # past the game over screen's input grace

echo "== game over: the players list opens from the screen"
shot "$HW" peerprofile-gameover-host
key "$HW" w                 # EXIT TO MENU -> PLAYERS
key "$HW" Return; sleep 0.5
wait_log host "players list opened from the game over screen" 10 ||
  room_fail "THE HOST'S GAME OVER SCREEN DID NOT OPEN THE LIST" host
key "$HW" s
shot "$HW" peerprofile-gameover-host-list
key "$HW" Return
wait_count host "net: showing seat 2's profile" 2 10 ||
  room_fail "THE HOST'S GAME OVER LIST DID NOT SHOW BOB'S PROFILE" host
key "$CW" w
key "$CW" Return; sleep 0.5
wait_log CAROL "players list opened from the game over screen" 10 ||
  room_fail "CAROL'S GAME OVER SCREEN DID NOT OPEN THE LIST" CAROL
shot "$CW" peerprofile-gameover-joiner-list
key "$CW" Return
wait_log CAROL "net: showing seat 1's profile" 10 ||
  room_fail "CAROL'S GAME OVER LIST DID NOT SHOW THE HOST'S PROFILE" CAROL
grep -aq "players list opened\|net: showing seat" "$OUT/STEVE.log" &&
  room_fail "STEVE OPENED A PROFILE" STEVE

echo "== the list closes back to the game over screen, which still exits"
key "$HW" Escape; sleep 0.5
shot "$HW" peerprofile-gameover-host-back
room_alive
assert_clean "$OUT"/*.log
room_kill_all
echo "PEER-PROFILE-E2E-OK"
