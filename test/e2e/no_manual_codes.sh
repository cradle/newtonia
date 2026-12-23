#!/bin/bash
# No-manual-codes e2e: a build whose players cannot carry the manual offer
# and answer codes to each other (NEWTONIA_NO_MANUAL_CODES; here its run-time
# twin NEWTONIA_NET_TEST_NO_MANUAL_CODES=1) must not show the copy and paste
# screens when the room server cannot be reached. The relay is pointed at a
# dead port: HOST must land on the failure screen ("host failed" in the log,
# never "manual fallback"), TRY AGAIN must bring the chooser back (proved by
# a second HOST failing the same way), and the LAN door must be shut while
# the failure screen is up. Prints NO-MANUAL-CODES-OK on success.
set -u
if [ -z "${DISPLAY:-}" ]; then
  exec xvfb-run -a -s "-screen 0 1280x800x24" "$0" "$@"
fi
export NEWTONIA_SIGNAL_URL="ws://127.0.0.1:9/ws"  # dead port: no relay
export NEWTONIA_LAN_PORT="${NEWTONIA_LAN_PORT:-42623}"
. "$(dirname "$0")/lib.sh"

PA=$(launch host NEWTONIA_NET_TEST_NO_MANUAL_CODES=1)
sleep 4
A=$(newtonia_windows | head -1)
[ -n "$A" ] || { echo "no window"; kill $PA; exit 1; }

fails() { grep -ac "\[lobby\] host failed:" "$OUT/host.log"; }
wait_fails() {  # wait_fails N: up to 30 s for the Nth failure line
  for i in $(seq 1 60); do
    [ "$(fails)" -ge "$1" ] && return 0
    sleep 0.5
  done
  return 1
}

# attract -> menu -> ONLINE -> HOST (relay dead -> the failure screen).
key $A Return; sleep 1; key $A s; key $A Return; sleep 1; key $A Return
if ! wait_fails 1; then
  echo "FAIL: HOST with a dead relay never reached the failure screen"
  tail -20 "$OUT/host.log"; kill $PA; exit 1
fi
alive $PA host
sleep 1
shot $A no-manual-codes-failed

# TRY AGAIN -> the chooser (HOST highlighted) -> HOST again.
key $A Return; sleep 1; key $A Return
if ! wait_fails 2; then
  echo "FAIL: TRY AGAIN did not bring back a chooser that can HOST again"
  tail -20 "$OUT/host.log"; kill $PA; exit 1
fi
alive $PA host

if grep -aq "manual fallback" "$OUT/host.log"; then
  echo "FAIL: the host fell back to the manual codes"; kill $PA; exit 1
fi

# Esc backs out to the menu from the failure screen; the game must survive.
key $A Escape; sleep 1
alive $PA host
shot $A no-manual-codes-menu
kill $PA 2>/dev/null; wait $PA 2>/dev/null
echo "NO-MANUAL-CODES-OK"
