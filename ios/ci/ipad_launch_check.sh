#!/bin/bash
# iPad launch check for ios.yml: start the game on an iPad simulator on the
# selected Xcode's runtime, full screen and in a window, and keep
# screenshots of each.
#
# usage: ipad_launch_check.sh <Newtonia.app> <output dir>
#
# PROBE VERSION: nothing here fails the job yet. It records what the
# simulator offers so the real check can be written against it.
set -u
APP=$1
OUT=$2
HERE=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
DD="$OUT/../ipad-uitest-dd"

lim() { perl -e 'alarm shift; exec @ARGV' "$@" </dev/null; }

SDK_VER=$(xcrun --sdk iphonesimulator --show-sdk-version)
xcrun simctl list devices available -j > "$OUT/devices.json"
PICK=$(python3 -c "
import json, sys
want = 'iOS-' + sys.argv[1].replace('.', '-')
ds = json.load(open(sys.argv[2]))['devices']
pads = [(rt, d) for rt, v in ds.items() for d in v if 'iPad' in d['name']]
for rt, d in pads:
    print('available:', rt.rsplit('.', 1)[-1], d['name'], file=sys.stderr)
pads.sort(key=lambda p: (not p[0].endswith(want), 'Pro 13' not in p[1]['name'], 'Pro' not in p[1]['name']))
if not pads:
    sys.exit('no available iPad simulator')
rt, d = pads[0]
print(d['udid'], rt.rsplit('.', 1)[-1], d['name'])
" "$SDK_VER" "$OUT/devices.json") || exit 1
UDID=${PICK%% *}
echo "simulator: $PICK (SDK $SDK_VER)"
trap 'xcrun simctl shutdown "$UDID" </dev/null >/dev/null 2>&1 || true' EXIT

# --- probe: which settings does the runtime know for windowed apps? -------
ROOT=$(xcrun simctl list runtimes -j | python3 -c "
import json, sys
want = 'iOS-' + sys.argv[1].replace('.', '-')
for r in json.load(sys.stdin)['runtimes']:
    if r['identifier'].endswith(want):
        print(r.get('runtimeRoot', '')); break
" "$SDK_VER")
echo "runtime root: $ROOT"
(
  echo "== files named after multitasking"
  find "$ROOT/System/Library" "$ROOT/Applications" -maxdepth 6 \( -iname '*multitask*' -o -iname '*chamois*' -o -iname '*windowing*' \) 2>/dev/null | head -n 60
  for f in "$ROOT"/System/Library/Caches/com.apple.dyld/dyld_sim_shared_cache_* \
           "$ROOT/System/Library/CoreServices/SpringBoard.app/SpringBoard" \
           "$ROOT/Applications/Preferences.app/Preferences"; do
    [ -f "$f" ] || continue
    case "$f" in *.map|*.atlas) continue ;; esac
    echo "== $f"
    lim 400 strings -a "$f" | LC_ALL=C grep -E '^[A-Za-z_.]{0,60}(Chamois|Windowing|WindowedApp|Medusa|StageManager|FlexibleWindow|MultitaskingMode|WindowingMode)[A-Za-z_.]{0,60}$' | sort -u | head -n 400
  done
) > "$OUT/probe-keys.txt" 2>&1 &
PROBE_PID=$!

# --- boot ------------------------------------------------------------------
boot() {
  local limit=360
  SECONDS=0
  if ! lim "$limit" xcrun simctl boot "$UDID" ||
     ! lim "$(( limit > SECONDS + 10 ? limit - SECONDS : 10 ))" xcrun simctl bootstatus "$UDID" -b; then
    echo "::error::simulator $PICK did not finish booting in ${limit} s (stopped after ${SECONDS} s)"
    xcrun simctl list devices
    return 1
  fi
  date -u "+booted at %H:%M:%S (${SECONDS} s)"
}
boot || exit 1
xcrun simctl install "$UDID" "$APP"

echo "::group::springboard defaults at first boot"
lim 30 xcrun simctl spawn "$UDID" defaults read com.apple.springboard || true
echo "::endgroup::"

GAME_PID=
launch_game() {  # $1 = log file
  : > "$1"
  env SIMCTL_CHILD_SDL_AUDIODRIVER=dummy SIMCTL_CHILD_NEWTONIA_TEST_FRAME_SLEEP_MS=200 \
    xcrun simctl launch --console-pty "$UDID" cc.gfm.Newtonia > "$1" 2>&1 &
  GAME_PID=$!
  local waited=0
  until grep -q "Presence: In the Menu" "$1"; do
    [ "$waited" -ge 90 ] && break
    sleep 2; waited=$((waited + 2))
  done
  echo "menu after ${waited} s: $(grep -c 'Presence: In the Menu' "$1") line(s)"
  sleep 6
}
stop_game() {
  xcrun simctl terminate "$UDID" cc.gfm.Newtonia 2>/dev/null || true
  [ -n "$GAME_PID" ] && { kill "$GAME_PID" 2>/dev/null; wait "$GAME_PID" 2>/dev/null; }
  GAME_PID=
}
shot() {  # $1 = name
  SECONDS=0
  lim 150 xcrun simctl io "$UDID" screenshot "$OUT/$1.png" || true
  echo "screenshot $1 took ${SECONDS} s"
}
sizes() {  # $1 = log file
  echo "window lines in $1:"; grep -E "Window( resized)?: " "$1" || echo "  (none)"
}

# --- UI test bundle ----------------------------------------------------------
( cd "$HERE/ipad_window_uitest" && xcodegen generate --spec project.yml ) || true
SECONDS=0
lim 600 xcodebuild build-for-testing \
  -project "$HERE/ipad_window_uitest/IPadWindowCheck.xcodeproj" -scheme WindowTests \
  -destination "id=$UDID" -derivedDataPath "$DD" > "$OUT/uitest-build.log" 2>&1
echo "UI test build: exit $? after ${SECONDS} s"; tail -n 15 "$OUT/uitest-build.log"

uitest() {  # $1 = test method, $2 = tag, $3 = drag (optional)
  SECONDS=0
  TEST_RUNNER_SHOT_DIR="$OUT" TEST_RUNNER_SHOT_TAG="$2" TEST_RUNNER_DRAG="${3:-0.99,0.99,0.6,0.6}" \
    lim 400 xcodebuild test-without-building \
    -project "$HERE/ipad_window_uitest/IPadWindowCheck.xcodeproj" -scheme WindowTests \
    -destination "id=$UDID" -derivedDataPath "$DD" \
    -only-testing:"WindowTests/WindowTests/$1" > "$OUT/uitest-$2-$1.log" 2>&1
  echo "UI test $1 ($2): exit $? after ${SECONDS} s"
  grep -E "Test Case|error:|Executed|\*\* TEST" "$OUT/uitest-$2-$1.log" | tail -n 12
}

# --- phase A: as the simulator comes --------------------------------------
uitest testSettings A
launch_game "$OUT/A-game.log"
shot A-launch
uitest testDumpSpringboard A
uitest testDrag A-drag
sleep 4
shot A-after-drag
sizes "$OUT/A-game.log"
stop_game
tail -n 30 "$OUT/A-game.log"

# --- phase B: the old Stage Manager switch ----------------------------------
lim 30 xcrun simctl spawn "$UDID" defaults write com.apple.springboard SBChamoisWindowingEnabled -bool YES || true
xcrun simctl shutdown "$UDID"
boot || exit 1
launch_game "$OUT/B-game.log"
shot B-launch
uitest testDumpSpringboard B
uitest testDrag B-drag
sleep 4
shot B-after-drag
sizes "$OUT/B-game.log"
stop_game
launch_game "$OUT/B2-game.log"
shot B-relaunch
sizes "$OUT/B2-game.log"
stop_game

wait "$PROBE_PID" 2>/dev/null
echo "::group::probe keys"
cat "$OUT/probe-keys.txt"
echo "::endgroup::"
ls -la "$OUT"
