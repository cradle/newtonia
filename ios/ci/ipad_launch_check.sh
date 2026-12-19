#!/bin/bash
# iPad launch check for ios.yml: start the game on an iPad simulator on the
# selected Xcode's runtime and look at its window as the system resizes it.
#
# usage: ipad_launch_check.sh <Newtonia.app> <output dir>
#
# With the iOS 27 SDK UIRequiresFullScreen no longer keeps an app full
# screen on an iPad (Apple TN3192): the system puts the game in a window,
# which the player can resize or make full screen. SDL2 knew none of that
# before patches/sdl2-uikit-scene.patch. Five stages, each with a
# screenshot in the output dir and each checked by window_check.py (the
# game draws at its window's size, and fills it):
#
#   A  first launch, as the simulator opens the game (in a window)
#   B  the window resized by its handle while the game runs
#   C  a second launch into the resized window
#   D  the window made full screen while the game runs
#   E  a launch into the full screen window
#
# simctl has no command that moves a window, so a small UI test
# (ipad_window_uitest/) asks the home screen for the window's frame and
# drags its handle. The game itself is started with simctl: a UI test's own
# launch waits for the app to go idle, which a game never does.
set -u
APP=$1
OUT=$2
HERE=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
DD="$(dirname "$OUT")/ipad-uitest-dd"
PROJECT="$HERE/ipad_window_uitest/IPadWindowCheck.xcodeproj"
FAIL=0
fail() { echo "::error::iPad: $*"; FAIL=1; }

# Bounded commands: a job that runs into its timeout is cancelled and keeps
# no log of the step that was running.
lim() { perl -e 'alarm shift; exec @ARGV' "$@" </dev/null; }

SDK_VER=$(xcrun --sdk iphonesimulator --show-sdk-version)
xcrun simctl list devices available -j > "$OUT/devices.json"
PICK=$(python3 -c "
import json, sys
want = 'iOS-' + sys.argv[1].replace('.', '-')
ds = json.load(open(sys.argv[2]))['devices']
pads = [(rt, d) for rt, v in ds.items() for d in v if 'iPad' in d['name']]
pads.sort(key=lambda p: (not p[0].endswith(want), 'Pro 13' not in p[1]['name'], 'Pro' not in p[1]['name']))
if not pads:
    sys.exit('no available iPad simulator')
rt, d = pads[0]
print(d['udid'], rt.rsplit('.', 1)[-1], d['name'])
" "$SDK_VER" "$OUT/devices.json") || exit 1
UDID=${PICK%% *}
echo "simulator: $PICK (SDK $SDK_VER)"
trap 'xcrun simctl shutdown "$UDID" </dev/null >/dev/null 2>&1 || true' EXIT

# The UI test bundle builds while the simulator boots (about 2 min and
# 3.5 min on the xcode-27 image).
( cd "$HERE/ipad_window_uitest" && xcodegen generate --spec project.yml ) > "$OUT/uitest-build.log" 2>&1
lim 900 xcodebuild build-for-testing -project "$PROJECT" -scheme WindowTests \
  -destination "generic/platform=iOS Simulator" -derivedDataPath "$DD" >> "$OUT/uitest-build.log" 2>&1 &
BUILD_PID=$!

BOOT_LIMIT=360
SECONDS=0
if ! lim "$BOOT_LIMIT" xcrun simctl boot "$UDID" ||
   ! lim "$(( BOOT_LIMIT > SECONDS + 10 ? BOOT_LIMIT - SECONDS : 10 ))" xcrun simctl bootstatus "$UDID" -b; then
  echo "::error::simulator $PICK did not finish booting in ${BOOT_LIMIT} s (stopped after ${SECONDS} s)"
  xcrun simctl list devices
  exit 1
fi
date -u "+booted at %H:%M:%S (${SECONDS} s)"
xcrun simctl install "$UDID" "$APP"
if ! wait "$BUILD_PID"; then
  echo "::error::the UI test bundle did not build"
  tail -n 60 "$OUT/uitest-build.log"
  exit 1
fi
touch "$OUT/start.marker"

GAME_PID=
GAME_ID=cc.gfm.Newtonia
launch_game() {  # $1 = log file
  : > "$1"
  # NEWTONIA_TEST_FRAME_SLEEP_MS: see the menu check in ios.yml's selftest.
  env SIMCTL_CHILD_SDL_AUDIODRIVER=dummy SIMCTL_CHILD_NEWTONIA_TEST_FRAME_SLEEP_MS=200 \
    xcrun simctl launch --console-pty "$UDID" "$GAME_ID" > "$1" 2>&1 &
  GAME_PID=$!
  local waited=0
  until grep -q "Presence: In the Menu" "$1"; do
    [ "$waited" -ge 90 ] && break
    sleep 2; waited=$((waited + 2))
  done
  grep -q "Presence: In the Menu" "$1" || fail "the game did not reach its menu ($1)"
  sleep 4
}
stop_game() {
  xcrun simctl terminate "$UDID" "$GAME_ID" 2>/dev/null || true
  if [ -n "$GAME_PID" ]; then kill "$GAME_PID" 2>/dev/null; wait "$GAME_PID" 2>/dev/null; fi
  GAME_PID=
}
uitest() {  # $1 = test method  $2 = stage  $3 = drag "dx,dy" (testResize)
  local log="$OUT/uitest-$2-$1.log" try rc=1
  for try in 1 2; do
    SECONDS=0
    TEST_RUNNER_SHOT_DIR="$OUT" TEST_RUNNER_SHOT_TAG="$2" TEST_RUNNER_DRAG="${3:-0,0}" \
      TEST_RUNNER_APP_ID="${APP_ID:-$GAME_ID}" \
      lim 240 xcodebuild test-without-building -project "$PROJECT" -scheme WindowTests \
      -destination "id=$UDID" -derivedDataPath "$DD" \
      -only-testing:"WindowTests/WindowTests/$1" > "$log" 2>&1
    rc=$?
    echo "UI test $1 (stage $2): exit $rc after ${SECONDS} s"
    # 142: the alarm. The first test after a boot has been seen to say
    # nothing for minutes; a second try is cheaper than a red run.
    [ "$rc" = 142 ] || break
  done
  if [ "$rc" != 0 ]; then
    grep -E "error:|failed|XCTAssert|Executed" "$log" | tail -n 20
    fail "UI test $1 failed in stage $2"
  fi
}
check() {  # $1 = stage  $2 = game log  $3 = window|screen|""
  SECONDS=0
  lim 150 xcrun simctl io "$UDID" screenshot "$OUT/$1.png" || true
  echo "screenshot $1 took ${SECONDS} s"
  sips -s format bmp "$OUT/$1.png" --out "$OUT/$1.bmp" > /dev/null 2>&1
  python3 "$HERE/window_check.py" "$1" "$OUT/$1-frames.txt" "$2" "$OUT/$1.bmp" ${3:+"$3"} || FAIL=1
  rm -f "$OUT/$1.bmp"
  # Half size for the artifact: the wallpaper makes a 3.6 MB PNG.
  sips -Z 1400 "$OUT/$1.png" > /dev/null 2>&1 || true
}

echo "::group::A: first launch"
launch_game "$OUT/A-game.log"
uitest testFrames A-first-launch
check A-first-launch "$OUT/A-game.log" window
echo "::endgroup::"

echo "::group::B: resized while running"
uitest testResize B-resized "150,-400"
sleep 3
check B-resized "$OUT/A-game.log" window
cmp -s "$OUT/A-first-launch-frames.txt" "$OUT/B-resized-frames.txt" && fail "the resize handle did not move the window"
stop_game
echo "::endgroup::"

echo "::group::C: launched into the resized window"
launch_game "$OUT/C-game.log"
uitest testFrames C-window-launch
check C-window-launch "$OUT/C-game.log" window
echo "::endgroup::"

echo "::group::D: made full screen while running"
uitest testFullScreen D-full-screen
sleep 3
check D-full-screen "$OUT/C-game.log" screen
stop_game
echo "::endgroup::"

echo "::group::E: launched full screen"
launch_game "$OUT/E-game.log"
uitest testFrames E-full-screen-launch
check E-full-screen-launch "$OUT/E-game.log" screen
stop_game
echo "::endgroup::"

# Not part of the check, for comparison: how does the simulator open other
# apps, and the game without UIRequiresFullScreen?
KEEP=$FAIL
echo "::group::for comparison: the game without UIRequiresFullScreen"
GAME_ID=cc.gfm.Newtonia.nofs
rm -rf "$OUT/../Newtonia-nofs.app"
cp -R "$APP" "$OUT/../Newtonia-nofs.app"
/usr/libexec/PlistBuddy -c "Set :CFBundleIdentifier $GAME_ID" -c "Delete :UIRequiresFullScreen" "$OUT/../Newtonia-nofs.app/Info.plist"
xcrun simctl install "$UDID" "$OUT/../Newtonia-nofs.app"
launch_game "$OUT/Y-game.log"
uitest testFrames Y-no-requires-full-screen
check Y-no-requires-full-screen "$OUT/Y-game.log"
stop_game
GAME_ID=cc.gfm.Newtonia
echo "::endgroup::"
echo "::group::for comparison: an empty SwiftUI app, and Settings"
xcrun simctl install "$UDID" "$DD/Build/Products/Debug-iphonesimulator/Host.app" || true
xcrun simctl launch "$UDID" cc.gfm.ci.Host || true
sleep 6
APP_ID=cc.gfm.ci.Host uitest testFrames Z-empty-app
cat "$OUT/Z-empty-app-frames.txt" 2>/dev/null
xcrun simctl terminate "$UDID" cc.gfm.ci.Host || true
xcrun simctl launch "$UDID" com.apple.Preferences || true
sleep 6
APP_ID=com.apple.Preferences uitest testFrames Z-settings
cat "$OUT/Z-settings-frames.txt" 2>/dev/null
echo "::endgroup::"
FAIL=$KEEP

for log in "$OUT"/?-game.log; do
  echo "--- $log ---"; tail -n 25 "$log" | cut -c1-240
done
if find "$HOME/Library/Logs/DiagnosticReports" -name 'Newtonia*' -newer "$OUT/start.marker" 2>/dev/null | grep -q .; then
  fail "the game crashed"
  find "$HOME/Library/Logs/DiagnosticReports" -name 'Newtonia*' -newer "$OUT/start.marker" | head -n 1 | xargs head -n 80
fi
rm -f "$OUT/start.marker" "$OUT/devices.json"
[ "$FAIL" = 0 ] && echo "iPad launch check passed"
exit "$FAIL"
