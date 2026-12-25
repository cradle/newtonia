#!/bin/bash
# A leaderboard row's platform profile (LEADERBOARD.md "Profile accounts";
# net_policy.h net_profile_accounts_wanted): the board worker gives a row's
# platform account only to a reader it verified on the same platform, and
# the game then offers VIEW PROFILE on that row.
#
# Headless, against a local board worker (wrangler dev --local with
# FAKE_VERIFY, as leaderboard.sh). NEWTONIA_NET_TEST_PEER_PROFILE=xbox
# stands in for a platform backend that can show a profile for an account
# (peer_profile.sh), and NEWTONIA_NET_TEST_PLATFORM=6 makes a desktop build
# claim that platform.
#   The board is seeded with one row from that platform and one from Steam.
#   A verified reader on the platform sees one row with a profile: a
#     confirm on it asks WATCH REPLAY or VIEW PROFILE, and VIEW PROFILE
#     reaches the backend with the account.
#   A plain desktop reader sees the same two rows and no profile.
# Prints BOARD-PROFILE-E2E-OK. See TESTING.md.
set -u
if [ -z "${DISPLAY:-}" ]; then
  exec xvfb-run -a -s "-screen 0 1280x800x24" "$0" "$@"
fi
. "$(dirname "$0")/lib.sh"
# The plain build mints no platform credential; this hook sends a dummy one
# the FAKE_VERIFY worker attests (leaderboard.sh).
export NEWTONIA_BOARD_TEST_CRED=e2e-cred
export NEWTONIA_NET_TEST_PEER_PROFILE=xbox
export NEWTONIA_NET_TEST_PLATFORM_NAMES=1

PORT="${BOARD_PROFILE_PORT:-8798}"
export NEWTONIA_BOARD_URL="ws://127.0.0.1:$PORT/board"
( cd "$ROOT/board" &&
  exec npx -y wrangler@4 dev --local --port "$PORT" \
    --persist-to "$OUT/wrangler-state" \
    --var FAKE_VERIFY:1 --var SUBMIT_LIMIT:100 --var CANONICAL_SEASONS_ONLY:0 ) \
  > "$OUT/wrangler.log" 2>&1 &
WPID=$!
P=""
trap 'kill -9 $P 2>/dev/null; kill_tree "$WPID" 2>/dev/null' EXIT
echo "== starting FAKE_VERIFY board worker on :$PORT (pid $WPID)"
for i in $(seq 1 60); do
  curl -s --max-time 2 "http://127.0.0.1:$PORT" | grep -q newtonia-board && break
  [ "$i" = 60 ] && { echo "FATAL: no board worker on :$PORT"; tail -20 "$OUT/wrangler.log"; exit 1; }
  sleep 2
done

fail() { echo "$1"; [ -n "${2:-}" ] && tail -20 "$OUT/$2.log"; exit 1; }

# wait_log FILE PATTERN SECS: poll FILE for PATTERN
wait_log() {
  local i
  for i in $(seq 1 "$3"); do
    grep -aq "$2" "$OUT/$1.log" && return 0
    sleep 1
  done
  return 1
}

# open_board NAME [VAR=VAL ...]: launch a reader and open its LEADERBOARD.
# A fresh install's rows are NEW GAME, ONLINE, OPTIONS, LEADERBOARD (lib.sh
# skips the new-player start screen); the log line says the board opened.
open_board() {
  local name=$1
  shift
  P=$(launch "$name" "$@")
  wait_for_menu "$name" || fail "NO MENU" "$name"
  sleep 1
  W=$(newtonia_windows | tail -1)
  [ -n "$W" ] || fail "NO WINDOW FOR $name" "$name"
  key "$W" Return                       # past PRESS ENTER
  key "$W" s; key "$W" s; key "$W" s
  key "$W" Return
  wait_log "$name" "board: browsing season" 10 ||
    fail "$name DID NOT OPEN THE LEADERBOARD" "$name"
}

close_reader() { kill -9 "$P" 2>/dev/null; wait "$P" 2>/dev/null; P=""; sleep 1; }

echo "== an empty board, to learn this build's season"
open_board probe
wait_log probe "board: 0 row(s), 0 with a profile to show" 15 ||
  fail "THE EMPTY BOARD NEVER ANSWERED" probe
SEASON=$(grep -a "board: browsing season" "$OUT/probe.log" | head -1 |
         sed 's/.*browsing season //' | tr -d '\r')
[ -n "$SEASON" ] || fail "NO SEASON IN THE LOG" probe
echo "season: $SEASON"
close_reader

echo "== seeding one row from the platform and one from Steam"
node --input-type=module - "$NEWTONIA_BOARD_URL" "$SEASON" \
    "$ROOT/board/test/nrp_fixture.mjs" <<'EOF' || fail "SEED ROWS NOT PLACED"
const [url, season, fixture] = process.argv.slice(2);
const { build_nrp } = await import(fixture);
function seed(platform, name, run_id, score) {
  return new Promise((resolve, reject) => {
    const nrp = build_nrp({ game_version: season, run_id, score });
    const ws = new WebSocket(url);
    ws.binaryType = "arraybuffer";
    ws.onopen = () => ws.send(JSON.stringify({ t: "submit", size: nrp.length,
        platform, name, cred: "seed" }));
    ws.onmessage = (m) => {
      const f = JSON.parse(m.data);
      if (f.t === "submit-ok") {
        for (let p = 0; p < nrp.length; p += 60000)
          ws.send(nrp.subarray(p, Math.min(p + 60000, nrp.length)));
        ws.send(JSON.stringify({ t: "submit-end" }));
        return;
      }
      console.log(`seed ${name}: ${m.data}`);
      ws.close();
      f.t === "placed" ? resolve() : reject(new Error(m.data));
    };
    ws.onerror = () => reject(new Error("ws error"));
  });
}
setTimeout(() => process.exit(1), 20000);
try {
  await seed(6, "XBOXPILOT", 6006006n, 900);
  await seed(2, "STEAMPILOT", 2002002n, 500);
  process.exit(0);
} catch (e) { console.log(String(e)); process.exit(1); }
EOF

echo "== a verified reader on the platform is offered the row's profile"
open_board reader NEWTONIA_NET_TEST_PLATFORM=6 NEWTONIA_NET_NAME=READER
wait_log reader "board: 2 row(s), 1 with a profile to show" 15 ||
  fail "THE READER WAS NOT GIVEN THE ROW'S ACCOUNT" reader
wait_log reader "board: row 1 named by the platform: TAG " 10 ||
  fail "THE ROW WAS NOT NAMED BY THE PLATFORM" reader
grep -aq "board: row 2 named by the platform" "$OUT/reader.log" &&
  fail "THE OTHER PLATFORM'S ROW WAS NAMED BY THIS ONE" reader
key "$W" s; key "$W" s                  # past SOLO/CO-OP and SEASON: rank 1
shot "$W" boardprofile-list
key "$W" Return
wait_log reader "board: asking replay or profile (rank 1," 10 ||
  fail "A CONFIRM ON THE ROW DID NOT ASK" reader
shot "$W" boardprofile-pick
# WATCH REPLAY leads the choices where the row's replay plays on this build.
grep -aq "asking replay or profile (rank 1, 3 choices)" "$OUT/reader.log" &&
  key "$W" s
key "$W" Return
wait_log reader "board: showing a row's profile (rank 1)" 10 ||
  fail "VIEW PROFILE DID NOT SHOW THE PROFILE" reader
wait_log reader "platform profile shown (platform 6, account given)" 10 ||
  fail "THE BACKEND WAS NOT GIVEN THE ROW'S ACCOUNT" reader
# BACK is the last choice, and returns to the list with the board still up.
key "$W" s; key "$W" Return; sleep 0.5
shot "$W" boardprofile-back
kill -0 "$P" 2>/dev/null || fail "THE READER DIED" reader
grep -aq "board: fetching replay\|board: connection closed" "$OUT/reader.log" &&
  fail "THE CHOICES DID MORE THAN SHOW A PROFILE" reader
close_reader

echo "== a plain desktop reader is offered nobody's"
open_board plain NEWTONIA_NET_NAME=PLAIN
wait_log plain "board: 2 row(s), 0 with a profile to show" 15 ||
  fail "A PLAIN READER'S BOARD IS NOT TWO PLAIN ROWS" plain
grep -aq "board: [0-9]* row(s), [1-9]" "$OUT/plain.log" &&
  fail "A PLAIN READER WAS GIVEN AN ACCOUNT" plain
grep -aq "named by the platform" "$OUT/plain.log" &&
  fail "A PLAIN READER'S ROW WAS NAMED BY THE PLATFORM" plain
shot "$W" boardprofile-plain
close_reader

assert_clean "$OUT"/probe.log "$OUT"/reader.log "$OUT"/plain.log
echo "BOARD-PROFILE-E2E-OK"
