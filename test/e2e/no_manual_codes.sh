#!/bin/bash
# No-manual-codes e2e: a build whose players cannot carry the manual offer
# and answer codes to each other (NEWTONIA_NO_MANUAL_CODES; here its run-time
# twin NEWTONIA_NET_TEST_NO_MANUAL_CODES=1) must not show the copy and paste
# screens when the room server cannot be reached. The relay is pointed at a
# dead port. Four instances on one display and one LAN port:
#   host     (no codes)  HOST lands on the failure screen ("host failed" in
#                        the log, never "manual fallback"); TRY AGAIN brings
#                        the chooser back (a second HOST fails the same
#                        way); Esc reaches the menu.
#   joiner   (no codes)  on the JOIN screen while the host's failure screen
#                        is up: finds no LAN host (the door opened at the
#                        HOST commit is shut again), and never acts on a
#                        manual invite on the clipboard.
#   control  (codes)     hosts into the ordinary manual fallback: its beacon
#                        is what the joiner DOES find (so the joiner's
#                        browse was live all along), and its invite is what
#                        sits on the shared clipboard.
#   joiner2  (codes)     on the JOIN screen beside the first joiner: it
#                        reads that invite (held for the LAN row), so the
#                        clipboard really delivered what the first joiner
#                        ignored.
# Prints NO-MANUAL-CODES-OK on success.
set -u
if [ -z "${DISPLAY:-}" ]; then
  exec xvfb-run -a -s "-screen 0 1280x800x24" "$0" "$@"
fi
export NEWTONIA_SIGNAL_URL="ws://127.0.0.1:9/ws"  # dead port: no relay
export NEWTONIA_LAN_PORT="${NEWTONIA_LAN_PORT:-42623}"
. "$(dirname "$0")/lib.sh"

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

wait_log() {  # wait_log NAME PATTERN SECONDS
  local i
  for i in $(seq 1 $(($3 * 2))); do
    grep -aq "$2" "$OUT/$1.log" && return 0
    sleep 0.5
  done
  return 1
}

host_fails() { grep -ac "\[lobby\] host failed:" "$OUT/host.log"; }
wait_host_fails() {  # wait_host_fails N: up to 30 s for the Nth failure line
  local i
  for i in $(seq 1 60); do
    [ "$(host_fails)" -ge "$1" ] && return 0
    sleep 0.5
  done
  return 1
}
menus() { grep -ac "Presence: In the Menu" "$OUT/host.log"; }

# to_join WINDOW: attract -> menu -> ONLINE -> JOIN (the code entry screen,
# with the LAN browse running and the clipboard watched).
to_join() {
  key "$1" Return; sleep 1; key "$1" s; key "$1" Return; sleep 1
  key "$1" s; key "$1" Return
}

# --- the host: HOST with a dead relay lands on the failure screen ---------
start host NEWTONIA_NET_TEST_NO_MANUAL_CODES=1
PA=$PID; A=$WIN
nav_host $A
wait_host_fails 1 ||
  { tail -20 "$OUT/host.log"; fail "HOST with a dead relay never reached the failure screen"; }
alive $PA host
# The LAN door did open at the HOST commit, so there was a door to shut.
grep -aq "lan announce up" "$OUT/host.log" ||
  fail "the host never opened its LAN door (the closed-door check below would prove nothing)"
sleep 1
shot $A no-manual-codes-failed

# --- the joiner: no LAN host to find while that failure screen is up ------
start joiner NEWTONIA_NET_TEST_NO_MANUAL_CODES=1
PB=$PID; B=$WIN
to_join $B
echo "== watching for a (forbidden) discovery of the failed host for 8s"
for i in $(seq 1 8); do
  sleep 1
  grep -aq "lan host found" "$OUT/joiner.log" &&
    fail "the failed host's LAN door is still open (a joiner found it)"
done
alive $PA host; alive $PB joiner

# --- the control host: an ordinary build falls back to the manual codes ---
start control
PC=$PID; C=$WIN
nav_host $C
wait_log control "copied invite code to clipboard" 30 ||
  { tail -20 "$OUT/control.log"; fail "the control host never copied its manual invite"; }
# Its beacon is the first LAN host the joiner sees: the browse was live.
wait_log joiner "lan host found" 15 ||
  fail "the joiner never found the control host (its browse was not running, so the empty 8 s proved nothing)"

# --- the second joiner: the clipboard really carries that invite ----------
start joiner2
PD=$PID; D=$WIN
to_join $D
wait_log joiner2 "invite blob on clipboard held" 20 ||
  { tail -20 "$OUT/joiner2.log"; fail "an ordinary joiner did not read the manual invite (clipboard never delivered?)"; }
sleep 2  # two more clipboard polls on the first joiner (one every 800 ms)
if grep -aq -e "invite blob on clipboard held" \
            -e "manual invite found at code entry" "$OUT/joiner.log"; then
  fail "a joiner without the manual codes acted on a manual invite"
fi
alive $PB joiner; alive $PC control; alive $PD joiner2
shot $B no-manual-codes-joiner
kill $PB $PC $PD 2>/dev/null; wait $PB $PC $PD 2>/dev/null
PIDS="$PA"

# --- the host again: TRY AGAIN -> the chooser (HOST highlighted) -> HOST ---
key $A Return; sleep 1; key $A Return
wait_host_fails 2 ||
  { tail -20 "$OUT/host.log"; fail "TRY AGAIN did not bring back a chooser that can HOST again"; }
alive $PA host

if grep -aq "manual fallback" "$OUT/host.log"; then
  fail "the host fell back to the manual codes"
fi

# Esc backs out of the failure screen to the menu.
MENUS=$(menus)
key $A Escape
for i in $(seq 1 20); do
  [ "$(menus)" -gt "$MENUS" ] && break
  sleep 0.5
done
[ "$(menus)" -gt "$MENUS" ] || fail "Esc on the failure screen did not reach the menu"
alive $PA host
shot $A no-manual-codes-menu
kill $PA 2>/dev/null; wait $PA 2>/dev/null
echo "NO-MANUAL-CODES-OK"
