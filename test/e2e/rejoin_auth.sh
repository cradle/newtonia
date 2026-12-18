#!/bin/bash
# W-02 rejoin authentication + live-DataChannel PeerJoin guard regression:
#
#   1. Token-aware room (updated host + updated joiner): once the game starts
#      and the host reports {t:"seats", free:0, jids:"1"}, rogue ?rejoin=1
#      and forged-token ?rejoin=1&rt=... knocks are refused "room-full" at
#      the relay without disturbing the game, while the seated client's real
#      auto-rejoin after transport loss succeeds with its seat-bound token.
#   2. Mixed room (updated host + NEWTONIA_NET_TEST_NO_REJOIN_TOKEN=1 legacy
#      joiner): the relay degrades to admitting bare ?rejoin=1, and the
#      host's live-RX guard ignores the resulting PeerJoin both while running
#      (125 Hz INPUT) and while paused (1 Hz PING/PONG); once the paused peer
#      genuinely dies and >1400 ms pass, a rejoin knock fast-detects loss
#      immediately instead of waiting on a watchdog.
#
# Prints REJOIN-AUTH-E2E-OK. See TESTING.md and NETPLAY.md (2026-12-18).
set -u
if [ -z "${DISPLAY:-}" ]; then
  exec xvfb-run -a -s "-screen 0 1280x800x24" "$0" "$@"
fi
. "$(dirname "$0")/lib.sh"
relay_check

probe_rejoin() {
  local qs="$1"
  NEWTONIA_SIGNAL_URL="$NEWTONIA_SIGNAL_URL" PROBE_QS="$qs" node -e '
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

wait_new_window() {
  local before="$1" w="" i
  for i in $(seq 1 30); do
    w=$(new_window_since "$before")
    [ -n "$w" ] && { echo "$w"; return 0; }
    sleep 0.5
  done
  return 1
}

echo "== Part 1: token-aware room blocks rogue ?rejoin=1 and admits real auto-rejoin"
fresh_menu_state
BEFORE=$(newtonia_windows)
PA=$(launch host)
A=$(wait_new_window "$BEFORE") || { echo "NO HOST1 WINDOW"; kill_pair $PA; exit 1; }
BEFORE=$(newtonia_windows)
PB=$(launch joiner)
B=$(wait_new_window "$BEFORE") || { echo "NO JOINER1 WINDOW"; kill_pair $PA $PB; exit 1; }
[ "$A" != "$B" ] || { echo "expected 2 windows, got '$A' '$B'"; kill_pair $PA $PB; exit 1; }

wait_for_menu host || { kill_pair $PA $PB; exit 1; }
wait_for_menu joiner || { kill_pair $PA $PB; exit 1; }

nav_host "$A"
CODE=$(host_room_code host)
[ -n "$CODE" ] || { echo "NO ROOM CODE"; tail -20 "$OUT/host.log"; kill_pair $PA $PB; exit 1; }
echo "part 1 room code: $CODE"
nav_join "$B" "$CODE" joiner

for i in $(seq 1 25); do
  grep -aq "bootstrap adopted" "$OUT/joiner.log" &&
    grep -aq "net: seats free 0 reported" "$OUT/host.log" && break
  sleep 1
done
alive $PA host; alive $PB joiner
grep -aq "bootstrap adopted" "$OUT/joiner.log" || { echo "NO PART1 BOOTSTRAP"; kill_pair $PA $PB; exit 1; }
grep -aq "net: seats free 0 reported" "$OUT/host.log" || { echo "NO PART1 SEATS REPORT"; kill_pair $PA $PB; exit 1; }

R1=$(probe_rejoin "?role=join&code=$CODE&rejoin=1")
[ "$R1" = "ERR:room-full" ] || { echo "BARE REJOIN NOT REFUSED: $R1"; kill_pair $PA $PB; exit 1; }
R2=$(probe_rejoin "?role=join&code=$CODE&rejoin=1&rt=00000000-0000-0000-0000-000000000000")
[ "$R2" = "ERR:room-full" ] || { echo "FORGED TOKEN NOT REFUSED: $R2"; kill_pair $PA $PB; exit 1; }
sleep 1
alive $PA host; alive $PB joiner
grep -aq "player 2 lost" "$OUT/host.log" && { echo "ROGUE REJOIN DROPPED PLAYER 2"; kill_pair $PA $PB; exit 1; }

echo "== freeze joiner until host detects loss, then verify token auto-rejoin"
kill -STOP $PB
LOST=""
for i in $(seq 1 60); do
  sleep 1; alive $PA host
  grep -aq "player 2 lost" "$OUT/host.log" && { LOST=1; break; }
done
[ -n "$LOST" ] || { echo "HOST NEVER DETECTED LOSS"; kill -CONT $PB; kill_pair $PA $PB; exit 1; }
kill -CONT $PB

REJOINED=""
for i in $(seq 1 45); do
  sleep 1; alive $PA host; alive $PB joiner
  grep -aq "player 2 rejoined" "$OUT/host.log" && { REJOINED=1; break; }
done
[ -n "$REJOINED" ] || { echo "TOKEN AUTO-REJOIN FAILED"; kill_pair $PA $PB; exit 1; }
[ "$(grep -ac 'bootstrap adopted' "$OUT/joiner.log")" -ge 2 ] || { echo "NO SECOND BOOTSTRAP"; kill_pair $PA $PB; exit 1; }

kill_pair $PA $PB
wait_no_windows
fresh_menu_state

echo "== Part 2: mixed room exercises host live-RX PeerJoin guard (running + paused + 1400 ms fast loss)"
BEFORE=$(newtonia_windows)
PA=$(launch host2)
A=$(wait_new_window "$BEFORE") || { echo "NO HOST2 WINDOW"; kill_pair $PA; exit 1; }
BEFORE=$(newtonia_windows)
PB=$(launch legacy_joiner NEWTONIA_NET_TEST_NO_REJOIN_TOKEN=1)
B=$(wait_new_window "$BEFORE") || { echo "NO JOINER2 WINDOW"; kill_pair $PA $PB; exit 1; }
[ "$A" != "$B" ] || { echo "expected 2 windows (part 2), got '$A' '$B'"; kill_pair $PA $PB; exit 1; }

wait_for_menu host2 || { kill_pair $PA $PB; exit 1; }
wait_for_menu legacy_joiner || { kill_pair $PA $PB; exit 1; }

nav_host "$A"
CODE2=$(host_room_code host2)
[ -n "$CODE2" ] || { echo "NO PART2 ROOM CODE"; tail -25 "$OUT/host2.log"; kill_pair $PA $PB; exit 1; }
echo "part 2 room code: $CODE2"
nav_join "$B" "$CODE2" legacy_joiner

for i in $(seq 1 25); do
  grep -aq "bootstrap adopted" "$OUT/legacy_joiner.log" &&
    grep -aq "net: seats free 0 reported" "$OUT/host2.log" && break
  sleep 1
done
alive $PA host2; alive $PB legacy_joiner
grep -aq "bootstrap adopted" "$OUT/legacy_joiner.log" || { echo "NO PART2 BOOTSTRAP"; kill_pair $PA $PB; exit 1; }
grep -aq "net: seats free 0 reported" "$OUT/host2.log" || { echo "NO PART2 SEATS REPORT"; kill_pair $PA $PB; exit 1; }

# Running: mixed-room relay admits bare ?rejoin=1, host live-RX guard drops PeerJoin.
M1=$(probe_rejoin "?role=join&code=$CODE2&rejoin=1")
[ "$M1" = "JOINED" ] || { echo "MIXED ROOM FALLBACK DID NOT ADMIT: $M1"; kill_pair $PA $PB; exit 1; }
for i in $(seq 1 10); do
  grep -aq "ignoring PeerJoin while peer transport is live" "$OUT/host2.log" && break
  sleep 0.3
done
grep -aq "ignoring PeerJoin while peer transport is live" "$OUT/host2.log" || {
  echo "HOST DID NOT GUARD RUNNING SESSION"; tail -25 "$OUT/host2.log"; kill_pair $PA $PB; exit 1;
}
grep -aq "player 2 lost" "$OUT/host2.log" && { echo "RUNNING GUARD DROPPED PEER"; kill_pair $PA $PB; exit 1; }

# Paused: 1 Hz PING/PONG keeps last_rx_time fresh; guard must still hold.
key "$A" p
sleep 1.6
M2=$(probe_rejoin "?role=join&code=$CODE2&rejoin=1")
[ "$M2" = "JOINED" ] || { echo "MIXED ROOM PAUSED PROBE NOT ADMITTED: $M2"; kill_pair $PA $PB; exit 1; }
for i in $(seq 1 10); do
  [ "$(grep -ac 'ignoring PeerJoin while peer transport is live' "$OUT/host2.log")" -ge 2 ] && break
  sleep 0.3
done
[ "$(grep -ac 'ignoring PeerJoin while peer transport is live' "$OUT/host2.log")" -ge 2 ] || {
  echo "HOST DID NOT GUARD PAUSED SESSION"; tail -25 "$OUT/host2.log"; kill_pair $PA $PB; exit 1;
}
grep -aq "player 2 lost" "$OUT/host2.log" && { echo "PAUSED GUARD DROPPED PEER"; kill_pair $PA $PB; exit 1; }

# Kill the paused peer and wait >1400 ms (simulating NET_CLIENT_REJOIN_DELAY_MS=1500):
# the next rejoin knock must trigger fast loss detect immediately while paused.
kill -9 $PB; wait $PB 2>/dev/null
sleep 1.7
M3=$(probe_rejoin "?role=join&code=$CODE2&rejoin=1")
[ "$M3" = "JOINED" ] || { echo "PAUSED LOSS KNOCK NOT ADMITTED: $M3"; kill_pair $PA; exit 1; }
FAST=""
for i in $(seq 1 15); do
  grep -aq "peer rejoined the room - fast loss detect" "$OUT/host2.log" && { FAST=1; break; }
  sleep 0.3
done
[ -n "$FAST" ] || { echo "PAUSED FAST LOSS DETECT DID NOT FIRE"; tail -25 "$OUT/host2.log"; kill_pair $PA; exit 1; }

kill_pair $PA
wait_no_windows
assert_clean "$OUT/host.log" "$OUT/joiner.log" "$OUT/host2.log" "$OUT/legacy_joiner.log"
echo "REJOIN-AUTH-E2E-OK"
