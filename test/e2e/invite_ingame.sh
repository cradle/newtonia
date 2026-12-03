#!/bin/bash
# A platform invite accepted DURING a game (invites.h; a console's shell
# invite, or Steam's Join while playing): the game must not leave on its
# own. Offline it pauses and offers JOIN INVITE on the pause menu; RESUME
# keeps playing with the row still there; picking it saves, goes to the
# menu and joins through the invite-accept lobby. The invite is injected by
# the NEWTONIA_TEST_INVITE_MS hook (glgame.cpp take_accepted_invite), so no
# relay is needed: the join itself just fails to reach one. A second run
# leaves with the menu key instead, and the menu must still join it. Prints
# INVITE-INGAME-OK on success.
set -u
if [ -z "${DISPLAY:-}" ]; then
  exec xvfb-run -a -s "-screen 0 1280x800x24" "$0" "$@"
fi
. "$(dirname "$0")/lib.sh"
LOG="$OUT/invite_ingame.log"

wait_log() {
  local i
  for i in $(seq 1 $(( $2 * 4 ))); do
    grep -aq "$1" "$LOG" && return 0
    sleep 0.25
  done
  echo "TIMEOUT waiting for: $1"; tail -20 "$LOG"; exit 1
}

P=$(launch invite_ingame NEWTONIA_TEST_INVITE_MS=3000 \
    NEWTONIA_TEST_INVITE_CODE=HJKMN)
trap 'kill "$P" 2>/dev/null || true' EXIT
sleep 3
W=$(newtonia_windows | tail -1)
[ -n "$W" ] || { echo "NO WINDOW"; exit 1; }

echo "== new game"
key $W Return; sleep 1; key $W Return; sleep 1
alive $P game
wait_log "invite: accepted during a game" 15
sleep 1
shot $W paused_with_invite
grep -aq "\[lobby\] invite accepted" "$LOG" &&
  { echo "FAIL: left the game on its own"; exit 1; }

echo "== RESUME: the game goes on, the invite waits"
key $W Return; sleep 2
alive $P game
grep -aq "\[lobby\] invite accepted" "$LOG" &&
  { echo "FAIL: resume joined the invite"; exit 1; }

echo "== pause again, pick JOIN INVITE (row 2)"
key $W p; sleep 1
key $W s; key $W Return
wait_log "invite: joining from the pause menu" 5
wait_log "\[lobby\] invite accepted - joining room HJKMN" 10
alive $P game
kill "$P" 2>/dev/null; sleep 1

echo "== again, but leave with the menu key: the held invite is handed on"
LOG="$OUT/invite_ingame_exit.log"
P=$(launch invite_ingame_exit NEWTONIA_TEST_INVITE_MS=3000 \
    NEWTONIA_TEST_INVITE_CODE=HJKMN)
sleep 3
W=$(newtonia_windows | tail -1)
[ -n "$W" ] || { echo "NO WINDOW"; exit 1; }
key $W Return; sleep 1; key $W Return; sleep 1
wait_log "invite: accepted during a game" 15
sleep 1
key $W Escape
wait_log "invite: handed on" 5
wait_log "\[lobby\] invite accepted - joining room HJKMN" 10
alive $P game
echo INVITE-INGAME-OK
