#!/bin/bash
# A player dropped from a game who types its room code again is rejoining,
# not joining afresh (field, 2026-12-25: the host's network was down, the
# dropped player's automatic rejoin had given up, and typing the code said
# THAT ROOM IS FULL - the relay still held the host's last seat count, in
# which the dropped player's own seat was taken).
#
# Five rounds, one per run (ROUND=freeze, the default; the wrappers
# dropped_rejoin_reclaim.sh, dropped_rejoin_lobby.sh,
# dropped_rejoin_retry.sh and dropped_rejoin_refused.sh run the others).
#
# freeze and reclaim: host + joiner pair up and play (the room reports no
# free seat), the host goes away, the joiner's automatic rejoin runs out
# its budget and gives up, the joiner goes back to JOIN and enters the
# same code, the host returns, and the joiner must be back in the same
# game.
#   freeze: the host is stopped with its relay socket open, so the relay
#      goes on answering from the last seat report: anyone else's knock is
#      refused "room-full" (asserted with a probe), and the dropped
#      joiner's must not be (it carries the seat's rejoin token). Before
#      the joiner types the code, an invite to the room arrives and times
#      out on the absent host: a try that only failed must not cost the
#      seat. At the end the joiner leaves on purpose (EXIT TO MENU). That
#      seat is given up: entering the code once more is an ordinary join.
#   reclaim: the host's relay socket is cut while it is away, so it
#      returns on a new one and reclaims the room with the joiner already
#      waiting in it (how a network that was really gone ends).
#
# lobby: the same refusal one step earlier, in a waiting room. A full room
# that has not started, the host stops, and the relay is out of the
# joiner's reach, so its waiting-room reconnect is never answered and the
# only token it holds is the first join's. The joiner backs out of the
# reconnect, the relay comes back, and the code entered again must knock
# as the seat and be seated once the host runs again.
#
# retry: tries that fail for a passing reason must not cost the seat. A
# waiting room again, with the host stopped and the joiner backed out.
# The joiner shares its preferences file with the host (as two instances
# on one machine do), so the room's code is also "the last room hosted
# from here": with the code on the clipboard the join screen takes it by
# itself and must wait for the host as for any room it was dropped from,
# not give it up after 8 s as its own old room. Then all three of the
# room's joiner connections are held by others, so the code typed next is
# answered "room-full" whatever it carries; once they are free the code
# typed again must still knock as the seat, and be seated when the host
# runs again. Last, the host stops once more: the full answer had put the
# code on the list the clipboard is not joined from, the joiner has been
# in the room since, and so the clipboard's code must be taken again.
#
# refused: a refusal that will not change ends the seat. The joiner drops,
# its automatic rejoin reaches the host, and the host turns it away inside
# the handshake (platform policy; NEWTONIA_NET_TEST_PEER_VERDICT=rejoin-wait
# on the host allows the first join and never answers for a later one).
# The code entered after that is an ordinary join, typed by hand: the
# clipboard's copy is not taken either.
#
# Prints DROPPED-REJOIN-E2E-OK. See TESTING.md.
set -u
if [ -z "${DISPLAY:-}" ]; then
  exec xvfb-run -a -s "-screen 0 1280x800x24" "$0" "$@"
fi
. "$(dirname "$0")/lib.sh"
relay_check

PA=""; PB=""; PC=""   # host, joiner, and the lobby round's bystander
fail() {
  echo "FAIL: $1"
  [ -n "$PA" ] && kill -CONT "$PA" 2>/dev/null
  [ -n "$PB" ] && kill -CONT "$PB" 2>/dev/null
  release_sockets
  proxy_stop
  kill_pair $PA $PB $PC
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

# A plain TCP relay in front of the room server, for one instance alone:
# ending it is that instance's network going away as the room server sees
# it.
PROXY_PORT="${DROPPED_REJOIN_PROXY_PORT:-8797}"
PROXY_PID=""
proxy_start() {
  local hp="${NEWTONIA_SIGNAL_URL#ws://}"; hp="${hp%%/*}"
  PROXY_TO="$hp" PROXY_PORT="$PROXY_PORT" node -e '
    const net = require("net");
    const [host, port] = process.env.PROXY_TO.split(":");
    net.createServer((c) => {
      const u = net.connect(Number(port), host);
      c.pipe(u); u.pipe(c);
      const end = () => { c.destroy(); u.destroy(); };
      c.on("error", end); u.on("error", end); c.on("close", end); u.on("close", end);
    }).listen(Number(process.env.PROXY_PORT), "127.0.0.1");
  ' & PROXY_PID=$!
  sleep 1
  kill -0 $PROXY_PID 2>/dev/null || fail "the proxy did not start (port $PROXY_PORT)"
}
# (Nothing to stop returns at once: a bare "wait" would wait for every
# other background job of this shell.)
proxy_stop() {
  [ -n "$PROXY_PID" ] || return 0
  kill "$PROXY_PID" 2>/dev/null; wait "$PROXY_PID" 2>/dev/null
  PROXY_PID=""
}
trap proxy_stop EXIT

# round NAME MODE: pair up, take the host away (SIGSTOP), let the joiner's
# automatic rejoin give up, enter the code by hand, bring the host back.
# Leaves the pair playing: PA/PB, A/B, CODE, and the logs host-NAME /
# joiner-NAME.
#   freeze  - the host's relay socket stays open, so the relay answers from
#             the last seat report (the field case), and the host wakes on
#             that same socket.
#   reclaim - the host's relay socket runs through the proxy, which is cut
#             while the host is away: the room server sees the host go, and
#             the host comes back on a NEW socket and reclaims the room
#             with the joiner already waiting in it (how a network that
#             was really gone ends).
round() {
  local NAME=$1 MODE=$2 H=host-$1 J=joiner-$1 BEFORE N R BACK i
  echo "===== round $NAME ====="
  fresh_menu_state
  BEFORE=$(newtonia_windows)
  if [ "$MODE" = reclaim ]; then
    proxy_start
    PA=$(launch $H NEWTONIA_SIGNAL_URL="ws://127.0.0.1:$PROXY_PORT/ws")
  else PA=$(launch $H); fi
  A=$(wait_new_window "$BEFORE") || fail "no host window"
  BEFORE=$(newtonia_windows)
  PB=$(launch $J NEWTONIA_TEST_INVITE_FILE="$OUT/invite-$NAME")
  B=$(wait_new_window "$BEFORE") || fail "no joiner window"
  wait_for_menu $H || fail "host never reached the menu"
  wait_for_menu $J || fail "joiner never reached the menu"

  nav_host "$A"
  CODE=$(host_room_code $H)
  [ -n "$CODE" ] || fail "no room code"
  echo "room code: $CODE"
  nav_join "$B" "$CODE" $J
  for i in $(seq 1 25); do
    grep -aq "bootstrap adopted" "$OUT/$J.log" &&
      grep -aq "net: seats free 0 reported" "$OUT/$H.log" && break
    sleep 1
  done
  alive $PA $H; alive $PB $J
  grep -aq "bootstrap adopted" "$OUT/$J.log" || fail "never connected"
  grep -aq "net: seats free 0 reported" "$OUT/$H.log" || fail "host never reported a full room"

  echo "== stop the host; the joiner's automatic rejoin must give up"
  kill -STOP $PA
  wait_log $J "auto-rejoining room" 60 || fail "joiner never noticed the lost host"
  wait_log $J "rejoin gave up" 120 || fail "the automatic rejoin never gave up"
  sleep 1
  alive $PB $J

  if [ "$MODE" = freeze ]; then
    R=$(probe_fresh "$CODE")
    [ "$R" = "ERR:room-full" ] ||
      fail "a stranger's knock was not refused (got $R): the room is not in the state this test needs"
    # An invite to the room arrives (NEWTONIA_TEST_INVITE_FILE). It knocks
    # as the seat too, is admitted, and fails after 45 s because the host
    # cannot answer. That is a try that failed, not a room that is gone:
    # the seat must still be there for the code typed next. (The code is
    # on the clipboard's dead list from here, so it is typed.)
    echo "== an invite to the room arrives and times out on the absent host"
    # (Renamed into place: the game polls for the file every frame and
    # must never meet it between its creation and its write.)
    printf '%s\n' "$CODE" > "$OUT/invite-$NAME.tmp"
    mv "$OUT/invite-$NAME.tmp" "$OUT/invite-$NAME"
    wait_log $J "invite to room $CODE (dropped from it - as a rejoin)" 20 ||
      fail "the invite was not joined as a rejoin"
    wait_log $J "cold invite failed: THE HOST IS NOT RESPONDING" 70 ||
      fail "the invite never timed out on the absent host"
    grep -a "cold invite failed" "$OUT/$J.log" | grep -qv "HOST IS NOT RESPONDING" &&
      fail "the invite failed for another reason than the absent host"
    sleep 1
    alive $PB $J
  else
    # The host's socket ends now, late, so the room's two minutes without
    # a host are not spent on the joiner's 60 s of rejoin tries. The proxy
    # is back at once for the host's return.
    proxy_stop; proxy_start
  fi

  echo "== the dropped joiner enters the same code"
  N=$(join_count $J)
  key "$B" Return; sleep 1            # failure screen -> HOST / JOIN
  key "$B" s; key "$B" Return; sleep 1  # JOIN
  enter_code "$B" "$CODE" $J "$N" || fail "the joiner never sent the join"
  sleep 4
  alive $PB $J
  shot "$B" dropped-rejoin-$NAME-waiting
  grep -a "\[lobby\] relay err" "$OUT/$J.log" | tail -1 | grep -q "room-full" &&
    fail "the dropped joiner was told THAT ROOM IS FULL"
  grep -a "\[lobby\] joining room" "$OUT/$J.log" | tail -1 | grep -q "as a rejoin" ||
    fail "the join was not sent as a rejoin"

  echo "== wake the host; the joiner must land back in the same game"
  kill -CONT $PA
  BACK=""
  for i in $(seq 1 60); do
    sleep 1; alive $PA $H; alive $PB $J
    grep -aq "player 2 rejoined" "$OUT/$H.log" &&
      [ "$(grep -ac 'bootstrap adopted' "$OUT/$J.log")" -ge 2 ] && { BACK=1; break; }
  done
  [ -n "$BACK" ] || { tail -30 "$OUT/$J.log"; fail "the joiner never got back into the game"; }
  echo "== back in the game"
}

# The waiting-room round. Sets PA/PB and the logs host-lobby / joiner-lobby.
round_lobby() {
  local H=host-lobby J=joiner-lobby O=other-lobby BEFORE R MENUS JOINED SEATED i C
  echo "===== round lobby ====="
  fresh_menu_state
  # Three seats and no auto-start: a room that is full and still waiting
  # (a two-seat room has no waiting room; it starts on the first join).
  # "other" fills seat 2 and is otherwise a bystander.
  export NEWTONIA_NET_TEST_SEATS=3 NEWTONIA_NET_TEST_LOBBY_NO_AUTOSTART=1
  proxy_start
  BEFORE=$(newtonia_windows)
  PA=$(launch $H)
  A=$(wait_new_window "$BEFORE") || fail "no host window"
  BEFORE=$(newtonia_windows)
  PC=$(launch $O)
  C=$(wait_new_window "$BEFORE") || fail "no window for the bystander"
  BEFORE=$(newtonia_windows)
  PB=$(launch $J NEWTONIA_SIGNAL_URL="ws://127.0.0.1:$PROXY_PORT/ws")
  B=$(wait_new_window "$BEFORE") || fail "no joiner window"
  wait_for_menu $H || fail "host never reached the menu"
  wait_for_menu $O || fail "bystander never reached the menu"
  wait_for_menu $J || fail "joiner never reached the menu"

  nav_host "$A"
  CODE=$(host_room_code $H)
  [ -n "$CODE" ] || fail "no room code"
  echo "room code: $CODE"
  nav_join "$C" "$CODE" $O
  wait_log $H "seat 2 filled" 40 || fail "the bystander was never seated"
  nav_join "$B" "$CODE" $J
  wait_log $H "seat 3 filled" 40 || fail "the joiner was never seated"
  wait_log $H "seats free 0 reported" 15 || fail "host never reported a full room"
  sleep 2
  alive $PA $H; alive $PB $J; alive $PC $O
  grep -aq "waiting room: starting" "$OUT/$H.log" && fail "the room started (not a test)"

  echo "== stop the host and cut the joiner off from the relay"
  kill -STOP $PA
  proxy_stop
  wait_log $J "lost the host in the waiting room" 90 ||
    fail "the joiner never started its waiting-room reconnect"
  JOINED=$(grep -ac "ROOM FOUND\|\[lobby\] joining with" "$OUT/$J.log")

  echo "== the joiner backs out of the reconnect"
  MENUS=$(grep -ac "Presence: In the Menu" "$OUT/$J.log")
  key "$B" Escape
  for i in $(seq 1 15); do
    [ "$(grep -ac 'Presence: In the Menu' "$OUT/$J.log")" -gt "$MENUS" ] && break
    sleep 1
  done
  [ "$(grep -ac 'Presence: In the Menu' "$OUT/$J.log")" -gt "$MENUS" ] ||
    fail "the joiner never got back to the menu"
  alive $PB $J
  [ "$(grep -ac "ROOM FOUND\|\[lobby\] joining with" "$OUT/$J.log")" -eq "$JOINED" ] ||
    fail "a reconnect try was answered before the joiner backed out (not a test)"

  proxy_start   # the joiner's network is back; the host is still away
  R=$(probe_fresh "$CODE")
  [ "$R" = "ERR:room-full" ] ||
    fail "a stranger's knock was not refused (got $R): the room is not in the state this test needs"

  echo "== the dropped joiner enters the same code"
  nav_join "$B" "$CODE" $J
  sleep 4
  alive $PB $J
  shot "$B" dropped-rejoin-lobby-waiting
  grep -a "\[lobby\] relay err" "$OUT/$J.log" | tail -1 | grep -q "room-full" &&
    fail "the dropped joiner was told THAT ROOM IS FULL"
  grep -a "\[lobby\] joining room" "$OUT/$J.log" | tail -1 | grep -q "as a rejoin" ||
    fail "the join was not sent as a rejoin"

  echo "== wake the host; the joiner must be seated in the waiting room again"
  # Seated is the host describing the room to it, which a joiner hears
  # only once its link to the host is up ("room members from the host").
  SEATED=$(grep -ac "room members from the host" "$OUT/$J.log")
  kill -CONT $PA
  for i in $(seq 1 60); do
    sleep 1; alive $PA $H; alive $PB $J
    [ "$(grep -ac 'room members from the host' "$OUT/$J.log")" -gt "$SEATED" ] && break
  done
  [ "$(grep -ac 'room members from the host' "$OUT/$J.log")" -gt "$SEATED" ] ||
    { tail -30 "$OUT/$J.log"; fail "the joiner was never seated again"; }
  echo "== seated again"
  proxy_stop
}

# Joiner sockets held open on the room, by nobody the host will ever
# seat. Three is all the room server allows a room, so while they are held
# every further knock is answered "room-full", the seat's own included.
HOLD_PID=""
hold_sockets() {  # $1=code; returns once all three are in
  rm -f "$OUT/held"
  HOLD_URL="$NEWTONIA_SIGNAL_URL?role=join&code=$1&rt=1" HOLD_OUT="$OUT/held" node -e '
    const fs = require("fs");
    let n = 0;
    for (let i = 0; i < 3; i++) {
      const ws = new WebSocket(process.env.HOLD_URL);
      ws.onmessage = (m) => {
        const f = JSON.parse(m.data);
        if (f.t === "joined" && ++n === 3) fs.writeFileSync(process.env.HOLD_OUT, "HELD\n");
        if (f.t === "err") fs.writeFileSync(process.env.HOLD_OUT, "ERR:" + f.reason + "\n");
      };
      ws.onerror = () => fs.writeFileSync(process.env.HOLD_OUT, "WSERR\n");
    }
    setInterval(() => {}, 1000);
  ' & HOLD_PID=$!
  local i
  for i in $(seq 1 20); do
    [ -s "$OUT/held" ] && break
    sleep 0.5
  done
  [ "$(cat "$OUT/held" 2>/dev/null)" = "HELD" ]
}
release_sockets() {
  [ -n "$HOLD_PID" ] || return 0
  kill "$HOLD_PID" 2>/dev/null; wait "$HOLD_PID" 2>/dev/null
  HOLD_PID=""
}
trap 'proxy_stop; release_sockets' EXIT

# The retry round: tries that fail for a passing reason. Sets PA/PB and
# the logs host-retry / joiner-retry.
round_retry() {
  local H=host-retry J=joiner-retry BEFORE N MENUS SEATED LOST TOOK i
  echo "===== round retry ====="
  command -v xclip >/dev/null || fail "xclip is not installed"
  fresh_menu_state
  # Four seats: a waiting room that two players do not fill, so the room
  # server lets the held sockets in.
  export NEWTONIA_NET_TEST_SEATS=4
  BEFORE=$(newtonia_windows)
  PA=$(launch $H)
  A=$(wait_new_window "$BEFORE") || fail "no host window"
  wait_for_menu $H || fail "host never reached the menu"
  nav_host "$A"
  CODE=$(host_room_code $H)
  [ -n "$CODE" ] || fail "no room code"
  echo "room code: $CODE"
  # The joiner starts only now. The two share one preferences file, and
  # the host has just written this code into it as the last room hosted
  # from here: to the joiner the code looks like its own old room.
  grep -q "^last_hosted_code=$CODE" "$XDG_DATA_HOME/cc.gfm/newtonia/preferences.ini" ||
    fail "the host's room code is not in the shared preferences (not a test)"
  BEFORE=$(newtonia_windows)
  PB=$(launch $J)
  B=$(wait_new_window "$BEFORE") || fail "no joiner window"
  wait_for_menu $J || fail "joiner never reached the menu"
  nav_join "$B" "$CODE" $J
  wait_log $H "seat 2 filled" 40 || fail "the joiner was never seated"
  wait_log $J "room members from the host" 20 || fail "the joiner never heard the room described"
  sleep 2
  alive $PA $H; alive $PB $J

  echo "== stop the host; the joiner loses it and backs out to the menu"
  kill -STOP $PA
  wait_log $J "lost the host in the waiting room" 60 ||
    fail "the joiner never noticed the lost host"
  printf '' | xclip -selection clipboard -i
  MENUS=$(grep -ac "Presence: In the Menu" "$OUT/$J.log")
  for i in 1 2 3; do
    key "$B" Escape; sleep 2
    [ "$(grep -ac 'Presence: In the Menu' "$OUT/$J.log")" -gt "$MENUS" ] && break
  done
  [ "$(grep -ac 'Presence: In the Menu' "$OUT/$J.log")" -gt "$MENUS" ] ||
    fail "the joiner never got back to the menu"
  alive $PB $J

  echo "== the code is on the clipboard: the join screen takes it by itself"
  printf '%s' "$CODE" | xclip -selection clipboard -i
  N=$(join_count $J)
  key "$B" Return; sleep 1; key "$B" s; key "$B" Return; sleep 1
  key "$B" s; key "$B" Return
  for i in $(seq 1 40); do
    [ "$(join_count $J)" -gt "$N" ] && break
    sleep 0.5
  done
  [ "$(join_count $J)" -gt "$N" ] || fail "the code on the clipboard was never joined"
  grep -a "\[lobby\] joining room" "$OUT/$J.log" | tail -1 | grep -q "as a rejoin" ||
    fail "the clipboard join was not sent as a rejoin"
  # The host cannot answer. A join of one's own old room gives up after
  # 8 s; this one is the room the joiner was dropped from and must go on
  # waiting.
  sleep 12
  alive $PB $J
  shot "$B" dropped-rejoin-retry-clipboard
  grep -aq "no host answered the join" "$OUT/$J.log" &&
    fail "the dropped room was given up on as the player's own old room"
  printf '' | xclip -selection clipboard -i
  MENUS=$(grep -ac "Presence: In the Menu" "$OUT/$J.log")
  for i in 1 2 3; do
    key "$B" Escape; sleep 2
    [ "$(grep -ac 'Presence: In the Menu' "$OUT/$J.log")" -gt "$MENUS" ] && break
  done
  [ "$(grep -ac 'Presence: In the Menu' "$OUT/$J.log")" -gt "$MENUS" ] ||
    fail "the joiner never got back to the menu from the clipboard join"

  echo "== the room's three joiner connections are taken: the code is refused"
  hold_sockets "$CODE" || fail "could not hold three joiner sockets ($(cat "$OUT/held" 2>/dev/null)): not a test"
  N=$(join_count $J)
  key "$B" Return; sleep 1; key "$B" s; key "$B" Return; sleep 1
  key "$B" s; key "$B" Return; sleep 1
  enter_code "$B" "$CODE" $J "$N" || fail "the joiner never sent the first join"
  wait_log $J "relay err 'room-full'" 10 ||
    fail "the room server never said room-full (not a test)"
  grep -a "\[lobby\] joining room" "$OUT/$J.log" | tail -1 | grep -q "as a rejoin" ||
    fail "the refused join was not sent as a rejoin"
  shot "$B" dropped-rejoin-retry-full
  release_sockets
  sleep 2

  echo "== the connections are free again: the same code, once more"
  N=$(join_count $J)
  TOOK=$(grep -ac "the relay took the join" "$OUT/$J.log")
  key "$B" Return; sleep 1            # failure screen -> HOST / JOIN
  key "$B" s; key "$B" Return; sleep 1  # JOIN
  enter_code "$B" "$CODE" $J "$N" || fail "the joiner never sent the second join"
  sleep 3
  alive $PB $J
  [ "$(grep -ac "relay err 'room-full'" "$OUT/$J.log")" -eq 1 ] ||
    fail "the second try was told THAT ROOM IS FULL"
  grep -a "\[lobby\] joining room" "$OUT/$J.log" | tail -1 | grep -q "as a rejoin" ||
    fail "the try after a full answer was not sent as a rejoin: the seat was forgotten"
  # Taken by the relay while the host is still stopped, so nothing the
  # host reports on waking can have helped it in.
  [ "$(grep -ac "the relay took the join" "$OUT/$J.log")" -gt "$TOOK" ] ||
    fail "the relay did not take the second try while the host was away"

  echo "== wake the host; the joiner must be seated in the waiting room again"
  SEATED=$(grep -ac "room members from the host" "$OUT/$J.log")
  kill -CONT $PA
  for i in $(seq 1 60); do
    sleep 1; alive $PA $H; alive $PB $J
    [ "$(grep -ac 'room members from the host' "$OUT/$J.log")" -gt "$SEATED" ] && break
  done
  [ "$(grep -ac 'room members from the host' "$OUT/$J.log")" -gt "$SEATED" ] ||
    { tail -30 "$OUT/$J.log"; fail "the joiner was never seated again"; }
  echo "== seated again"

  # The full answer above put the code on the list of rooms the clipboard
  # is not to be joined from. The joiner has been in the room since, so
  # that is over: dropped once more, the code on the clipboard must be
  # taken as before.
  echo "== dropped once more: the clipboard's code is taken again"
  sleep 2
  LOST=$(grep -ac "lost the host in the waiting room" "$OUT/$J.log")
  kill -STOP $PA
  for i in $(seq 1 60); do
    [ "$(grep -ac 'lost the host in the waiting room' "$OUT/$J.log")" -gt "$LOST" ] && break
    sleep 1
  done
  [ "$(grep -ac 'lost the host in the waiting room' "$OUT/$J.log")" -gt "$LOST" ] ||
    fail "the joiner never noticed the host lost a second time"
  MENUS=$(grep -ac "Presence: In the Menu" "$OUT/$J.log")
  for i in 1 2 3; do
    key "$B" Escape; sleep 2
    [ "$(grep -ac 'Presence: In the Menu' "$OUT/$J.log")" -gt "$MENUS" ] && break
  done
  [ "$(grep -ac 'Presence: In the Menu' "$OUT/$J.log")" -gt "$MENUS" ] ||
    fail "the joiner never got back to the menu after the second loss"
  printf '%s' "$CODE" | xclip -selection clipboard -i
  N=$(join_count $J)
  key "$B" Return; sleep 1; key "$B" s; key "$B" Return; sleep 1
  key "$B" s; key "$B" Return
  for i in $(seq 1 40); do
    [ "$(join_count $J)" -gt "$N" ] && break
    sleep 0.5
  done
  [ "$(join_count $J)" -gt "$N" ] ||
    fail "the clipboard's code was passed over: the room is still on the dead list"
  grep -a "\[lobby\] joining room" "$OUT/$J.log" | tail -1 | grep -q "as a rejoin" ||
    fail "the second clipboard join was not sent as a rejoin"
  SEATED=$(grep -ac "room members from the host" "$OUT/$J.log")
  kill -CONT $PA
  for i in $(seq 1 60); do
    sleep 1; alive $PA $H; alive $PB $J
    [ "$(grep -ac 'room members from the host' "$OUT/$J.log")" -gt "$SEATED" ] && break
  done
  [ "$(grep -ac 'room members from the host' "$OUT/$J.log")" -gt "$SEATED" ] ||
    { tail -30 "$OUT/$J.log"; fail "the joiner was never seated a third time"; }
  printf '' | xclip -selection clipboard -i
  echo "== seated a third time"
}

# The refused round. Sets PA/PB and the logs host-refused / joiner-refused.
round_refused() {
  local H=host-refused J=joiner-refused BEFORE N i
  echo "===== round refused ====="
  fresh_menu_state
  BEFORE=$(newtonia_windows)
  PA=$(launch $H NEWTONIA_NET_TEST_PEER_VERDICT=rejoin-wait)
  A=$(wait_new_window "$BEFORE") || fail "no host window"
  BEFORE=$(newtonia_windows)
  PB=$(launch $J)
  B=$(wait_new_window "$BEFORE") || fail "no joiner window"
  wait_for_menu $H || fail "host never reached the menu"
  wait_for_menu $J || fail "joiner never reached the menu"

  nav_host "$A"
  CODE=$(host_room_code $H)
  [ -n "$CODE" ] || fail "no room code"
  echo "room code: $CODE"
  nav_join "$B" "$CODE" $J
  wait_log $J "bootstrap adopted" 25 || fail "never connected"
  alive $PA $H; alive $PB $J

  echo "== the joiner drops (stopped until the host gives its link up)"
  kill -STOP $PB
  for i in $(seq 1 60); do
    sleep 1; alive $PA $H
    grep -aq "player 2 lost" "$OUT/$H.log" && break
  done
  grep -aq "player 2 lost" "$OUT/$H.log" || fail "the host never noticed the lost joiner"
  kill -CONT $PB

  echo "== its automatic rejoin is turned away inside the handshake"
  wait_log $J "auto-rejoining room" 60 || fail "the joiner never tried to rejoin"
  wait_log $H "net: refusing not-allowed pilot at the handshake" 60 ||
    fail "the host never refused the rejoin: this round did not test what it is for"
  wait_log $J "net: host refused this connection (reason" 15 ||
    fail "the joiner never heard the refusal"
  sleep 2
  alive $PA $H; alive $PB $J
  shot "$B" dropped-rejoin-refused

  echo "== the code entered after the refusal is an ordinary join"
  N=$(join_count $J)
  key "$B" Return; sleep 1            # failure screen -> HOST / JOIN
  key "$B" s; key "$B" Return; sleep 1  # JOIN
  # The host runs and owns the clipboard, which holds the code: a room that
  # was not put on the dead list is joined from it here, with no typing.
  for i in $(seq 1 12); do
    [ "$(join_count $J)" -gt "$N" ] &&
      fail "the clipboard's code was joined after a refusal that will not change"
    sleep 0.5
  done
  enter_code "$B" "$CODE" $J "$N" || fail "the joiner never sent the join"
  sleep 1
  grep -a "\[lobby\] joining room" "$OUT/$J.log" | tail -1 | grep -q "as a rejoin" &&
    fail "the join after the refusal was still sent as the old seat's rejoin"
  alive $PA $H; alive $PB $J
}

ROUND="${ROUND:-freeze}"
case "$ROUND" in
reclaim)
  round reclaim reclaim
  grep -aq "net: reclaiming room" "$OUT/host-reclaim.log" ||
    fail "the host never reclaimed its room: this round did not test what it is for"
  proxy_stop
  ;;
freeze)
  round freeze freeze
  H=host-freeze; J=joiner-freeze

  echo "== the joiner leaves on purpose: the next join is an ordinary one"
  # The host paused on the loss and the pause is shared, so the joiner is
  # back on the pause menu already (Esc there would resume). s clamps on its
  # last row, EXIT TO MENU.
  sleep 2
  grep -a "net: pause state" "$OUT/$J.log" | tail -1 | grep -q paused ||
    fail "the joiner is not on the shared pause after the rejoin"
  MENUS=$(grep -ac "Presence: In the Menu" "$OUT/$J.log")
  shot "$B" dropped-rejoin-pause
  key "$B" s; key "$B" s; key "$B" s; key "$B" Return
  sleep 1
  shot "$B" dropped-rejoin-left
  for i in $(seq 1 15); do
    [ "$(grep -ac 'Presence: In the Menu' "$OUT/$J.log")" -gt "$MENUS" ] && break
    sleep 1
  done
  [ "$(grep -ac 'Presence: In the Menu' "$OUT/$J.log")" -gt "$MENUS" ] ||
    fail "the joiner never got back to the menu"
  alive $PA $H; alive $PB $J
  fresh_menu_state
  nav_join "$B" "$CODE" $J
  sleep 2
  grep -a "\[lobby\] joining room" "$OUT/$J.log" | tail -1 | grep -q "as a rejoin" &&
    fail "a join after leaving on purpose was sent as a rejoin"
  for i in $(seq 1 30); do
    sleep 1; alive $PA $H; alive $PB $J
    [ "$(grep -ac 'bootstrap adopted' "$OUT/$J.log")" -ge 3 ] && break
  done
  [ "$(grep -ac 'bootstrap adopted' "$OUT/$J.log")" -ge 3 ] ||
    fail "the ordinary join after leaving never connected"
  ;;
lobby)
  round_lobby
  ;;
retry)
  round_retry
  ;;
refused)
  round_refused
  ;;
*)
  echo "unknown ROUND '$ROUND' (freeze, reclaim, lobby, retry, refused)"; exit 2 ;;
esac

kill_pair $PA $PB $PC
wait_no_windows
assert_clean "$OUT/host-$ROUND.log" "$OUT/joiner-$ROUND.log"
echo "DROPPED-REJOIN-E2E-OK"
