# Testing Newtonia

Every test layer in the project, cheapest first. CLAUDE.md documents the
general headless-driver technique (Xvfb + xdotool + gdb); this file is the
inventory of what exists and how to run it.

## 1. Build gates

```sh
# Syntax-check one file without a full build (the pre-commit hook does this)
g++ -std=c++11 -fsyntax-only -I. -I/usr/include/SDL2 <file.cpp>

# Full builds — netplay is ON by default (needs ./build_netplay_deps.sh once);
# switching NETPLAY on/off needs a clean (objects don't mix)
make -j                                   # netplay build (the default)
make clean && make -j NETPLAY=0           # netless stub build
```

### Android install-referrer retry regression test (no SDK needed)

```sh
python3 test/unit/android_install_referrer.py
```

Requires Python 3 and Java 17. Runs the production referrer methods against
a fake Play service: a read exception or unavailable service leaves the next
launch retryable. A checked synchronous preference commit must succeed before
invite handoff; failed writes restore retryable in-memory state and deliver
nothing. The fake rejects a commit while the caller holds the preferences
monitor, guarding the pre-Oreo framework-writer deadlock. SDL's known broken
library/version state skips binding and delivery, leaving the referrer for a
healthy launch; readiness is checked again on a delayed callback. An unexpected
`UnsatisfiedLinkError` despite SDL reporting ready is still guarded after the
durable commit. Direct App Links share the readiness and JNI guards.
A recovered invite is delivered once across sequential
completed attempts; reads without a valid code and an unsupported service are
marked checked with `apply()`, avoiding a synchronous disk write when there is
no invite. Those paths may harmlessly re-read after a crash before the async
flush. The injected `SERVICE_DISCONNECTED` (-1) setup response is
defensive API-code coverage, not evidence that the SDK emits it through that
callback. The read-exception test covers connection loss during the read.
The preference fake separates memory from durable state and simulates a
restart after handoff; this checks ordering and failure handling, not Android
filesystem crash behavior. Commit-before-handoff deliberately favors avoiding
duplicate delivery: process death between the two can lose automatic joining,
and the player can re-tap the original App Link.
Checks connection cleanup and queued callbacks completing after a prior one
consumed the invite. Runs in `android.yml` after JDK setup; the full Android
build separately compiles the complete Activity. Callbacks execute on the
test thread, not through Android lifecycle events. This does not cover real
Activity recreation or races with App Link intents, and does not replace a
Play-delivered install-to-join check on a device.
**Click-age gate (#559)**: the retry has no natural end, so a code first read
weeks after install would still arrive; the callback drops one whose store
click (`getReferrerClickTimestampSeconds`, falling back to
`getInstallBeginTimestampSeconds` when the click is 0) is older than
`INVITE_MAX_AGE_SECONDS` = 24 h, the signalling worker's `ROOM_TTL_MS` from
room creation — the click postdates the room, so an older click names a room
that is certainly gone. A stale code takes the no-invite path (`apply()`, no
sync write, no retry, one code-free `Log.i` trace); unknown timestamps or a
clock that ran backwards never drop an invite. The fake `ReferrerDetails` is
stamped relative to the real clock for the callback scenarios, and the pure
`referrerFresh()` boundary is pinned to the second.

### STEAM_BUILD syntax gate (no SDK needed)

`STEAM_BUILD` code only compiles in the tag-triggered deploy-steam workflow,
so a typo in `steam_build.h` or its callers would otherwise surface at
release time. `test/steam_stub/` carries a minimal `steam/steam_api.h` with
signatures copied verbatim from the real SDK; syntax-check any file that
touches the Steam API against it:

```sh
g++ -std=c++11 -fsyntax-only -DSTEAM_BUILD -Itest/steam_stub -I. -I/usr/include/SDL2 \
    net_lobby.cpp menu.cpp steam_presence.cpp steam_invites.cpp steam_keyboard.cpp \
    steam_identity.cpp steam_identity_verify.cpp steam_input.cpp pad.cpp glut.cpp
```

`steam_input.cpp` is the Steam Input API pad backend (STEAMINPUT.md): it is
an empty TU outside `STEAM_BUILD`, so this gate is the ONLY compile of it
short of the deploy. The stub's `ISteamInput` carries every method it calls
and every `k_EInputActionOrigin_*` / `k_ESteamInputType_*` member its
origin table names — on an SDK bump re-check those NAMES against the real
`isteaminput.h` (a renamed enumerator fails the deploy build, not this
gate, if the stub is left stale).

When adding a Steamworks call: verify the signature against the SDK docs /
headers first, add it to the stub, then use it in game code. A Steamworks
METHOD that returns a struct or class (`GetAnalogActionData`,
`GetDigitalActionData`, `GetSteamID` …) must be called through the flat C
API in `steam/steam_api_flat.h` (stubbed beside `steam_api.h`): the Windows
build is MinGW and `steamclient64.dll` is MSVC, which pass a member
function's return buffer in different registers, so the C++ call crashes
inside Steam on Windows only — this gate and the Linux/macOS builds can't
see it (v1.70.0 crash with a controller connected, 2026-10-21).

### Right-stick camera regression (Linux)

`make NETPLAY=0 test-camera-stick` exercises the real GLShip input and camera
code without a window, replacing controller attachment and preference writes.
Checks seat isolation, zoom direction/repeat/clamping, neutral dead zone,
fixed-camera rotation, follow-mode isolation, pause release, and disconnect.
Run `python3 test/unit/steam_camera_layouts.py` to verify the Ship stick
groups and retained right-stick click in all bundled defaults. Linux CI runs
both tests, the pad action vocabulary test, and the Steam syntax gate.
Physical SDL/Steam controller feel and the controls-card layout need a manual
check: up/down zoom in/out; left/right rotate only in fixed-camera mode.

### Pad glyph vocabulary unit test (no SDL runtime needed)

The pure half of `pad_style.h` — the per-style button-label table and the
SDL-type / device-name / `NEWTONIA_PAD_STYLE` classifiers — is header-inline,
so the test links nothing:

```sh
g++ -std=c++11 -I. -I/usr/include/SDL2 test/unit/pad_style_test.cpp -o /tmp/pad_style_test && /tmp/pad_style_test
```

It pins the contract `Typer::draw_button` relies on (face buttons are the
only one-character labels, and the PlayStation shapes are control bytes)
and the name fallback's edge (`Wireless Controller` is the DualShock 4's
bare HID name, `Xbox Wireless Controller` is not a DualShock). The runtime
half — the per-pad cache behind the pad seam (`pad.cpp`) and the Steam
Input origin lookup — needs a real pad; `NEWTONIA_PAD_STYLE=ps5` forces the
vocabulary for a screenshot pass without one.

### Pad action vocabulary vs. the Steam Input manifest (no SDL runtime needed)

`pad.h`'s action table (one entry per In-Game Action, in its set, with the
SDL button the Steam backend synthesizes for it and the SDL path labels it
with) is pinned against `steam/game_actions_4536720.vdf`, which the game
reads by NAME at runtime — so a rename on either side fails here rather
than as an action that silently never fires:

```sh
g++ -std=c++11 -I. -I/usr/include/SDL2 test/unit/pad_actions_test.cpp -o /tmp/pad_actions_test && /tmp/pad_actions_test
```

Run from the repo root (it opens the manifest by relative path). It also
checks that digital actions within a set synthesize distinct SDL buttons,
that nothing in the manifest is unknown to the game, and the hard-coded
positions the consumers switch on (fire = A, confirm = A, pause = Start …).
The Steam side itself — action sets switching with the screen, origins
following a remap, hot-plug through `GetConnectedControllers` — is
field-verified through the library entry (STEAMINPUT.md §7 M2/M3 matrix,
`platform-builds` skill).

### Stats across a storage switch (Linux)

```sh
bash test/unit/stats_storage.sh
```

`Stats::storage_leaving(owner)` / `Stats::storage_changed(owner)` around a
move of the save location to another owner (cloud_sync.h): counters start
from the new owner's file, and a batch the outgoing owner's storage refused
is kept under that owner's name, never written into anyone else's file, and
added back and written when the storage is theirs again. The menu side is
`test/e2e/storage_switch.sh` (solo-replay shard), driven by
`NEWTONIA_TEST_ACCOUNT` + `NEWTONIA_TEST_ACCOUNT_DIR` (and
`NEWTONIA_TEST_ACCOUNT_TRIGGER`, a file whose appearance queues the
switch): REPLAYS offered only while the current owner has one, both
directions in one menu; a change of owner with REPLAYS open and a run
under the cursor — the list closes and the confirm that follows starts
nothing; then a switch that arrives with the stats write blocked and a
"New game?" question open — the question closes, nothing starts from the
outgoing owner's rows, the move does not wait, and the kept counters reach
their owner's file on the way back.

`test/e2e/save_hold.sh` (solo-replay shard) covers a port's menu hold
(`CloudSync::set_save_hold`): with `NEWTONIA_TEST_SAVE_HOLD` naming an
existing file, NEW GAME starts nothing; once the file is gone the same
press starts a game. A hold that begins under the "New game?" question
drops YES and keeps the save, and (netplay builds) an invite accepted
during the hold waits and opens the lobby once after it.

### Save write failure regression test (Linux)

```sh
bash test/unit/savegame.sh
```

Links the real save serializer (over `atomic_file.cpp`, the shared
checked-write primitive every pref-path data file goes through) with GNU
linker wrappers to inject open, write, close and replacement failures, plus
buffered writes to `/dev/full`.
For both solo and online saves it checks failure reporting, preservation of
the previous save, temporary-file cleanup, and successful replacement after
an interrupted attempt. Uses isolated temporary player data and runs in
`linux.yml`; only SDL2 development headers and its library are needed.

### Cloud save sync unit tests (Linux)

```sh
g++ -std=c++11 -Wall -I. test/unit/cloud_sync_merge_test.cpp -o /tmp/cloud_sync_merge_test && /tmp/cloud_sync_merge_test
bash test/unit/cloud_sync_core.sh
```

The first checks the merge rules and value formats in `cloud_sync_merge.h`
(high score max, stats max with the mask OR'd, newest save wins, the save
envelope, Android's one-value bundle). The second runs the shared driver
(`cloud_sync_core.cpp`) that both the iCloud and the Play Games backends
use, against a fake store and a scratch directory: a fresh install pulls
everything, two devices' progress merges both ways, a game over elsewhere
ends the run here, a failed delete retries, a foreign blob is never landed.
Both run in `linux.yml`. The platform halves (`ios_cloud_sync.mm`,
`android_cloud_sync.cpp` + `PlayGamesSaves.java`) only compile in the iOS
and Android CI and need a device to exercise.

### New-install touch layout defaults unit test (Linux)

```sh
bash test/unit/preferences.sh
```

Links the real `preferences.cpp` (over `atomic_file.cpp`; the mixer and
IDBFS seams stubbed) and drives `load_preferences()` against a fresh
`XDG_DATA_HOME` per case: an empty pref path is a NEW install (ONE HAND +
RIGHT, written to the INI on the spot so the choice survives the
stats/savegame files play creates next), while an INI without the keys —
or no INI beside any other game file, the never-changed-a-setting mobile
install — keeps the classic TWO HANDS + CENTRE and writes nothing; explicit
values win; an INI that exists but fails to READ (a `--wrap`'d `fopen`
returning EACCES) is never mistaken for a fresh install and is left
untouched; the peek mode the shot/video harnesses and the signal self-test
use never decides or writes. Runs in `linux.yml`.

### Web control analytics unit test

`node test/unit/control_analytics.cjs` (Node + a C++11 compiler; `CXX`
overrides `g++`) compiles the production GLGame, GLShip and StateManager
analytics methods against stub game/player state and the real KeyBinding type.
Checks successful pause/resume transitions and automatic/remote exclusions,
dead P1/live P2, dead or non-keyboard
seats, replay/spectate/roster/help/board exclusions, non-game states, remaps,
alternates and combined action masks. Also executes the production canvas
finger handlers: a held drag crossing zones counts once, a fresh finger counts
again, and both pause zones report completed pause/resume transitions but not
touches consumed by the controls card. The harness slices explicit, unique
begin/end markers; braces inside comments or strings do not delimit a test body.
Runs in web CI. State predicates, player lifetime and keyboard side effects
are fixtures; this is not a gameplay integration test.

```sh
node test/unit/web_analytics.cjs  # Node + tsc on PATH
```

Runs the production collector against a fake clock, input events, gamepad API,
and live-binding query. Covers batching, lifecycle flushes, readiness/failure
handling, keyboard repeats, ASCII/special-key separation, touch taps and hold
continuations, remaps, and gamepad sampling. Both web JavaScript tests compile
into a temporary directory when run standalone. In web CI they reuse the
preceding TypeScript step's output via `NEWTONIA_WEB_JS=web/main.js`.

### Invite seam unit test (no SDL needed)

```sh
g++ -std=c++11 -Wall -I. test/unit/invites_test.cpp invites.cpp -o /tmp/invites_test && /tmp/invites_test
```

The pending invite slot (`invites.cpp`): a code a game held and hands back
with `restore_held` never overwrites a newer acceptance, in either order, and
raises no window. Built a second time with `-DNEWTONIA_INVITES_BACKEND` and a
counting backend: init/set_joinable/clear_joinable/send_available/show_send
must all reach it. Runs in `linux.yml`.

### Stale update gate unit test (no SDL needed)

```sh
g++ -std=c++11 -Wall -I. test/unit/net_stale_gate_test.cpp -o /tmp/net_stale_gate_test && /tmp/net_stale_gate_test
```

Drives `NetStaleGate` (`net_stale_gate.h`), the rule a joiner uses to drop
host updates older than its estimate of the host clock: a backlog in a burst
is dropped until one is fresh and no item in the middle of it is taken; an
estimate that is itself wrong (every update the same amount behind, in step
with real time) is given up on after 30 drops whatever its size, including
when it sits under a draining backlog. Runs in `linux.yml`; the pairing
check is `test/e2e/joiner_stall.sh`.

### Leaderboard client account handling unit test

```sh
g++ -std=c++11 -Wall -I. -I/usr/include/SDL2 test/unit/board_proto_test.cpp net_board.cpp net_signal.cpp -o /tmp/board_proto_test && /tmp/board_proto_test
```

The leaderboard client's `top` request and row parser where they carry a
platform account (LEADERBOARD.md "Profile accounts"): a request without a
credential is byte for byte the plain one, the reader's identity is appended
and escaped when there is one, and a row's `account` is kept only when it is
up to 32 letters and digits (it reaches a platform call). Runs in
`linux.yml`; the worker's half is `board/test/profile_account_test.mjs` and
the two together are `test/e2e/board_profile.sh`.

### Platform name display unit test (no SDL needed)

```sh
g++ -std=c++11 -Wall -I. test/unit/platform_name_test.cpp net_identity.cpp net_policy.cpp -o /tmp/platform_name_test && /tmp/platform_name_test
```

The name helpers in `net_identity.cpp` when the platform names its own
players (`net_policy.h` `net_peer_platform_name`, through the default
backend's `NEWTONIA_NET_TEST_PLATFORM_NAMES` hook): a verified player with an
account draws under the platform's name on every helper and ahead of a name
the worker attested, a player without an account or on a platform nobody
attested keeps the role label, the stored identity is not written, and the
local badge takes the platform's name for this device's player. Runs in
`linux.yml`.

### Other platforms' names and badges unit test (no SDL needed)

```sh
g++ -std=c++11 -Wall -I. test/unit/foreign_names_test.cpp net_identity.cpp net_policy.cpp -o /tmp/foreign_names_test && /tmp/foreign_names_test hide && /tmp/foreign_names_test filter && /tmp/foreign_names_test off
```

The two display questions a platform backend may answer for players of
other platforms (`net_policy.h` `net_peer_name_shown` and
`net_platform_badge`, through the default backend's
`NEWTONIA_NET_TEST_FOREIGN_PLAYERS` hook, with the build standing in for a
console by `NEWTONIA_NET_TEST_PLATFORM=6`): no badge for another platform
while this one keeps its own; a held-back name draws the role label on
every helper; under `filter` a name appears once its check has answered and
a refused one never does; `off` draws what every build always drew; and
the stored identity is not written either way. Runs in `linux.yml`.

### Room members message unit test (no SDL needed)

```sh
g++ -std=c++11 -Wall -I. test/unit/room_members_test.cpp net_room_members.cpp -o /tmp/room_members_test && /tmp/room_members_test
```

Round-trips `MSG_ROOM_MEMBERS` (`net_protocol.h`): the host's list of the
other relay joiners seated with a client, which a joiner checks against the
worker's identity frames for them. Covers the writer's caps and the reader
refusing an over-long count, a truncated id and an empty id. Then
`NetRoomMembers` (`net_room_members.h`) against a stand-in policy: the
verdict over who is seated, undescribed members held while frames are
expected, each member reported admitted once, and a refused newcomer.
Also the trailing who-joined-after-you mask, `MSG_MEMBER_REFUSED`, and
the turn-away rule: a refused member who joined later is listed to turn
away and held, one who was there first refuses the room.
Runs in linux.yml.

### Android cloud-save launch hold across relaunches (Linux, JDK headers)

```sh
bash test/unit/android_cloud_sync.sh
```

Builds `android_cloud_sync.cpp` for the host with the Android defines
against a fake `JNIEnv` that plays `PlayGamesSaves`, and walks four
launches in one process: the hold is armed before each launch's pull is
asked for; a copy from the last launch (in flight at the quit) neither
releases the new hold nor lets it push; a failure from the last launch
(the resume pull that starts before native init) doesn't release it while
this launch's own failure does at once; and the five-second cap still
bounds a pull that never answers. Runs in linux.yml.

### Play Games saved-game scheduler across relaunches (Linux, JDK)

```sh
bash test/unit/play_games_saves.sh
```

Compiles the real `PlayGamesSaves.java` for the JVM against hand-written
stubs of the Android and Play Games classes it touches
(`test/unit/play_games_saves/stubs`), with its three natives redirected to
a recorder, and completes the sign-in and open tasks by hand. Each
scenario runs in a fresh JVM, since the class's statics surviving a
relaunch are the point: an ordinary launch shares one open; a relaunch
while the last launch's sign-in check is pending still gets a copy tagged
with its own launch; a relaunch while the last launch's open is in flight
gets its own attempt as soon as that open fails, instead of waiting for
the next resume; and a sign-in failure doesn't push the new launch onto
the retry timer. Runs in linux.yml.

### Mesh across a GL context restart (Linux, Xvfb)

```sh
bash test/unit/mesh_context.sh   # wraps itself in xvfb-run without a DISPLAY
```

Android re-enters `SDL_main` in the same process after a quit, so a static
`Mesh` can outlive its GL context. The test uploads a mesh in one SDL GL
context, shuts it down (`gles2_shutdown`) and opens a second, uploads a new
mesh there, re-uploads the old one and checks the new mesh's GPU buffer
still holds its own vertices. Before `Mesh::stale()` the old mesh wrote into
buffer names the new context had handed out again, which is how the car's
menu drew the animated copyright glyph in place of the high score
(2026-12-04). Runs in linux.yml.

### One-hand touch gesture layer unit test (Linux, no SDL runtime needed)

```sh
bash test/unit/touch_one_hand.sh
node test/unit/touch_one_hand_web.cjs  # Node + tsc on PATH
```

Links the real `touch_controls.cpp` against link-time stubs for the three
`StateManager` entry points it drives (recorded as an event log), the
`Preferences` global, the zoom-zone lookups and the safe inset, with
`SDL_GetTicks` `--wrap`ped to a fake clock so a 500 ms window is stepped in
one line. Each scenario runs the mobile entry points' loop (events, the
per-tick joystick apply, `touch_one_hand_tick`) and asserts the held
deflection (`touch_controls.h`): steer-lift-tap-tap-tap fires one shot per
tap and selects both joystick axes from the new tap location at the saved
base. Tapping the old nub preserves its direction; tapping a new location
updates it. All four diagonals, horizontal inputs and centre-to-neutral
are covered. Small tap wobble never steers, even outside the ship's deadzone.
Every steering-finger release immediately clears input,
including tap/fire-hold and long-press releases. The saved direction remains
available at 499 ms and expires at 500 ms after each release; long gaps
cannot leave an input active or restart stale steering. Quick changes immediately
before lift must remember the latest full deflection, including reversals. Sparse
motion, short new drags, centred/reversed axes, reset and gate drops exercise the
handoff. A 450 ms lift-to-tap gap resumes with the ring, joystick nub and action
buttons at the previous anchor. Taps, neutral releases and deliberate drags
keep that anchor through the 500 ms window; holding longer than 500 ms does
not move it. Only a new press after expiry relocates it. Intro-boundary clearing
is checked with released memory and a stationary resumed finger while
tap-to-start remains enabled. Second-finger taps and long presses are also
covered. Native tests
run in `linux.yml`.

The web test compiles the complete production TypeScript touch UI factory into a
temporary directory and executes them with a stub DOM and deterministic
clock. It checks resumed tap chains, long gaps, memory expiry after every release,
last-moment direction changes, horizontal input, centred/reversed axes,
sparse motion, fresh drags, cancellation without a shot, and gate drop under a held
finger. Page-hide and visibility events also clear active input and saved direction with the online
gameplay gate still open, release gesture ownership when touchcancel never
arrives, and cancel pending fire gestures. Action-button checks cover multiple
held fingers, key release on backgrounding, fresh presses after resume, and
late releases from cancelled fingers. Repositioning the resting joystick
preserves its held-input indicator. It runs in `web.yml`. Physical phone feel
needs an on-device check.

One-hand action buttons retain the joystick base for their entire hold and
for 1000 ms after release. Regression checks cover all three buttons, slow
trips to the action, long holds, return at 999 ms, expiry at 1000 ms, reset
and web cancellation, and restoration of the ordinary 500 ms steering window.

The one-hand Shield button toggles the selected shield on press and leaves it
active after lift; the next press turns it off, using the same engine state as
the long-press gesture. Its highlight follows that state. Regression checks
cover toggle on/off, engine resets, equipment changes under the finger, reset
after lift, the one-second joystick return, web multiple fingers/cancellation,
and unchanged two-hand hold-to-shield behavior.

`make NETPLAY=0 test-score-freeze` (Linux/GNU ld, same windowless entry) pins
the final-score freeze: a death with a life to spare freezes nothing, the last
death freezes the score against everything that resolves after the wreck
(shots in flight, mines, turrets, bounties), a co-op revive resumes scoring,
and a ship emptied without a last-life kill is frozen by the step that sees it
out. Linux CI runs it. GLGame re-applies the freeze each step and once more
before the game-over check (`GLGame::enforce_score_freezes`).

`make NETPLAY=0 test-shield-empty` (Linux/GNU ld, desktop dependencies) links
the real engine objects with a windowless test entry and dummy audio. Linux CI
runs the same target. It drains a held Shield, then verifies that one deliberate
press discards it, selects the next secondary or leaves none, never fires the fallback, and preserves the
last charge's remaining protection. It also covers inventory wraparound,
already-off empty Shields, nonempty toggles, and unchanged ordinary releases
(including empty Shields on pause/intro/input reset). It asserts `shield_active()`
through disposal and expiry, tests snapshot effect restoration and reset, and
checks host queued-press disposal without firing the fallback. The native and
web gesture suites verify that an empty-Shield button tap or long press sends
that deliberate press even while the Shield is toggled on. An integrated case
runs the real touch button through `StateManager`'s held-key filter into `Ship`:
toggle on, exhaust, tap to discard, then tap the replacement weapon. The empty
tap must release the existing key latch before pressing and leave it released
after disposal. This case reproduced the Android failure when only the press
was sent; separate gesture-event and inventory tests had missed the filter.

The same suites check the moving one-hand action cluster: relocation at a new
base, stable placement through drag/lift, correct button key down/up, freezing
while an action finger is held, and reset/resize recovery. Native geometry is
swept over a viewport grid in portrait, landscape, and square layouts for all
handedness settings, checking disjoint hit regions and clearance from the
stick, edges, zoom and pause. The web test runs the complete production DOM
factory and checks the button elements and their actual event handlers.

## 2. In-binary selftests (headless, no display needed beyond Xvfb)

```sh
# WebRTC loopback: two transports in-process, offer/answer, reliable +
# unreliable round trip. No relay needed. This is the gate every native
# deploy job runs.
NEWTONIA_NET_SELFTEST=1 SDL_AUDIODRIVER=dummy xvfb-run -a ./newtonia
# -> "NET SELFTEST PASS" and exit
# On the desktop entry point both hooks end by quitting the way a closed
# window does: what the test opened is left open, the transport library
# is shut down under it (net_shutdown), and only then is the verdict
# printed. A shutdown still running after 30 s prints "NET SELFTEST FAIL"
# and exits 1 (NETPLAY.md, 2026-12-21).

# Signal relay round trip: host+join sockets, room code, offer/answer
# relay against whatever NEWTONIA_SIGNAL_URL points at (default: the
# production worker; point it at a local wrangler dev to stay offline).
NEWTONIA_SIGNAL_SELFTEST=1 SDL_AUDIODRIVER=dummy xvfb-run -a ./newtonia
```

### WebSocket TLS verification gate (`test/tls/`)
Not an in-binary selftest — a standalone binary against the same
libdatachannel prefix the game links, run by `linux.yml` on every push:

```sh
./test/tls/run.sh                 # or: ./test/tls/run.sh /path/to/netplay-libs
# -> tls: PASS
```

It mints a throwaway CA, stands up a local TLS WebSocket server, and checks
the three outcomes the signalling/leaderboard sockets depend on
(LEADERBOARD.md S1): the correct CA connects, an **unrelated CA is refused**,
and `disableTlsVerification` still connects (the `NEWTONIA_NET_TLS_INSECURE`
escape hatch). The middle case is the one that matters — if it ever starts
connecting, the platform credential a submit puts on the wire is readable by
anyone on the path. Needs `openssl(1)` and a prefix built WITH
`patches/libdatachannel-ws-ca-cert.patch` (an unpatched one cannot compile
the gate, or the game).

### Per-platform TLS pass — three rows gated in CI, the rest manual
The gate above runs on Linux against **OpenSSL**. That is one of two TLS
backends, and it is the one with a system trust store to fall back on:

| build | TLS backend | trust source | verified |
|-------|-------------|--------------|----------|
| Linux, `make` on macOS | OpenSSL | system store **+** our bundle | ✅ `linux.yml` gate |
| `make osx` (universal — the SHIPPED mac build) | MbedTLS | our bundle ONLY | ✅ `macos-dev.yml` gate (was manual 2026-08-03) |
| Android | MbedTLS | our bundle ONLY | ✅ `android.yml` emulator gate (was a real phone 2026-08-16, a manual UI drive before that) |
| iOS | MbedTLS | our bundle ONLY | ✅ `ios.yml` gate (simulator) |
| Windows | OpenSSL | our bundle ONLY (OpenSSL cannot read the CryptoAPI store) | ✅ `windows.yml` gate (was manual 2026-08-04) |
| Xbox | MbedTLS | our bundle ONLY | ⬜ — `cradle/newtonia-xbox` owns console runtime work |

So on four of those rows the carried roots are the *whole* trust story, and
before LEADERBOARD.md S1 none of them had ever completed a VERIFIED
handshake — verification was off everywhere. CI proves each platform still
COMPILES (an unpatched libdatachannel fails on the unknown field), not that
a real handshake succeeds. **Three of those rows are now automated** (2026-08-16): `macos-dev.yml`
runs the signal selftest from inside the shipped universal bundle,
`windows.yml` runs it on the static exe, and `ios.yml` has run it on the
simulator since M3-4. All three retry 3× with a 20 s backoff, because a
Worker or egress blip is not a code regression (ios.yml, 2026-07-17).
They differ in two ways worth knowing:

- **Which relay.** All three hit the baked PRODUCTION URL. Beta looks
  tidier — no CI rooms in production's Durable Object state — but
  deploy-signal auto-redeploys beta from master on any `signal/**`
  change, so a beta regression would red these jobs on unrelated PRs and
  the retries cannot tell that from a broken CA bundle. One short-lived
  room per run, reclaimed by the relay's TTL, is the cheaper trade.
- **Whether a PASS is sufficient.** On the MbedTLS rows it is: they fail
  CLOSED, so a completed handshake proves the bundle wrote, parsed and
  verified. On Windows libdatachannel itself falls back to UNVERIFIED when
  no CA is supplied, so the game refuses to connect there without a bundle
  (`net_tls_ws_policy`, 2026-09-08) — a PASS now proves the bundle too, but
  `windows.yml` still greps for the `verifying server certificates against`
  line as the belt-and-braces tell. That grep needs `2>&1`: the PASS line is `std::cout` but the
  TLS line is `SDL_Log`, i.e. stderr. macOS cannot grep it at all — SDL
  routes through NSLog on Apple, which reaches a terminal, not a CI pipe.

What stays manual: **Xbox** (private repo). Android's row closed on
2026-08-16 — the emulator this paragraph once judged "not worth the boot
time" got wired in after all: `android.yml`'s `emulator-selftest` job runs
the signal selftest on an api-30 AVD (details below), so the row is
CI-gated like the rest. And note a green runner proves that runner's TLS
stack, not a player's machine — the gates catch a broken bundle, not a
broken device.

Run the manual pass once per platform after any change to
`net_ca_bundle.cpp`, `net_tls.cpp`, the patch, or a libdatachannel bump:

**Desktop** (`make`, `make osx`, the MSYS2 Windows build) — the hooks live
in `glut.cpp` here, and every NATIVE netplay platform now has its own
copy (iOS in `ios_main.mm`, Android in `android_main.cpp`, Xbox in
`xbox_main.cpp`), all printing the same verdict strings. Web is the
exception by design: it ships netplay unconditionally but has no entry
point to hang a hook on, and its `nwtest_*` exports (net_transport_web.cpp)
serve the same purpose from the browser side:

```sh
./build_netplay_deps.sh            # MUST be re-run: an old prefix has no
                                   # caCertificatePemFile and won't compile
make                               # or: make osx   /   MSYS2 make -j8
NEWTONIA_SIGNAL_SELFTEST=1 SDL_AUDIODRIVER=dummy ./newtonia
```

**iOS HAS the selftests** (`ios_main.mm`, under `NEWTONIA_NET_RTC`) — and
because each ends in `exit(ok ? 0 : 1)`, the process exit status IS the
verdict, so this works even when no log line reaches you:

```sh
xcrun devicectl list devices                    # grab the identifier
xcrun devicectl device process launch --console --terminate-existing \
  --environment-variables '{"NEWTONIA_SIGNAL_SELFTEST":"1"}' \
  --device <DEV> cc.gfm.Newtonia
#   -> devicectl reports the termination status: 0 = PASS, 1 = FAIL
```

(CI drives the same hooks on the SIMULATOR through `SIMCTL_CHILD_*` env
vars instead — see `ios.yml`.)

**Android HAS the selftests** (2026-08-16, `android_main.cpp` under
`NEWTONIA_NET_RTC`), and the SIGNAL one is now **CI-gated on an emulator** —
`android.yml`'s `emulator-selftest` job installs the debug APK on an
api-30 x86_64 AVD and runs `android/emulator_selftest.sh`, which is the
recipe below with retries, turning the log line into an exit status. That
script takes a real phone just as happily (`adb devices`), and
`SELFTEST=NEWTONIA_NET_SELFTEST` picks the loopback hook instead. The
emulator needs `/dev/kvm`, which exists on `ubuntu-latest` but is root-only
until the udev rule in the job opens it up.

The SIGNAL recipe below is device-verified on a real
phone; the loopback variant is compile-verified only, so treat its
multi-minute warning as a prediction from the code rather than something
anyone has sat through — reached like every other `NEWTONIA_*` var here, as
intent extras that `NewtoniaActivity.applyEnvExtras` `Os.setenv`s before
native start. The verdict is the LOG LINE, not the exit status: an app's
exit code does not reach `adb`. The strings match the desktop and iOS
hooks exactly, so one grep covers every platform.

```sh
make android-install
adb logcat -c
adb shell am start -S -n org.newtonia/.NewtoniaActivity \
    --es NEWTONIA_SIGNAL_SELFTEST 1
# `timeout`, because a streaming logcat never returns. Raise it for the
# loopback hook.
timeout 60 adb logcat -s SDL/APP | grep -iE "selftest|net: tls"
#   -> "SIGNAL SELFTEST PASS" and the app exits, in ~20 s.
#      NEWTONIA_NET_SELFTEST=1 runs the TLS-free loopback the same way,
#      but budget MINUTES for a bad one: it retries 3x and each attempt
#      waits up to 30 s per side. The screen stays black throughout —
#      the hooks run before the window and the event loop — and backing
#      out mid-test ANRs, because SDLActivity.onDestroy joins the SDL
#      thread from the UI thread and that thread is inside the test. Let
#      it finish. Case-insensitive on
#      purpose: the verdict is upper-case but the REASON for a failure
#      ("net_signal_selftest: error - rate-limited", "... timed out
#      after N ms") is lower-case, and that line is the difference
#      between a throttled relay and a broken CA bundle.
```

**The app closes itself** when the test finishes (device-confirmed
2026-08-16): `SDL_Quit()` and a plain `return` from `SDL_main`, which on
Android ends the Activity rather than the process — SDL's
`nativeRunMain` deliberately does not `exit()`, which is why the hook
returns here where iOS's exits.

**Re-arming: tested, does not happen.** A hook that stayed armed would
re-run the selftest on the next launch and close the app instead of
starting the game, so this was chased down rather than assumed.
Device-tested 2026-08-16, both routes: `am start` with the option and
then again without it, and — the case that could in principle have
replayed the task's retained intent — `am start` with the option followed
by a relaunch from RECENTS. Both start the game normally.

The native side clears both vars as it reads them, which covers a cached
process re-entering `SDL_main`; belt and braces after the above, and kept
because it costs nothing. No force-stop is needed.

Driving the real feature still works and is worth doing when you have the
device in your hand anyway — a room code cannot appear unless the WSS
handshake to the production worker completed, and it exercises the UI the
selftest skips:

```sh
adb logcat -c && adb logcat -s SDL/APP | grep -E "net: tls|net: signal"
#   ...then on the device: ONLINE -> HOST, and watch for a room code.
#   LEADERBOARD exercises the board socket the same way.
```

Note either way that `net_tls_log_state()` fires on the FIRST SOCKET, not at
startup: launching the app and filtering for `net:` shows nothing until you
actually reach ONLINE or LEADERBOARD.

**iOS needs the unified log, NOT a stdout stream.** SDL routes its log
through NSLog on Apple and is explicitly excluded from the `fprintf(stderr)`
fallback (`SDL_log.c` — the `__APPLE__ && (COCOA || UIKIT)` branch returns,
and the stdio block excludes the same condition), so
`devicectl … process launch --console` shows nothing. On macOS the lines
appear in a terminal only because NSLog falls back to stderr when one is
attached; a phone has none. Use Console.app (select the device in the
sidebar, filter `net:`) or:

```sh
brew install libimobiledevice
idevicesyslog | grep "net:"        # -u <udid> if several devices are attached
```

(`log stream --device` is gone from recent macOS — the `log` command no
longer talks to attached devices at all. If the Android tag filter comes up
empty, `adb logcat | grep "net:"` — the tag varies, see §5.)

Two things to confirm either way:
1. **The log line** — `net: tls - verifying server certificates against
   <path>`, emitted once by the first socket that opens. Anything else is a
   finding: `no CA bundle on disk` means the write failed (fatal on the
   MbedTLS rows above; on Windows the connect is REFUSED, `net_tls_ws_policy`,
   since libdatachannel would otherwise go unverified), and `VERIFICATION
   DISABLED` means `NEWTONIA_NET_TLS_INSECURE` leaked into the environment.
2. **The connection actually completes** — a selftest PASS on desktop, a
   room code (or board rows) on mobile. Either way it is a real round trip
   against the production worker, exercising the actual Cloudflare chain
   through that platform's TLS stack; a verification failure shows up as a
   socket that never opens.

What a failure means, by platform: on MbedTLS builds the handshake fails
CLOSED (no online play at all — loud); on Windows libdatachannel would fall
back to unverified when no CA is supplied, so since 2026-09-08 the game
refuses the connect there instead (`net_tls_ws_policy`) — also loud, with a
`REFUSING to connect` log line beside the `no CA bundle` one. MbedTLS is also the likelier place
for a surprise: it parses the bundle itself, and `mbedtls_x509_crt_parse_file`
SKIPS certificates it dislikes rather than failing (libdatachannel throws
only on a negative return), so a root could go missing with no error at all.

Why those ✅s settle the trust material: `VerifiedTlsTransport` sets
`MBEDTLS_SSL_VERIFY_REQUIRED` against our chain ALONE, so on an MbedTLS
build a handshake that completes at all proves the bundle wrote, MbedTLS
parsed it, and Cloudflare's real chain verified against the carried roots.
That has now happened on THREE MbedTLS platforms and three toolchains —
macOS universal (`SIGNAL SELFTEST PASS`, 2026-08-03), Android (bundle at
`/data/data/org.newtonia/files/cacert.pem`, exact expected size, then a
room code, 2026-08-04) and iOS (selftest against the production relay,
room `H8T7L`, 2026-08-04) — which retires the failure this section warns
about, a root silently skipped at parse time.

Windows was the one that mattered most and is also done (2026-08-04: bundle
at `C:\Users\…\AppData\Roaming\cc.gfm\newtonia\cacert.pem`, room
`Y8JZP`, `SIGNAL SELFTEST PASS`). It is the only platform upstream
libdatachannel refuses to verify on at all, so that run is the field proof
of the patch's SECOND hunk — and the proof is two-sided: the game compiles
only if `caCertificatePemFile` exists, and `git apply` is atomic, so a
Windows build that exists at all carries the `#ifdef _WIN32` relaxation too.
It is also the one row where the LIBRARY falls back to UNVERIFIED rather
than failing closed — the game refuses the connect itself on that path
(`net_tls_ws_policy`) — which is why the log line is still the thing to
re-check there after any libdatachannel bump: a regression in the patch's
second hunk would look exactly like success.

Xbox shares the MbedTLS trust path proven three times above, and console
runtime work belongs to the private repo (CLAUDE.md) — the canaries here
only prove it still compiles.

The deploy jobs gate on `NEWTONIA_NET_SELFTEST` — an in-process loopback
that involves no TLS whatever — and that is deliberate: pointing a RELEASE
build at a live relay makes shipping depend on the Worker being reachable.
The DEV workflows carry the signal selftest instead (macos-dev, windows,
ios above), so a break lands on the PR that caused it. One wrinkle:
`macos-dev.yml` also triggers on `v*.*.*` and is the only producer of the
notarized macOS artifact, so its gate SKIPS on tag builds — otherwise a
Worker blip would cost a release, which is the very thing keeping the
selftest out of the deploy jobs. The tag's tree is a master commit the
gate already passed. `windows.yml` needs no such guard (no tag trigger),
though its gate still runs after the artifact upload so a blip cannot
discard a good exe.

## 3. Signal worker tests (node, no game build)

The worker (`signal/`) has its own tests — see `signal/README.md`:

```sh
cd signal
npx wrangler dev --local --port 8787 &   # local relay (also used by the e2e drivers)
# If `wrangler@latest` (4.x) aborts with a workerd SQLite error
# ("table _cf_ALARM has 3 columns but 2 values"), its bundled runtime
# mismatches the persisted Durable Object state: clear it and pin an older
# wrangler — `rm -rf .wrangler && npx wrangler@3.114.1 dev --local --port 8787`
# (warns it caps the compat date to 2025-03-10; harmless for these tests).
node test/reclaim_test.js                # M3-1 protocol: token + grace + reclaim,
                                         #   incl. abrupt-drop reclaim past a stale
                                         #   host socket (ghost eviction)
node test/rate_key_test.mjs              # rate_key /64-collapse unit test
node test/pv_replay_test.mjs             # stored-offer replay keeps the version stamp
node test/steam_verify_test.mjs          # V1 Steam verifier, mocked Valve (unit)
node test/play_games_verify_test.mjs     # V2 Play Games verifier, mocked Google (unit)
node test/game_center_verify_test.mjs    # V3 Game Center verifier, real RSA + synthetic
                                         #   Apple cert, mocked fetch (unit)
node test/game_center_workerd_test.mjs   # V3 Game Center verifier inside real workerd
                                         #   (wrangler dev --local at 2026-06-01 compat):
                                         #   real globalThis.fetch(redirect:"manual") +
                                         #   16 KB ReadableStream cap against local HTTP
node test/xbox_verify_test.mjs           # V4 Xbox verifier via PlayFab LoginWithXbox, mocked (unit)
node test/room_unit_test.mjs             # Room DO: alarm deadlines, frame bounds/budget,
                                         #   verify bound to the room generation, host-reported
                                         #   seats + W-02 seat-bound rejoin tokens (free=0
                                         #   refuses fresh + unauthenticated ?rejoin=1, valid
                                         #   token + chained retry exempt, also on a second
                                         #   drop with a lost attempt and across a host
                                         #   reclaim, grace TURN gate,
                                         #   kick revocation, legacy/mixed degrade) (unit)
node test/relay_privacy_test.mjs         # ro=1 pairings: only relay candidates and stripped
                                         #   SDPs cross, both ways (unit, no wrangler)
node test/frame_bounds_test.mjs          # the same bounds on workerd's sockets: allowlisted
                                         #   offer/answer rebuild, mid cap, oversized frame
                                         #   dropped (socket stays open), count + byte
                                         #   floods close 1008 with the peer untouched —
                                         #   the flood checks WAIT for the close (8 s cap,
                                         #   inside the 10 s window), never a fixed sleep:
                                         #   a starved runner failed all three on a fixed
                                         #   1.5 s (deploy-signal run 50, 2026-09-09)
node test/reclaim_chain_test.mjs         # reclaim CHAIN: H2 takes over, drops while H1 may
                                         #   still be closing -> grace, H3 reclaims, relay
                                         #   intact; a deliberate close still ends the room
# The identity protocol test needs the FAKE_VERIFY dev flag set on the relay:
#   npx wrangler dev --local --port 8787 --var FAKE_VERIFY:1
node test/identity_test.js               # V0 identity attest/broadcast/replay
node test/identity_xbox_test.mjs         # Xbox user ids between Xbox players only
node test/identity_xbox_joiners_test.mjs # joiner identities to Xbox-verified joiners
                                         #   (3-4 player block lists), nobody else
node test/room_lookup_test.mjs           # a seated Xbox joiner looks the room's joiners
                                         #   up (closed sockets too); invisible to the
                                         #   room, pending ones re-asked, Xbox askers only
```

Note on the Limiter: `wrangler dev --local` has no `CF-Connecting-IP`, so every
socket shares the rate-limit key `local` (HOST_LIMIT 10 / 10 min). Repeated
host-creates across many test runs can trip it (`[lobby] manual fallback:
rate-limited` in a game log) — `rm -rf signal/.wrangler` resets the persisted
Limiter DO between heavy runs. That persisted state is also SHARED by every
`wrangler dev --local` launched from `signal/`, so the e2e drivers that
self-host their own relay (`nseat_ban_token`, `nseat_anon`, `nseat_kick`,
`lan_anon`, `identity_attested`, `identity_tick`) each pass `--persist-to` a
private `mktemp` dir: without it their relay's Limiter loaded the shard
relay's host-create count and refused the driver's first host as
rate-limited, with the shard relay logging `SQLITE_BUSY` from the shared
database (CI, 2026-09-15). `leaderboard.sh`'s board workers already did this.

Private-relay startup also has a dependency-free regression harness:
`python3 test/unit/e2e_relay_startup.py` (also run by `linux.yml`). It runs
each driver with fake relay commands, checking that a missing game binary
or failed `mktemp` exits before starting a relay. Load `lib.sh`
before launching the worker: its executable check must happen first, and
its `kill_tree` helper must be available to the EXIT trap. The old ordering
could leave worker children alive after a missing-binary failure, then
delete their private storage. This harness covers preflight failures;
the full drivers still cover real Wrangler startup and gameplay.

`SIGNAL_WS=wss://... node test/pv_replay_test.mjs` points a test at another
relay (e.g. production after a worker deploy).

The **leaderboard worker** (`board/`, LEADERBOARD.md) mirrors the pattern —
see `board/README.md`:

```sh
cd board
node test/validate_test.mjs        # .nrp header/record-framing validation (unit)
node test/identity_gate_test.mjs   # attestation admission gate (unit)
node test/retention_test.mjs       # retention cron + snapshot publish (real SQLite via test/d1_sqlite.mjs)
node test/snapshot_guard_test.mjs  # site snapshot single-flight / backoff / watermark
node test/submit_race_test.mjs     # same-run upload race: row/blob consistency (unit)
node test/submit_storage_test.mjs  # submission storage ownership on real SQLite: racing uploads, commit-safe cleanup
node test/budget_test.mjs          # per-IP limiter fail-closed + per-connection budgets
node test/profile_account_test.mjs # a row's platform account (Xbox): stored at submit, sent only to a reader verified on that platform, backfilled for older rows
# (the three SQL-driven units run the worker's real statements on node:sqlite —
#  Node 22.13+; the ExperimentalWarning it prints is expected)
# Protocol test against the real worker under miniflare (local D1/R2):
npx wrangler@4 dev --local --port 8788 --var FAKE_VERIFY:1 --var SUBMIT_LIMIT:100 &
node test/board_test.mjs           # submit/supersede/dedup/fetch round-trip
# Site read endpoints + the retention DEMOTE pass, one boot (production
# season whitelist; --test-scheduled exposes /__scheduled for the cron):
npx wrangler@4 dev --local --test-scheduled --port 8790 --persist-to .wrangler-site \
    --var FAKE_VERIFY:1 --var SUBMIT_LIMIT:250 --var CONN_LIMIT:500 &
node test/site_test.mjs            # snapshot build/staleness/cron refresh, replay GET
node test/demote_test.mjs          # 102 accounts fill one board; the cron strips the two
                                   #   rows past the top 100 (WS no-replay, site 404) and
                                   #   deletes their objects (bucket listed via wrangler's
                                   #   local explorer API), keeps ranks 1..100 and their
                                   #   objects, republishes with rev advanced
```

Both suites gate `deploy-board.yml`. `SUBMIT_LIMIT`/`CONN_LIMIT` widen the
per-IP windows for the tests' bursts; like `FAKE_VERIFY`, never set them in
production.

`board/test/manual_resubmit.mjs` is a hand tool, not a gate: it submits ONE
run repeatedly at scores you choose (default 500 → 300 → 700; a real `.nrp`
path patches the score into a copy of its header) and prints the reply, the
site snapshot's revision + rows and the bucket's object keys after each step,
so the worker-side resubmission rules (LEADERBOARD.md "Workers review
2026-09-08": a lower score refused before any write, a higher one placed under
a fresh key with the old object deleted and the snapshot current on the next
view) can be watched directly — the game client never produces a lower
resubmission itself. Same `wrangler dev --local` boot as above, port 8788
(`BOARD_PORT`), `BOARD_NAME=OTHER` for a cross-account collision.

## 4. End-to-end drivers (`test/e2e/`)

The [join-link coverage and manual checklist](test/JOIN_LINK_TESTING.md)
maps the September 2026 field scenarios to native, Java and browser tests.
`test/e2e/join_link_scenarios.sh` runs the native contracts on a dedicated
Xvfb display; the `join-links` CI shard runs it with a local relay.

Two-instance gameplay regressions under Xvfb: real windows, real input via
xdotool, real relay, assertions greped from `NEWTONIA_NET_DEBUG=1` logs.

```sh
sudo apt-get install -y xvfb xdotool x11-apps imagemagick   # once
cd signal && npx wrangler dev --local --port 8787 &         # relay
make clean && make -j                                       # netplay build (default)

test/e2e/room.sh     # connect via room code, 3 level skips, both fire 8s
test/e2e/nseat_pause.sh # shared pause/resume from every seat, including clients;
                     # checks all bystanders and no echoed transitions (SEATS=3|4)
test/e2e/lan.sh      # LAN play, NO relay: dead signal URL -> host beacons +
                     # manual fallback, joiner discovers on CodeEntry
                     # (loopback beacon), arrow-selects, blob exchange over
                     # TCP, host-candidate session to bootstrap. Uses a
                     # private NEWTONIA_LAN_PORT so parallel runs (or a
                     # real session) don't cross-beacon.
test/e2e/lan_hidden.sh # LAN-visibility opt-out: preseeds lan_visible=0 in the
                     # run's INI, drives the same host/join flow as lan.sh, and
                     # asserts the host NEVER beacons ("lan announce up" absent)
                     # and the joiner discovers nothing ("lan host found"
                     # absent) - the host still reaches the manual fallback, so
                     # the missing beacon is the pref, not a stalled flow.
test/e2e/no_manual_codes.sh # A build without the manual copy and paste codes
                     # (NEWTONIA_NO_MANUAL_CODES; the driver sets its run-time
                     # twin NEWTONIA_NET_TEST_NO_MANUAL_CODES=1): with the relay
                     # on a dead port HOST lands on the failure screen ("host
                     # failed", never "manual fallback"), TRY AGAIN brings back
                     # a chooser that can HOST again, and Esc reaches the menu
                     # (a new "Presence: In the Menu"). While the failure screen
                     # is up a second no-codes instance on the JOIN screen finds
                     # no LAN host (the door opened at the commit is shut) and
                     # never acts on a manual invite on the clipboard. Two
                     # ordinary instances are the controls: a host in the manual
                     # fallback, whose beacon that joiner does find and whose
                     # invite is on the clipboard, and a joiner that reads it.
test/e2e/room_expired.sh # The room server ends a room that exists ({t:"err",
                     # reason:"expired"}, its age limit): the host logs "room
                     # <code> lost (expired)" and shows THE ROOM WAS LOST,
                     # never the manual codes and, without them, never the
                     # could-not-reach screen. A stand-in server
                     # (fake_expiring_relay.mjs, needs node) plays the room
                     # server; the host runs once as each kind of build. The
                     # lost room's LAN door shuts with it: a joiner on the
                     # JOIN screen finds no LAN host while the first host
                     # sits on that screen, then does find a control host
                     # (dead relay, manual fallback), so its browse was live.
test/e2e/lan_anon.sh # ALLOW ANONYMOUS NO closes the LAN door COMPLETELY (a
                     # LAN peer can never be attested; the old exemption let a
                     # banned pilot rename and re-enter over the couch path —
                     # field, 2026-08-30). Self-hosts a PLAIN relay (:8793, the
                     # toggle lives in the waiting room; no attestation
                     # involved). Preseeded NO -> no "lan announce up" at the
                     # HOST commit; flip to YES -> the door opens; flip back ->
                     # "lan door closed (anonymous players disabled)" and no
                     # further announce.
test/e2e/lanclip.sh  # the LAN-vs-clipboard race (one-box mac field bug): host
                     # reaches the manual fallback FIRST so its INVITE blob is
                     # on the shared clipboard when the joiner opens CodeEntry;
                     # asserts the auto blob pickup is HELD ("invite blob on
                     # clipboard held"), the LAN row appears, and the join runs
                     # over the LAN door anyway.
test/e2e/lankeep.sh  # LAN door + LIVE relay (needs the local wrangler +
                     # xclip): the room stays open when the LAN door wins
                     # the pairing - clears the clipboard to beat the code
                     # auto-join, pairs via the LAN row, then asserts BOTH
                     # rejoin doors open on peer loss and a re-pair lands.
test/e2e/lanrejoin.sh # LAN mid-game rejoin, both directions, no relay:
                     # SIGKILL the LAN joiner -> host reopens the LAN door
                     # (re-beacon + pause) and a NEW instance re-pairs in;
                     # then SIGKILL the host -> the client auto-browses for
                     # the host NAME and re-pairs into a freshly launched
                     # host's game (2nd bootstrap).
test/e2e/lanrename.sh # LAN rejoin vs a RENAMED host (NEWTONIA_DEVICE_NAME
                     # override): the client browses for the old name, a
                     # fresh host beacons a different one -> auto-rejoin
                     # must NOT fire, the rejoin wait screen lists the
                     # live rows, and a manual Down+Enter joins it.
test/e2e/byecard.sh  # terminal disconnect card answers like a menu, no relay:
                     # host leaves to the menu (a deliberate BYE, so the
                     # joiner has nothing to rejoin) -> the joiner's card
                     # must survive movement keys (it used to take ANY key
                     # as "exit") and leave only on confirm.
test/e2e/rejoin.sh   # SIGKILL joiner mid-game -> auto-pause -> rejoin -> resume
test/e2e/rejoin_auth.sh # W-02 rejoin token + host live-RX PeerJoin guard:
                     # (1) token-aware 2P room refuses bare/forged ?rejoin=1
                     #     with room-full while SIGSTOP/SIGCONT auto-rejoin
                     #     succeeds via its seat-bound token;
                     # (2) mixed room (NEWTONIA_NET_TEST_NO_REJOIN_TOKEN=1)
                     #     exercises the host's live-RX PeerJoin guard both
                     #     running and paused, then SIGKILLs the paused peer
                     #     and verifies fast-loss fires past 1400 ms.
test/e2e/dropped_rejoin.sh # A dropped player who enters the room code by
                     # hand is rejoining. Round "freeze": the host is
                     # stopped (SIGSTOP) with its relay socket open, so
                     # the relay keeps its last seat count and refuses a
                     # stranger's knock "room-full"; the joiner's
                     # automatic rejoin gives up; an invite to the room
                     # arrives (NEWTONIA_TEST_INVITE_FILE) and times out
                     # on the absent host, which must not cost the seat;
                     # the same code typed at JOIN must be taken by the
                     # relay and land back in the same game once the host
                     # runs again. Then the joiner leaves on purpose, and
                     # the next join of that code is an ordinary one.
test/e2e/dropped_rejoin_reclaim.sh # the same with ROUND=reclaim: the host's
                     # relay socket is cut while it is stopped (a TCP
                     # proxy in front of the relay), so the host returns
                     # on a new socket and reclaims the room with the
                     # joiner already waiting in it.
test/e2e/dropped_rejoin_lobby.sh # ROUND=lobby, the waiting room: a full
                     # three-seat room that has not started, the host
                     # stopped, and the relay out of the joiner's reach
                     # (the proxy, cut), so no reconnect try is answered.
                     # The joiner backs out of the reconnect; with the
                     # relay back, the code entered again must knock as
                     # the seat (a stranger's is refused "room-full") and
                     # be seated once the host runs again.
test/e2e/dropped_rejoin_retry.sh # ROUND=retry (needs xclip): tries that
                     # fail for a passing reason keep the seat. A four-seat
                     # waiting room, the host stopped, the joiner backed
                     # out; host and joiner share the preferences file, so
                     # the code is also "the last room hosted from here".
                     # (1) The code on the clipboard is joined by itself,
                     # as a rejoin, and is still waiting after 12 s (an
                     # own-old-room probe gives up after 8). (2) Three
                     # held joiner sockets fill the relay's per-room
                     # limit: the typed code is refused "room-full"; with
                     # them gone the code typed again still knocks as a
                     # rejoin and is seated when the host runs. (3) The
                     # host stops again: the code, put on the clipboard's
                     # dead list by that refusal and taken off by the
                     # seating, is joined from the clipboard once more.
test/e2e/dropped_rejoin_refused.sh # ROUND=refused: a refusal that will
                     # not change ends the seat. The host (hook
                     # NEWTONIA_NET_TEST_PEER_VERDICT=rejoin-wait) turns
                     # the dropped joiner's automatic rejoin away inside
                     # the handshake; the code is then not taken from the
                     # clipboard, and typed by hand it is an ordinary
                     # join, not the old seat's rejoin.
test/e2e/rejoinexit.sh # the auto-rejoin wait screen answers like a menu:
                     # SIGKILL the HOST -> joiner's rejoin lobby -> its
                     # cursored BACK TO MENU row leaves on Enter (round 1)
                     # and Esc (round 2), and a fire key held through the
                     # disconnect releases into the lobby WITHOUT exiting
                     # (round 3 — space is a confirm key; only a press the
                     # lobby saw may confirm); per-round fresh prefs.
test/e2e/hostresume.sh # host process-death resume: SIGKILL the HOST mid-game,
                     # relaunch within the reclaim grace, drive the menu's
                     # RESUME HOSTING row -> room reclaimed, client auto-rejoin
                     # reconnects, generation survives via the online save;
                     # then the RECLAIM CHAIN: SIGKILL the resumed host the
                     # moment its reclaim is confirmed and resume a THIRD
                     # instance on the same ticket -> reclaimed + rejoined
                     # again (the relay used to refuse the second reclaim
                     # while the superseded socket was still closing —
                     # Workers review 2026-09-08; the race itself is pinned
                     # by signal/test/reclaim_chain_test.mjs, this proves the
                     # chain end to end on a real relay); also guards the
                     # paused-unpause RX-watchdog fix and asserts quit-to-menu
                     # deletes the ticket + online save. Per-instance
                     # XDG_DATA_HOME (the relaunched host must find ITS
                     # ticket; the joiner must never see one). Point
                     # NEWTONIA_SIGNAL_URL at the beta relay to run the chain
                     # against real Durable Objects.
test/e2e/impacts.sh  # gen-3 spin-and-fire: joiner detects cosmetic impacts locally
test/e2e/ownroom.sh  # shared-prefs auto-join probe (mac host+client on one box)
test/e2e/mismatch.sh # fake pv-less old host (node) -> instant VERSION MISMATCH
test/e2e/hiccup.sh   # transport dies under live processes -> auto-pause -> AUTO-rejoin
test/e2e/joiner_stall.sh # a joiner's main thread stalls 2.2 s (NEWTONIA_TEST_STALL_MS,
                        # glut.cpp): SIGUSR2 stalls where the event pump runs
                        # and no update may be dropped afterwards; SIGUSR1
                        # stalls after the tick's clock read, which leaves the
                        # host clock estimate a stall ahead, and the stale
                        # gate must re-anchor within 30 drops
test/e2e/hostsuspend.sh # console suspend/resume of the HOST on the desktop build:
                        # NEWTONIA_NET_TEST_SUSPEND=1 makes SIGUSR1 run the
                        # console's suspend sequence (close links, 150 ms,
                        # SIGSTOP); the driver SIGCONTs after SUSPEND_S and
                        # times the joiner's auto-rejoin, CYCLES times. The
                        # kit-like run (NETPLAY_XBOX.md item 12) needs a local
                        # coturn: HOST_BIN=<a -DNEWTONIA_NET_RELAY_ONLY build>
                        # TURN="turn:127.0.0.1:3478|user|pass" DROP_CANDS=1
                        # (NEWTONIA_NET_TEST_DROP_REJOIN_CANDS: the host ignores
                        # the first door attempt's candidates, so that relay-only
                        # attempt dies in ICE) asserts the joiner's 15 s rejoin
                        # connect timeout recovers it: 17.7 s, against 70.6 s
                        # with a joiner from before the timeout (2026-11-02)
test/e2e/turnexpiry.sh # REAL TURN expiry on a relay-forced pair (needs UDP egress)
test/e2e/spectate.sh # one player out of lives -> "SPECTATING IN N" -> camera to peer
test/e2e/spectate_disconnect.sh # joiner spectating -> host process killed -> GAME OVER
test/e2e/invite.sh   # host re-advertises the open slot on peer loss, clears on menu teardown
test/e2e/invite_deadroom.sh # a +connect invite to a never-hosted code fast-fails to
                        # LobbyFailed ("cold invite failed") and never enters the
                        # rejoin retry/budget loop (the 60 s "waiting for host" hang)
test/e2e/invite_ingame.sh # an invite accepted DURING a game (NEWTONIA_TEST_INVITE_MS
                        # hook) pauses it and offers JOIN INVITE on the pause menu;
                        # RESUME keeps playing, the row joins the room (no relay
                        # needed: the join just finds no room)
test/e2e/weapons_net.sh # PROTO 18: lance pulses + beam clones both ways (normal
                        # default netplay build; the driver sets the runtime hook
                        # NEWTONIA_NET_TEST_GRANT_WEAPONS=1 to stock both weapons.
                        # Online the hook must be set on the HOST — it grants
                        # both ships and replicates; on a client it is a no-op,
                        # since weapons are host-owned and a local grant would
                        # fight the snapshot restore)
test/e2e/missile_net.sh # client-fired deploys (host launches with
                     # NEWTONIA_ALL_WEAPONS=1 — weapons are host-owned, so its
                     # grant stocks both ships). Two assertions, both A/B'd:
                     # (1) NOT ONE missile vanished having flown under 200 ms —
                     # a missile that never flew cannot have hit anything, so
                     # that is the muzzle blast (Ship::NET_DEPLOY_GRACE; 9 of
                     # them with the hold disabled). (2) NO launch aged out
                     # unmade ("deploy dropped") — the final phase SIGSTOPs the
                     # joiner so three presses pile up in X and arrive in ONE
                     # INPUT, the shape a lost-packet stall delivers on
                     # recovery; 12 of 18 were lost before the host queued
                     # secondary presses like it queues primary ones.
test/e2e/pickup_switch_net.sh # predicted pickup collection: the host drops
                     # MinePickups 400 ms of travel AHEAD of the joiner's
                     # ship on a timer (NEWTONIA_NET_TEST_MINE_PICKUP_MS) —
                     # only while that ship is MOVING, so no drop parks out
                     # of reach — while it flies thrust-HELD missile rounds
                     # through them (a coasting ship is parked ~700 ms
                     # after a tap; friction 0.003/ms — the tap-thrust
                     # original never reached its drops, the 2026-08-27 CI
                     # red). Short rounds that stop at the first confirmed
                     # switch keep the run ahead of the generation
                     # rollover, whose rebuild sweeps the drops and races
                     # the deploy stream (denser start generations were
                     # tried instead and reverted — muzzle-adjacent rocks
                     # detonate deploys younger than one snapshot slot,
                     # which reads as "deploy dropped"). Asserts the joiner
                     # PREDICTED at least one grab ("pickup predicted" —
                     # armed the mine locally at contact, not a round trip
                     # later via the restore), missiles confirmed by host
                     # echoes and MORE plain-mine confirms after the flying
                     # started than before it, and no more dropped deploys
                     # than the accepted delayed-INPUT background on a
                     # loaded runner (≤2; measured at exactly 1 on both
                     # 2026-08-28 CI first attempts) — the divergence
                     # signature is a windowful, every post-grab press
                     # until the rounds run out (the load-gated arsenal
                     # divergence, 2026-08-21).
test/e2e/turret_net.sh # turret drones over the wire (PROTO 26). The host
                     # launches with NEWTONIA_NET_TEST_GRANT_TURRETS=1 (runtime
                     # hook, host-side like GRANT_WEAPONS): both ships get the
                     # sentry as their ONLY secondary, armed with no cycling —
                     # the first version probed the secondary walk instead, and
                     # at generation 3 the idle joiner was out of lives before
                     # the walk reached TURRET. The pair skips to generation 3
                     # (targets everywhere inside the 900-unit range), each
                     # side deploys a battery, and — since NEITHER pilot ever
                     # touches a fire key — the driver asserts the loop by
                     # attribution: the host spawns MSG_SHOT clones it can only
                     # have got from the joiner's turret fire, the joiner's
                     # claim path logs bullet-vs-asteroid impacts only turret
                     # bullets can have made, and the host's fire clones on the
                     # joiner the same way. Plus the deployable regressions in
                     # turret clothes: no "turret vanished" with >=59.5 s of
                     # its 60 s left (the muzzle-blast signature), no deploy
                     # aged out unconfirmed.
test/e2e/revive.sh   # co-op revive: drop gating (partner out, 10%, one at a time)
test/e2e/fourplayer.sh # local 3-4P (FOURPLAYER.md): grid runs, Enter-join cap (and no Enter join on touch), 4P save/resume
                     # + the NEWTONIA_NET_TEST_REVIVE_FILE payload hook (touch
                     # -> revive; the timed _MS twin remains for staggered
                     # setups) -> the fallen joiner leaves spectate and
                     # respawns, no GAME OVER
test/e2e/gensoak.sh  # late-gen soak: host skips online to gen 25 (black hole,
                     # mini-station, gen-20 station/enemies, world growth) with
                     # per-gen liveness + no-drop + clean-log asserts
test/e2e/nseat.sh    # B6 N-seat connect/play smoke (SEATS=3|4, default 4):
                     # waiting-room assembly via lib.sh's room_setup — every
                     # seat fills, auto-start on full, every joiner bootstraps,
                     # all-hands flight, and every client logs the seat-identity
                     # relay for each OTHER client (MSG_PEER_IDENT — the 4P HUD
                     # rows' name source). Local/on-demand (needs a wrangler-dev
                     # relay); CI stays 2-instance (runner cost).
test/e2e/nseat_rejoin.sh # B6 drop+rejoin at N seats: seat 3's client is
                     # SIGKILLed (a MIDDLE seat at 4 — non-contiguous roster),
                     # host must detect the loss, play on UNPAUSED (PB-D7),
                     # and rejoin a relaunched client back onto seat 3
test/e2e/nseat_rejoin_flap.sh # O4 rejoin flap at 4 seats with NAMED pilots:
                     # seat 3's pilot returns once with NEWTONIA_NET_TEST_FLAP
                     # (die with the answer sent, leaving the host an adoption
                     # nobody is party to), then for real. Asserts the host
                     # identifies the returning pilot and logs "dropping the
                     # stale adoption" — the MECHANISM, because a local relay's
                     # ICE can give up well inside the ~30 s a real network
                     # takes, so a timing bound alone would pass unfixed here.
                     # Plus the negative that matters: a stranger (PILOT9)
                     # joining mid-handshake must NOT trigger the drop
test/e2e/nseat_rejoin_sigdrop.sh # Two pilots rejoin a 3-seat game with both
                     # seats parked. The first loses only its signalling socket
                     # 2 s into a connect held open for 6 s
                     # (NEWTONIA_NET_TEST_CAND_HOLD_MS on both ends,
                     # NEWTONIA_NET_TEST_SIGNAL_DROP_MS); the second knocks
                     # meanwhile. Both must regain their seats, the first on
                     # its first attempt. Then a rejoin whose first attempt
                     # cannot connect is retried at once and the host hands
                     # the door to the same pilot's new socket
                     # ("abandoned by its joiner") instead of waiting out ICE
test/e2e/nseat_rejoin_sigdrop_token.sh # The same driver (TOKENS=1) on its own
                     # FAKE_VERIFY relay: two VERIFIED accounts under one
                     # display name. The account tokens must decide: a
                     # different account is left alone, the same account back
                     # on a new socket is the retry
test/e2e/nseat_rejoin_flap_swap.sh # O4's seat-re-map case, which the
                     # single-parked-seat driver above cannot express. TWO
                     # seats parked, so the door offers seat 3 while seat 4's
                     # pilot answers it (nseat_swap's shape, re-mapped at the
                     # WELCOME) — and seat 3's OWN pilot then knocks. The
                     # resolver compares pilots, not seats, so it must leave
                     # that adoption alone and say so ("leaving it alone").
                     # Then the room recovers the SLOW way — nothing clears
                     # the corpse early, because declining to is what was
                     # just asserted — and that wait is the residual O4
                     # documents. The knocker is test/e2e/fake_joiner.mjs, a
                     # scripted relay client: the resolver needs only its
                     # PeerJoin + identity frame, and a real instance took
                     # ~34 s of boot+window+xdotool to deliver them on CI.
                     # It also cannot answer the offer, so it cannot squat
                     # the re-armed door. Verified both ways — green as
                     # written, red on a build whose resolver compares seats
test/e2e/nseat_gameover.sh # B6 game over at N seats: the "all" kill hook
                     # (host-only env) empties every seat; each CLIENT must
                     # observe "game over (all players out)" via replication,
                     # hold the card, and shrug off the host's post-game-over
                     # menu exit — the BYE receipt is asserted positively
                     # ("host bye - no rejoin"), then no auto-rejoin, no crash.
                     # Menu exit, not SIGTERM: a SIGTERM'd process exits before
                     # libdatachannel flushes the BYE (measured at 2P and 4P)
test/e2e/nseat_kick.sh # O3 host BAN (SEATS>=3, default 3): the host pauses,
                     # opens PLAYERS, presses right to swap the row's action
                     # from KICK to BAN, then arms and confirms on the last
                     # seat. SELF-HOSTS a FAKE_VERIFY relay (:8789, the
                     # identity_attested.sh pattern): BAN is only offered on
                     # a peer whose NAME the worker attested, and the shared
                     # dev relay attests nobody, so without it the row would
                     # show KICK alone and the right-arrow would do nothing. Asserts the peer is TOLD ("kicked by the host"),
                     # does NOT rejoin — sliced from the kick notice forward,
                     # since a kicked client goes quiet and its ORIGINAL
                     # "bootstrap adopted" otherwise sits in the tail and
                     # reads as a rejoin — and that the host + bystanding
                     # peer play on (a kick must not end anyone else's game).
                     # Then the BAN half: a FRESH instance with the kicked
                     # pilot's NEWTONIA_NET_NAME rejoins the room and must be
                     # refused ("refusing banned pilot") without taking a
                     # seat. Joiners get named pilots for exactly this — the
                     # ban is identity-keyed, a jid is per-socket
test/e2e/nseat_lobby_kick.sh # O3 host kick, LOBBY half — a different code
                     # path (the victim is a NetLobby SeatedPeer, not a
                     # GLGame NetPeer). A 4-seat room with only 2 joiners
                     # never auto-starts, so the waiting room stays up to
                     # kick from. Asserts the goodbye reaches a joiner still
                     # on the connecting screen ("removed from the room by
                     # the host" — that loop used to drop everything that
                     # wasn't a snapshot chunk), that a plain KICK is NOT a
                     # ban — a fresh process under the same pilot name is
                     # seated again, the half nseat_kick.sh's ban mirrors —
                     # and that START GAME still works right after: the
                     # kicked session is handed
                     # to a drain that closes it ~600 ms later, so starting
                     # inside that window is the case that leaked it
test/e2e/lobby_leave.sh # A seated joiner pressing Esc in the waiting room
                     # frees its seat AT ONCE: the joiner sends EV_BYE and
                     # holds its teardown ~600 ms so it reaches the wire,
                     # and the host logs "seat 3 left pre-start" within a
                     # few seconds. Without it the host waited for the link
                     # to die, which a relayed link can take half a minute
                     # to notice (field, 2026-10-27). Then the joiner who
                     # stayed still starts. Then a joiner is KILLED in
                     # the waiting room (no goodbye): the host's heartbeat
                     # (MSG_PING each second, answered by the joiner) frees
                     # the seat 10 s later, logged as "seat 3 stopped
                     # answering pre-start"; before it, the seat waited for
                     # the link to fail
test/e2e/quit_online.sh # Quitting with something online open must END the
                     # process. The quit leaves through exit() with the
                     # room/join/game alive, and on Windows the atexit
                     # handler then stops the transport library, whose
                     # cleanup deadlocked on any handle the game had not
                     # closed: the process stayed behind with no window
                     # (2026-12-21, NETPLAY.md). NEWTONIA_TEST_NET_SHUTDOWN=1
                     # sends this build down that path. Three quits: a host
                     # alone in its room, both sides of a running game, both
                     # sides of a join still pairing (candidates held). Each
                     # must exit within 15 s and log "net: shutdown,
                     # transport threads stopped (N ms, K open handles closed
                     # first)" with K >= 1
test/e2e/lobby_joiner_reconnect.sh # A joiner seated in the waiting room
                     # loses its link to the host (hook: deaf for 12 s, then
                     # failed; the host frees the silent seat) and must wait
                     # on the reconnect screen, join the room again, be
                     # seated, and enter the game when the host starts. B: a
                     # full room, the knock lands while the host still
                     # counts the old seat, and the joiner knocks again once
                     # no offer comes. C: attempts that never connect still
                     # end at the 60 s on screen. D: a second seat beside
                     # the stale one must not auto-start the room, also
                     # when the stale link answers an old ping late. E: the
                     # reconnect's answer names its old link, the host drops
                     # that seat (it never answered a ping) before admitting
                     # the new one, and a START right after takes only the
                     # live link. F: the same in a full room, which still
                     # answers the knock and then starts with everyone. G:
                     # the relay still counts the old socket and says
                     # room-full, which the joiner retries. It
                     # used to read SOMETHING WENT WRONG (kit host with its
                     # cable out for 10 s, 2026-12-10)
test/e2e/lobby_reclaim.sh # A waiting-room host whose relay socket drops
                     # reclaims the room with its token (the kit saw the
                     # relay close an idle host ~35 min in, 2026-10-27, and
                     # the code went dead after the worker's 2 min grace).
                     # A: the drop hook holds the reclaim back 15 s, a
                     # joiner knocks in the gap, and the worker's
                     # "waiting" notice to the reclaimed host gets it
                     # seated; a second joiner after the reclaim seats as
                     # usual. A2: the drop lands on a joiner's join, before
                     # its offer; the host holds its output while down and
                     # the joiner, told host-back, joins again and seats.
                     # A3: the same for a "+connect CODE" invite joiner
                     # (cold invite), whose held-back answer lands in the
                     # gap after its offer arrived.
                     # B: a refused reclaim (wrong-token hook) ends an
                     # empty room on "THE ROOM WAS LOST". C: on its own
                     # FAKE_TURN relay, the reclaim replaces the TURN list
                     # (1 server after, not 2)
test/e2e/relay_retry.sh # A join whose relay-only transport gets no TURN
                     # relay retries ONCE by itself with a fresh transport
                     # and signalling socket, about 10 s in, and connects
                     # (NEWTONIA_NET_TEST_RELAY_FAIL_ONCE=1 makes only the
                     # first attempt relay-only; the local relay mints no
                     # TURN, so it can never get one). Field, Xbox dev kit
                     # 2026-11-02: the Allocates went unanswered, the join
                     # failed at 63 s as COULD NOT CONNECT, and a manual
                     # retry worked at once. Mode 3 is the HOST end
                     # (NEWTONIA_NET_TEST_HOST_RELAY_FAIL_ONCE=1, kit host
                     # 2026-11-08): the host drops a pairing that got no
                     # relay, and the joiner, answer sent, joins again once
                     # 15 s in instead of waiting ~40 s for COULD NOT CONNECT
test/e2e/nseat_anon.sh # O3 admission policy: the host sets ALLOW ANONYMOUS
                     # PLAYERS to NO from the waiting room's own row, then a
                     # NAMED pilot (attested by this driver's own FAKE_VERIFY
                     # relay on :8790) must be seated while a NAMELESS one is
                     # refused ("refusing anonymous pilot") and takes no seat.
                     # Also covers the hold: the worker's verdict is
                     # async and normally lands AFTER the handshake, so a
                     # naive check would refuse the named pilot too — the
                     # admission gate answers AdmitWait and the session
                     # holds its WELCOME instead of judging on arrival.
                     # Last leg asserts the refused joiner is TOLD why
                     # ("host refused this connection (reason 3)"): the
                     # refusal is a REJECT inside the handshake, not a
                     # transport close the joiner reads as a firewall
test/e2e/nseat_ban_token.sh # O3 account-token bans: a ban keys on the
                     # worker's room-scoped account token, so a rename no
                     # longer evades it. Own FAKE_VERIFY relay on :8792,
                     # where the CREDENTIAL doubles as the fake account id
                     # (NEWTONIA_NET_TEST_CRED). ALLOW ANONYMOUS goes NO
                     # first so admits wait for attestation (deterministic
                     # verdicts). Then: an attested pilot is seated and
                     # BANNED (the [ban] log must record "token yes"); the
                     # SAME account under a NEW name is refused ("reason 4")
                     # and takes no seat; a DIFFERENT account still seats.
test/e2e/nseat_lobby_mouse.sh # the host waiting room under a MOUSE. A
                     # 4-seat room with one joiner keeps the screen up, then:
                     # a click low on the window must NOT leave (the exit
                     # band's finger geometry made the bottom fifth an exit),
                     # a click on the ALLOW ANONYMOUS PLAYERS row must toggle
                     # it (and not start the game), and a click on the drawn
                     # "ENTER - START GAME" row must
                     # start the game (off touch the screen had no hit-test
                     # at all). NOTE the driver raises the host window before
                     # clicking: every instance opens at (0,0) at the same
                     # size with no window manager, so without it the pointer
                     # hits the JOINER and the asserts pass for the wrong
                     # reason (they did). Row positions are READ from the
                     # game's "[lobby] list geom" line (NEWTONIA_NET_DEBUG),
                     # not mirrored: the list shrinks to fit as it grows, and
                     # a hardcoded copy aimed at the wrong row the moment the
                     # policy row was added — it clicked that instead of START
test/e2e/nseat_soak.sh # B6 N-seat generation soak (SOAK_GENS, default 15):
                     # per-gen liveness on every instance, all-hands bursts
                     # every 5th gen, telemetry-advance + no-drop asserts
test/e2e/fourseat.sh # B6 suite runner: nseat + nseat_rejoin + nseat_gameover
                     # at SEATS=4 (SOAK=1 appends nseat_soak)
test/e2e/threeseat.sh # B4b smoke, now a SEATS=3 nseat.sh run (wrapper keeps
                     # the THREESEAT-SMOKE-OK contract)
test/e2e/threeseat_rejoin.sh # B5 smoke, now a SEATS=3 nseat_rejoin.sh run
                     # (wrapper keeps the THREESEAT-REJOIN-OK contract)
test/e2e/nseat_swap.sh # Rejoin-by-identity: 4 seats with NAMED pilots
                     # (room_joiner_env), seats 3+4 SIGKILLed TOGETHER, players
                     # return in the OTHER order — the door serves seat 3 but
                     # the HELLO claim re-maps the WELCOME ("rejoin
                     # identity-matched seat 4"), no hull swap; also exercises
                     # the eaten-offer watchdog (the second rejoin stalls
                     # forever without it)
test/e2e/pairstart.sh # B7 shipping pair flow at the DEFAULT cap (the one
                     # driver with NO NEWTONIA_NET_TEST_SEATS pin): a host +
                     # one joiner lands in the waiting room at 2/4, must NOT
                     # auto-start, and the host's ENTER starts the game with
                     # one peer (lib.sh pins every classic 2P driver to the
                     # pairwise cap; this covers what an install actually runs)
test/e2e/shock_net.sh # PROTO 22: Shock chain-lightning both ways. Both sides
                     # launch with NEWTONIA_ALL_WEAPONS=1, fire held, and must
                     # log "shock bolt received" (MSG_SHOCK) both directions with
                     # SANE counts (tens, not thousands — a runaway means an
                     # accumulator isn't cleared) and a clean log.
test/e2e/hazards_net.sh # Mid-game hazards online: host skips to gen 12 (past
                     # pulsar/comet/seeker); the joiner must reconcile all three
                     # kinds from the snapshot ("hazard replica spawned (kind
                     # 0/1/2)") plus a death burst, with a clean log.
test/e2e/shock_hazards_net.sh # PROTO 22 shock vs a hazard: host skips to gen 9
                     # (pulsar — non-lethal so the joiner keeps firing, and the
                     # survivor case that must stop() the arc). Both spin-fire
                     # shock (ALL_WEAPONS auto-selects it); asserts bolts round-
                     # trip both ways, the pulsar replicated, nobody crashed
                     # (the client now seeks hostiles + drains hazard/partner
                     # struck entries), clean log. Guards #142.
test/e2e/timeslow_net.sh # PROTO 24 time-slow pickup online: the
                     # NEWTONIA_NET_TEST_TIME_SLOW_MS hook drops a clock on the
                     # host ship (real collection path) -> "time slow started";
                     # the countdown rides the snapshots -> the joiner logs
                     # "time slow adopted" and paces its extrapolation by the
                     # same factor; ~10 wall s later BOTH sides log "time slow
                     # ended", both alive, clean logs.
test/e2e/replay_playback.sh # REPLAY.md R2 exit criteria, solo (no relay):
                     # record a run, play it back (NEWTONIA_REPLAY_PLAY=
                     # current) — world unfolds (screenshots differ over
                     # time), pause survives, playback reaches the end and
                     # Esc exits; x4 speed finishes the file in under half
                     # real time; a 2-player recording grows the ghost
                     # roster at the recorded join ("replay: player 2
                     # joined") and plays back split-screen; a game-over
                     # recording reaches the GAME OVER card; an ALL_WEAPONS
                     # run round-trips the flash-class effects (REC_EFFECT:
                     # lance pulse, shock arc, nova ring — asserted via the
                     # record + receive log lines); and a recording that
                     # ends mid-hum leaves the REPLAY ENDED screen silent —
                     # S7 plays back under SDL_AUDIODRIVER=disk and checks
                     # the mixer's own output (loud before the end-of-file
                     # mark, digital silence after it), the only assertion
                     # here that can see a stuck sound loop at all.
test/e2e/replay_menu.sh # REPLAY.md R3: the REPLAYS menu row (shown once a
                     # .nrp exists) opens the list screen; selecting
                     # CURRENT RUN starts playback ("replay: playback
                     # started"), Esc returns to the menu, and the list
                     # backs out cleanly on a second visit.
test/e2e/replay_online.sh # REPLAY.md online recording (needs the relay):
                     # host + client each record their session into their
                     # own pref dir's replays/online.nrp (per-instance
                     # XDG_DATA_HOME — one shared dir would interleave).
                     # Asserts both sides bank keyframes/deltas/effects
                     # after the pause checkpoint flush; the host records
                     # straight through a SIGKILLed peer (file grows while
                     # sends are skipped); the relaunched joiner's rejoin
                     # RESUMES its file ("replay: resuming recording" — the
                     # run_id seam rides the snapshots); clean abandons
                     # patch both headers (host marked 2P); both files
                     # play back (NEWTONIA_REPLAY_PLAY=online); and the
                     # REPLAYS menu's ONLINE RUN row starts the same
                     # playback (the 4th slot — online.nrp never rotates).
                     # Does NOT exercise the opening-keyframe drop path
                     # (REPLAY.md, 2026-07-27): nothing here fires inside
                     # the host's first 100 ms, so the recorder's
                     # "holding records until the opening keyframe" trace
                     # never appears here. It cannot: the game forces a
                     # keyframe as its first record either way (see the
                     # keyframe driver below, which covers that window
                     # directly).
test/e2e/video.sh     # The video capture harness (shots/README.md "Video
                     # capture"): records a run, then renders it. Asserts the
                     # video pass writes exactly fps x seconds frames and a
                     # stream that is a whole number of full frames (a raw
                     # stream carries no geometry, so a short frame would
                     # shear the encode); the audio pass writes one second of
                     # s16 per second of run with a sync margin of about one
                     # mixer buffer and no lag warning; --start/--duration
                     # trim to the right length AND to different pixels; and
                     # shots/video.sh muxes both into an mp4 of the right
                     # duration with both streams (that step SKIPS without
                     # ffmpeg). The load-bearing one is S3: **the same replay
                     # must render byte-identically twice**, which is how the
                     # two wall clocks in the frame path were found (the
                     # GLTrail spawn cadence and GLGame::draw's camera
                     # smoothing, both since on sim time). Any new
                     # SDL_GetTicks in a draw path fails there first.
test/e2e/replay_keyframe.sh # REPLAY.md keyframe ordering, via the in-binary
                     # recorder selftest (NEWTONIA_REPLAY_SELFTEST=1 — no
                     # relay, no display, no game). The ONLY coverage of the
                     # pre-keyframe hold: records offered before the opening
                     # keyframe are held, not written and not answered with a
                     # locally-built stand-in, and the count resets per seam
                     # (await_keyframe re-arms it on a client rejoin). Asserts
                     # the recorded file is K D D K D, both trace lines with
                     # their per-seam counts (3 then 2, never a cumulative 5),
                     # and that the throwaway selftest.nrp is cleaned up
                     # without touching the four real slots. Mutation-checked
                     # both ways (2026-07-30): deleting the hold yields
                     # [DKDDDDKD] — a delta before its own baseline, the field
                     # bug's exact shape — and deleting the reset reproduces
                     # the "5 record(s) held out" misreport. Also a linux.yml
                     # build gate.
bash test/unit/tutorial.sh # Real GLGame/Tutorial integration with an isolated
                     # netless build and pref dirs. SDL offscreen locally,
                     # Xvfb in linux.yml. Covers touch INPUT/HAND with the
                     # native/web synthesized Enter and P releases (including
                     # after HAND closes), missing legacy releases, outside-card
                     # taps, both layouts, pause recovery, camera switches,
                     # coasting past practice targets, fresh BOOST/SECONDARY
                     # actions, save/stat preservation, controller ownership,
                     # touch resume after a pad disconnect during INPUT/HAND,
                     # the touch pause screen's rows at three window sizes (each
                     # row's tap, a finger that was down before the pause, the
                     # online host's four rows clear of the badge rows),
                     # and the asteroid count after the tutorial-to-game swap.
test/e2e/tutorial.sh # The first-time pilot's start screen + tutorial
                     # (tutorial.h), solo, no relay: a FRESH pref dir must
                     # open on the start screen (TUTORIAL on top) with tutorial_done=0
                     # written on the spot (the driver unsets lib.sh's
                     # NEWTONIA_TUTORIAL=0 override); TUTORIAL runs the
                     # walk-through on an empty field; a real 5 s thrust hold
                     # reaches the beacon (TURN is skipped with the beta n
                     # key, whose tutorial meaning is "next step"); the CAMERA
                     # prompt's TRY row flips p1_rotate_view=0 in the INI and
                     # re-runs the flying steps (both transition occurrences
                     # are asserted), KEEP proceeds; the rest is
                     # walked with n; WRAP must latch tutorial_done=1; and
                     # before the final fire press no savegame/stats/highscore
                     # file and no replay recording may exist — then fire
                     # starts a real game that DOES record. Screenshots of
                     # every screen land in $OUT. Prints TUTORIAL-E2E-OK.
                     # CI: the solo-replay shard (no relay, no wrangler).
test/e2e/replay.sh   # REPLAY.md R1 exit criteria, solo (no relay needed):
                     # abandon leaves a resumable current.nrp; CONTINUE
                     # appends to the SAME file (one run_id, seam keyframe,
                     # continuous slots); NEW GAME rotates old runs into
                     # recent.nrp; clean higher scores promote best.nrp;
                     # cheat runs and crashed (stale-header) runs never do;
                     # game over patches the header (ENDED) and deletes the
                     # save. Headers/records parsed by test/e2e/replay_check.py.
test/e2e/leaderboard.sh # LEADERBOARD.md L2 exit criteria (solo; starts a
                     # local board worker itself unless NEWTONIA_BOARD_URL
                     # points at one — needs node/npx): a clean personal
                     # best + game over -> qualify -> the UPLOAD TO
                     # LEADERBOARD? prompt -> YES uploads best.nrp, the
                     # worker places it and the row reads back with the
                     # header's exact score; a dead worker degrades
                     # silently (no prompt, no error card); a cheat-only
                     # run produces no board traffic, and
                     # leaderboard_prompts=0 AUTO-uploads without asking
                     # (the setting is ask-vs-auto); S5 forces an "unverified" first
                     # submit (a dedicated worker with REJECT_FIRST_VERIFY)
                     # and asserts the client warms a fresh credential,
                     # retries and places (credential-lifecycle hardening).
                     # The scoring spray retries until the run actually
                     # scores (a fresh world spawns asteroids clear of the
                     # ship).
test/e2e/replay_failures.sh # the recorder/reader paths that only run once
                     # something has already gone wrong (solo, no relay), each
                     # a bug that shipped. S1: a resume whose leftover ends in
                     # a TRUNCATED record trims the stub first — "ab" appends
                     # BEHIND the break, where the reader never arrives, so the
                     # whole resumed session used to vanish while the header
                     # patch advertised it (asserts the record count grows and
                     # playback reaches the far segment). S2: a real SHORT
                     # write — a 64 KB tmpfs filled by ordinary play, so fwrite
                     # writes part of a chunk and fails — must stop the
                     # recording, trim back to the last intact boundary and
                     # leave a playable file (skips where mount is
                     # unavailable). S3: a HOSTILE file is declined, not fatal:
                     # a 69-byte keyframe payload claiming 0xFFFFFFF0 weapons
                     # reached vector::resize and aborted the process, and the
                     # same parse runs on a peer's netplay snapshot — the
                     # assertion is the exit code (134 = SIGABRT) plus the
                     # "unparseable - declining" line.
test/e2e/identity.sh # peer-identity happy path: named exchange both ways
                     # (NEWTONIA_NET_NAME=GLENN/BOB — default builds send
                     # no name) logged as "net: identity peer name='GLENN'
                     # platform=DESKTOP(1)"; phase B is the badge-only
                     # state (NEWTONIA_NET_ANON_IDENTITY=1 host sends
                     # name_len 0 — platform known, name withheld, distinct
                     # from the legacy no-append case) and the receiver's
                     # role labels (PLAYER 1 = host, PLAYER 2 = client). Run
                     # against a PLAIN relay (no FAKE_VERIFY) — the claim must
                     # stay unattested so the display shows role labels.
                     # Phase C: accented names (BJÖRN/RENÉE) must fold to their
                     # ASCII base (BJORN/RENEE) over the wire — Tier-1
                     # transliteration in net_sanitize_name.
test/e2e/identity_attested.sh # V0/V1 worker attestation: self-hosts its OWN
                     # FAKE_VERIFY relay (private port, so the shared :8787 dev
                     # relay is untouched), connects a named host+joiner, and
                     # asserts BOTH sides log "net: identity attested
                     # name='GLENN'/'BOB' platform=DESKTOP(1)" — the worker
                     # verified each side and the game folded it in as ATTESTED
test/e2e/identity_tick.sh # the VERIFIED TICK on an attested badge (the V0
                     # polish item). Same FAKE_VERIFY pairing as
                     # identity_attested.sh, but goes on to capture what the
                     # PLAYER sees: the in-game HUD badge. ASSERTS the
                     # attestation logs, that both badge bands contain ink (a
                     # blank band = the HUD or badge regressed) and that both
                     # games survive the capture; the tick's SHAPE is left to
                     # the two PNGs in $OUT — pixel-geometry checks would be
                     # brittle across layout changes. Expect "BOB - DESKTOP"
                     # (host) and "GLENN - DESKTOP" (joiner), each with a
                     # checkmark after it. The only driver that checks a badge
                     # visually rather than by log line
test/e2e/identity_legacy.sh # mixed-version interop: a legacy peer (short
                     # HELLO/WELCOME via NEWTONIA_NET_NO_IDENTITY=1, both
                     # directions) must still handshake + bootstrap, with the
                     # current side logging "net: identity none (legacy peer)"
                     # — guards the append-only wire convention (no PROTO bump)
test/e2e/policy.sh   # net_policy refusal path: a host refusing all peers
                     # (NEWTONIA_NET_TEST_REFUSE_COMMS=1, default backend's
                     # inert hook) must reject INSIDE the handshake (MSG_REJECT
                     # RejectNotAllowed before WELCOME); the joiner never
                     # bootstraps and both sides stay alive
test/e2e/policy_signin.sh # the lobby's SIGN-IN refusal (net_online_play_refusal
                     # SIGN_IN; hook NEWTONIA_NET_TEST_ONLINE_SIGNIN=signin:N
                     # refuses until N ms after explain()): HOST says sign in
                     # and asks for the platform's sign-in, the chooser comes
                     # back by itself once it lands, and HOST then opens a room
test/e2e/policy_peer.sh # net_peer_verdict, the per-peer policy a console's
                     # block-list check rides (NEWTONIA_NET_TEST_PEER_VERDICT=
                     # refuse|wait, inert hook): a refusing host rejects
                     # inside the handshake ("refusing not-allowed pilot"), a
                     # waiting host's held WELCOME times out into the same
                     # refusal, and a refusing JOINER leaves before entering
                     # the host's game; nobody bootstraps or crashes
test/e2e/policy_peer_rejoin.sh # the joiner's verdict across a paused-host
                     # reconnect (hiccup.sh freeze/thaw; hook rejoin-wait[:N]
                     # allows the first join, WAITs on the rejoin): the one
                     # keyframe a paused host sends is held and bootstraps
                     # when the verdict turns ALLOW, and a verdict that never
                     # comes expires into "no verdict" with no second bootstrap
test/e2e/policy_members.sh # the same verdict across a 3-4 player room: three
                     # desktop builds claim Xbox (NEWTONIA_NET_TEST_PLATFORM=6)
                     # against its own FAKE_VERIFY relay; a joiner blocking
                     # someone already seated (hook refuse-name:NAME[,NAME])
                     # hears who is seated (MSG_ROOM_MEMBERS + the worker's
                     # joiner frames) and leaves before START; a joiner
                     # seated first gets a newcomer it blocks turned away
                     # (MSG_MEMBER_REFUSED -> EV_ROOM_REFUSED) in the
                     # waiting room, enters and tells the platform of both
                     # players it plays with; then a player drops, another
                     # newcomer it blocks takes the seat mid-game, is looked
                     # up at the room server (NetRoomLookup) and turned
                     # away from the rejoin door's hold without ever being
                     # seated, and the first one is refused at the door; a
                     # newcomer blocking someone seated leaves from the
                     # door unseated, and one whose own check is slow (hook
                     # slow:N) is held until it and the seated player have
                     # answered (MSG_ROOM_ALLOWED / MSG_MEMBER_ALLOWED);
                     # a newcomer blocking the HOST leaves from the door too
test/e2e/door_hold_ban.sh # a banned account back under a new name, admitted
                     # on its claim, whose token lands late (worker hook
                     # cred SLOW:<ms>:<acct>) while the rejoin door holds it:
                     # turned away from the door (EV_KICKED), never seated
test/e2e/door_hold_queue.sh # checks that queue up: in the waiting room each
                     # joiner gets its own full verdict wait (hook
                     # slow-each:N), and two newcomers reaching the rejoin
                     # door together are held one at a time; the second,
                     # who blocks the first, leaves from the door unseated
test/e2e/peer_profile.sh # a platform profile for the other players
                     # (net_policy.h net_peer_show_profile). Hook
                     # NEWTONIA_NET_TEST_PEER_PROFILE=xbox stands in for a
                     # backend that knows only players the room server
                     # verified on its own platform and gave it an account
                     # for; three desktop builds claim that platform against
                     # its own FAKE_VERIFY relay and a fourth stays plain.
                     # The host's waiting-room row opens on PROFILE and a
                     # confirm reaches the backend with the account; the
                     # joiner's waiting screen has VIEW PROFILE for the host;
                     # in the game the players list shows a profile on the
                     # host and on a joiner (another joiner's too, through
                     # the member id MSG_PEER_IDENT carries); the game over
                     # screen's PLAYERS row opens the same list; the plain
                     # player is offered nobody's anywhere. With
                     # NEWTONIA_NET_TEST_PLATFORM_NAMES=1 the same stand-in
                     # names those players (net_peer_platform_name): the
                     # host's row, the joiner's HOSTED BY line and every
                     # in-game row log the platform's name for them, another
                     # joiner's included, and never for the plain player
test/e2e/board_profile.sh # the same for a leaderboard row, against its own
                     # FAKE_VERIFY board worker seeded with one row from the
                     # platform and one from Steam: a verified reader on the
                     # platform gets that row's account (the worker's
                     # profile_account column), a confirm on the row asks
                     # WATCH REPLAY or VIEW PROFILE, and VIEW PROFILE reaches
                     # the backend with the account; a plain desktop reader
                     # gets two plain rows. The platform's row is drawn
                     # under the platform's name for that account, the
                     # Steam row and the plain reader's rows are not
```

`NEWTONIA_TEST_SPAWN_PICKUPS=1` (offline, inert without the env var) rings
one of each pickup around the spawn with the ship parked at the centre —
screenshot it to eyeball the full icon set after touching pickup art.

spectate.sh uses the host-only `NEWTONIA_NET_TEST_KILL_MS`/`_WHO` hooks
(inert without the env vars) to empty a player's lives on a timer — lives are
host-authoritative, so it is applied on the host and replicates. Both the
timer and the `NEWTONIA_NET_TEST_KILL_FILE` trigger (leaderboard.sh) strip
the ship's invincibility before killing it: `Object::kill()` refuses an
invincible ship, and a kill landing inside the 1500 ms spawn shield used to
zero the lives and leave the ship alive, so the run never ended (leaderboard
S5, master run 34910121078). `_WHO`
defaults to `remote` (the joiner spectates the host); pass `SPECTATE_WHO=local`
to make the host spectate the joiner. It burst-screenshots the spectator's
window across the 5 s countdown and the hand-off; asserts SPECTATE-E2E-OK and a
clean log.

`NEWTONIA_NET_TEST_FLAP=1` (client-side, inert without it) makes a JOINER
`_Exit(0)` the instant its answer leaves the wire — the one window an
external `kill -9` cannot hit reliably, because on a local relay the
handshake completes in milliseconds after that point. The host takes the
answer, builds its adoption session, and is left holding a corpse: the O4
flap, on demand. `_Exit` rather than `exit` deliberately — running the
destructors would send a BYE, and a peer that says goodbye is not this case.
Used by nseat_rejoin_flap.sh.

**A quieter twin was attempted and abandoned — don't rebuild it without
reading this.** `NEWTONIA_NET_TEST_HANG_MS` was to make a joiner STALL
inside the handshake rather than die, so a driver could show the flap
resolver protecting an adoption that goes on to COMPLETE, which a corpse
cannot show. It held the trickle path in both directions — own candidates
left queued in the transport, the peer's stashed and replayed on release —
and it does not work: with no TURN servers the only candidates are local
host ones, gathering finishes immediately, and they ride INLINE in the
offer and answer SDPs. Trickle carries nothing that matters, so the held
handshake connected in 212 ms on CI while the hook logged that it was
holding (`ice path host/host`). Stalling ICE honestly would mean stripping
`a=candidate:` lines out of the SDP the game sends — test-only surgery on
shipping netcode — and it buys little: the comparison under test cannot
tell a corpse from a stall, since `net_host_rejoin_flap_check` looks only
at `!connected()` past its liveness gate. nseat_rejoin_flap_swap.sh uses
TEST_FLAP's corpse and says so in its header.

`_WHO` also takes `seatN` (a specific seat, by its wire seat number), and a
SECOND firing exists — `NEWTONIA_NET_TEST_KILL2_MS`/`_WHO2` — so a driver can
**stagger** deaths. That is what makes the revive queue testable: pair it with
`NEWTONIA_NET_TEST_REVIVE_MS` (or `NEWTONIA_NET_TEST_REVIVE_FILE`, the
touch-a-file spelling revive.sh uses so the revive fires the moment its drop
lands instead of after a fixed idle wait) and check the `revive - player N respawning
(out order M)` log line. Emptying seat 3 before seat 2 and then reviving must
name player 3 — whoever has been out longest, not the lowest seat (a
simultaneous wipe stamps seats in order, so it can't tell the two rules
apart). Offline works: run one instance with `NEWTONIA_START_PLAYERS=3`.

turnexpiry.sh is the real-credential companion to hiccup.sh and CANNOT run
in the dev container (no UDP egress; STUN/TURN unreachable). Run it on any
Linux box with normal internet after `wrangler secret put TURN_TTL` (e.g.
90) + deploy; it forces both instances relay-only, asserts
"ice path relay/relay", waits out the expiry, and asserts the self-repair.
Manual equivalent on a mac: run two instances with
NEWTONIA_NET_FORCE_RELAY=1, check the debug overlay (B) shows
"net: relay/relay", play past the TTL, watch the auto-pause/rejoin heal.
Delete the TURN_TTL secret and redeploy afterwards.

### Simulating relay-path loss locally (no relay needed)

The dev container's kernel has no netem, but iptables works — real UDP
loss below SCTP, which reproduces the retransmit-stall dynamics a lossy
relay causes (root + sandbox override required):

```sh
/usr/sbin/iptables -A INPUT -i lo -p udp -m statistic --mode random --probability 0.02 -j DROP
test/e2e/room.sh          # or the gen-10 probe; read the reconcile summaries
/usr/sbin/iptables -D INPUT -i lo -p udp -m statistic --mode random --probability 0.02 -j DROP
```

Healthy signature under 2% loss: steady reconcile <10/s with small
maxes, loss bursts glide (0 snaps), no input gaps at loopback RTT
(retransmits recover inside the 300 ms gap-log threshold).

### One-phone relay test (no env vars)

Two instances on one device always pick the direct ICE path, so the
joiner must be relay-forced. Codes never contain `0`, so typing **`0` on
the join screen before the code** toggles a relay-only join (status:
"RELAY-ONLY JOIN ARMED (TEST)"). Works from every platform's code entry,
and the arming is process-wide so an auto-rejoin after an expiry kick
re-relays too. On one Android phone:

1. Put the Newtonia app and a browser in split-screen (both must stay
   foreground — a fully backgrounded host pauses and eventually freezes).
2. App: ONLINE → HOST. Browser: web build, ONLINE → JOIN. If the browser
   offers to paste/read the clipboard, decline — the auto-join would race
   the arming. Type `0`, then the code shown in the app.
3. Connected at all = relayed: the armed side DROPS every non-relay
   remote candidate (gathering-side filtering alone proved insufficient
   — libdatachannel still fired direct checks and once connected
   host/host), so the only reachable peer address is its TURN endpoint.
   The armed side logs "relay-only ICE policy ACTIVE" and one
   "dropped remote ... candidate" per filtered candidate. `npx wrangler
   tail` shows `turn creds minted, ttl=...` to confirm any TURN_TTL
   override took effect.

hiccup.sh simulates the mid-session transport death a TURN credential
expiry causes (SIGSTOP the joiner until the host's ICE fails, then thaw):
it proves the self-repair loop, but not the credentials themselves —
that needs real Cloudflare TURN, a tiny-TTL test key, and a relay-forced
pair, which no headless rig here can produce.

Each driver re-execs itself under `xvfb-run` when `DISPLAY` is unset, prints
`ROOM-E2E-OK` / `REJOIN-E2E-OK` on success, and exits non-zero on any
failure. Logs and screenshots land in a fresh temp dir (printed at start;
override with `NEWTONIA_TEST_OUT`). `XDG_DATA_HOME` is pointed into that dir
so the drivers never touch your real savegame or preferences.

### Writing a new driver

Source `test/e2e/lib.sh` and follow the room.sh shape. The load-bearing
rules (hard-won; the rest are in CLAUDE.md's headless-testing section):

- **Liveness after every input** (`alive $PID name`) — that is what
  pinpoints a crash to the step that caused it.
- **Assert on log markers, not on the driver reaching its last line** — a
  hung X client can get the tail of the script killed by the outer timeout
  while the run itself succeeded. Useful markers (`NEWTONIA_NET_DEBUG=1`):
  `[lobby] room <CODE>` (host room created), `bootstrap adopted` (joiner
  world up), `net: player 2 lost` / `net: player 2 rejoined` (rejoin flow),
  and `assert_clean` for the crash/corruption grep.
- **Menu navigation assumes fresh prefs** (lib.sh guarantees this): attract
  `Return`, then rows are NEW GAME / ONLINE — `s`,`Return` opens the lobby.
  A save file would add CONTINUE and shift the rows.
- **Never type the room code yourself — call `nav_join WIN CODE LOGNAME`.**
  The host auto-copies its join link to the clipboard, and both instances
  share ONE X clipboard under the driver's single Xvfb, so the JOIN screen's
  clipboard auto-join normally fires before a character is typed. Typing
  anyway delivers those five characters to the RUNNING GAME as gameplay
  keys, and the room-code alphabet overlaps the bindings (it already
  excludes `F` for fullscreen, but keeps `p` pause, `q` next weapon, `x`
  mine, `c` next secondary, `w`/`a`/`d` flight, `g` friendly fire). Both
  failures of shock_hazards_net in the first master run of e2e.yml were one
  such keystroke: `VPK84`'s `p` paused the shared game, so the host sat at
  generation 0 for 308 s, and `9NYQ3`'s `q` cycled the joiner off SHOCK, so
  it spent the firing rounds on the base gun. `nav_join` waits for the
  auto-join and types only if it never came (mismatch.sh's node stand-in
  owns no clipboard, so that path is still exercised).
- **Skip-level (`n`) starts the next generation immediately** — no 5 s
  countdown; time your sleeps accordingly.
- Wrap ad-hoc runs in a hard `timeout` — a hung client can keep `xvfb-run`
  alive forever.

### Debugging a crash an e2e driver caught (core dump → backtrace)

When a driver reports `DEAD: joiner` (or host), don't guess — pull a real
backtrace. This is how the PROTO 22 shock crash was pinned to one line:

1. **Enable core dumps, then run the driver as-is.** The crashing instance
   drops a core in the process's cwd (the repo root, since `launch` runs
   `./newtonia` from `$ROOT`):
   ```sh
   echo 'core.%p' > /proc/sys/kernel/core_pattern   # pid-tagged, no clobber
   ( ulimit -c unlimited; timeout 200 bash test/e2e/shock_net.sh )
   ls core.*                                          # e.g. core.13852
   ```
2. **Backtrace it.** The binary must have symbols — build with `-g` (see the
   gotcha below):
   ```sh
   gdb -batch -ex "bt 30" -ex "info locals" ./newtonia core.13852
   ```
   `#0 __dynamic_cast … glgame.cpp:2935` pointed straight at a `dynamic_cast`
   on a freed pointer — a stale `Object*` left in a shock bolt's `struck`
   list after `net_apply_state` deleted the asteroid.

**Build gotchas that waste an hour if you miss them:**

- **Keep the real netplay define when overriding `CFLAGS` for symbols.** A
  command-line `CFLAGS=…` *replaces* the Makefile's flags — make cannot `+=`
  onto a command-line variable — so the netplay default's `-DNEWTONIA_NET_RTC`
  silently vanishes. Without it the menu's **ONLINE row disappears**, hosting
  never starts, and every driver dies with `NO ROOM CODE` that looks like
  flakiness. Always pass it back explicitly:
  ```sh
  make clean && make -j8 CFLAGS="-Wall -g -O2 -std=c++11 \
    $(sdl2-config --cflags) -MMD -MP -DNEWTONIA_NET_RTC -I$(pwd)/netplay-libs/include"
  ```
  (`LIBS` is `+=`-appended by the Makefile and survives, so only `CFLAGS`
  needs the manual define.) When a driver stalls on the menu, **screenshot
  it** (`xwd -id $W | convert … png`) — NEW GAME + OPTIONS with no ONLINE row
  is the unmistakable tell.
- **Use `-O2 -g`, not `-O0 -g`, for driver runs.** `-O0` is slow enough under
  Xvfb + software GL that the menu-nav keystrokes get dropped and the host
  never leaves the menu. `-O2` keeps a readable backtrace and stays fast
  enough for the driver's timing.

## 5. Debug knobs & getting them onto devices

The debug env vars (all inert unless set; the cheat-shaped ones flag the
game so achievements stay suppressed):

| Var | Effect |
|-----|--------|
| `NEWTONIA_BETA=1` | Unlocks dev-only features: `NEWTONIA_START_GENERATION=N` (new game starts at gen N) and the touch skip-level corner |
| `NEWTONIA_ALL_WEAPONS=1` | Full arsenal at 999 on every spawn, **Mine armed** as the secondary |
| `NEWTONIA_FRAME_LOG=1` | Logs every frame slower than 50 ms; on desktop the line carries `draws=` (shim/Mesh draw calls) and `segs=` (thick-line segments CPU-expanded) for that frame |
| `NEWTONIA_LINE_EMULATION=1` | Forces the thick-line quad emulation on platforms whose driver would draw wide lines natively (Android/iOS) — for A/B against the native path |
| `NEWTONIA_TEST_SPAWN_PICKUPS=1` | Pickup-icon ring (see above) |
| `NEWTONIA_REPLAY_ENABLE=1` | Force replay recording ON regardless of `Preferences::auto_record_replays` (which has defaulted to ON since 2026-07-28, but a pre-existing INI or the Options row can hold it off). The replay e2e drivers set this so they never depend on the pref; `NEWTONIA_REPLAY_DISABLE=1` forces OFF and wins |
| `NEWTONIA_REPLAY_PLAY=<current\|recent\|online\|best\|last\|path>` | Boot straight into playback of that replay file (dev entry for R2; the REPLAYS menu is the real path) |
| `NEWTONIA_REPLAY_SELFTEST=1` | Run the recorder's keyframe-ordering selftest and exit 0/1 (`replay_selftest.cpp`), before any window or GL — the same hidden-hook shape as `NEWTONIA_NET_SELFTEST`, but present in netless builds too since replays are a solo feature. Driver: `test/e2e/replay_keyframe.sh` |
| `NEWTONIA_SAFE_INSET_TOP=N` | Forces a top display-cutout inset of N px, so the notch HUD layout (LEVEL/score/weapons shifted below the camera) is testable without cutout hardware. The real inset comes from `NewtoniaActivity`'s `DisplayCutout` on Android |
| `NEWTONIA_PERF_ALWAYS=1` | Drops the perf report's 55 fps gate: the breakdown below prints every second regardless of speed. For comparing two configurations that are both fast enough to stay silent (see "Render cost" below) |

Independent of any env var, the game SDL_Logs a **perf report** once per
second whenever fps drops below 55 —
`perf: fps=… tick=… draw=… objs=… stars=… osd=… lens=… other=… asteroids=… gen=…`
— sim vs draw, the draw sub-phases (game objects / starfield / HUD /
invisible-asteroid lens), and swap in `other`. This is the first thing to
capture for any "it got slow" report; it works on every platform:

- **Desktop**: run from a terminal.
- **Android**: `adb logcat -s SDL/APP` (filter on `perf:`).
- **iOS**: Xcode console.
### Render cost (1P vs 4P), headless and repeatable

The shots harness is a frame-timing rig as well as a screenshot tool: it
runs a real render loop (one `draw()` per 16 ms sim step, flat out, no
vsync), so wall-clock fps over a fixed sim length is a like-for-like
render-cost measurement. With `NEWTONIA_PERF_ALWAYS=1` the per-second
breakdown prints even when nothing is slow, which is what makes an A/B
between two fast configurations possible at all.

```sh
make NETPLAY=0                                   # any desktop build
S=shots/lens_stress.shot                         # 4P; lens on every screen
sed 's/players 4/players 1/' $S > /tmp/lens_1p.shot
for f in /tmp/lens_1p.shot $S; do
  echo "### $f"
  env SDL_AUDIODRIVER=dummy NEWTONIA_PERF_ALWAYS=1 \
      NEWTONIA_SHOT=/tmp/o.png NEWTONIA_SHOT_SCENE=$f \
      NEWTONIA_SHOT_SIZE=1280x720 \
      xvfb-run -a -s "-screen 0 1280x720x24" ./newtonia 2>&1 |
    grep "perf: fps" | tail -3
done
```

Reading the output: the ms figures are sums over the wall second, so
**per-frame cost is the field divided by that line's fps** — comparing
raw ms/sec between two runs at different frame rates is the easy mistake
(a slower config can show a *smaller* ms/sec for a phase simply because
it drew fewer frames). Drop the `invisible` lines from the scene for a
no-lens baseline; `game N` + `players N` on any scene covers the natural
worlds. Findings and the 1P-vs-4P table live in FOURPLAYER.md §5 O6.

Xvfb means **llvmpipe**, i.e. software rasterisation: fill-bound work
(the lens pass) is inflated relative to geometry, so treat absolute
shares as a low-end-GPU stress case and trust the *ratios* between
configurations rather than the percentages.

**Worked example — the late-generation collapse (2026-07-28).** A Moto G05
at generation 25 ran at 3-6 fps with `tick≈1070ms(max 269)` and
`draw≈25ms`: the split named the simulation immediately, and `max` (one
physics step) mattered more than the accumulated second. Cause was
`elastic_asteroid_collisions` testing every asteroid pair every step —
51,360 pairs at 321 asteroids, ~125 steps/s — to service the dozen
reflective rocks that generation has. Grid broad-phase fixed it (see
`Grid::query_neighbours`); the same device then reached generation 48 with
621 asteroids at 26-45 fps and `max` down to 16-51 ms. Two lessons for the
next report of this shape: **read `max`, not just the total** (a 10x win
showed there most clearly), and **suspect an all-pairs scan** whenever
`tick` grows faster than the object count.

- **Web**: the browser console — on a phone, attach remote DevTools
  (Android: `chrome://inspect/#devices` on a cabled desktop Chrome →
  *inspect* the tab; iOS: Safari's Develop menu).

### Env vars on Android (adb)

Android apps fork from zygote, so shell env never reaches them. Intent
extras named `NEWTONIA_*` are copied into the process env by
`NewtoniaActivity` instead:

```sh
adb shell am start -S -n org.newtonia/.NewtoniaActivity \
    --es NEWTONIA_BETA 1 --es NEWTONIA_START_GENERATION 9 --es NEWTONIA_ALL_WEAPONS 1
```

`-S` force-stops first — only a FRESH process reads the extras.

### Env vars on web (URL / localStorage)

`web_main.cpp` copies `NEWTONIA_*` URL query params — or, where the URL
isn't editable (the itch iframe), `localStorage` entries — into the env at
startup. Integer values only.

```
# directly-served build (e.g. the port-forward loop below):
http://localhost:8000/?NEWTONIA_BETA=1&NEWTONIA_START_GENERATION=9&NEWTONIA_ALL_WEAPONS=1

# itch: from the attached remote-DevTools console
localStorage.NEWTONIA_BETA = 1; localStorage.NEWTONIA_START_GENERATION = 9;
location.reload()          // localStorage.clear() to reset
```

Each applied knob logs `web: env NAME=VALUE (from URL/localStorage)`.

**Tight phone-web loop with no deploy** (needs emcc/tsc locally): `make
web`, `python3 -m http.server 8000 -d web/dist/play`, then in
`chrome://inspect` enable **Port forwarding** `8000 → localhost:8000`; the
phone's Chrome opens `http://localhost:8000` through the USB cable.

### Skipping levels on touch

The very top-right corner (x>0.85, y<0.15) is a skip-level tap on web and
Android — **only when `NEWTONIA_BETA` is set** (a working skip corner in a
normal game would let a stray tap cheat-flag the run). It synthesizes a
full n press+release, so it works on intro screens like the desktop key.
`adb shell input keyevent KEYCODE_N` works on Android regardless of the
gate.

### Running on an emulator or device (+ the Play Games attestation smoke test)

**Get a target attached** (`adb devices` should list it):
- *Physical device*: Developer options → USB debugging, plug in, accept the RSA prompt.
- *Emulator*: create an AVD from a **Google Play** system image. Play Games
  sign-in and server-side access need Google Play Services, so a plain
  "Google APIs" / AOSP image can **not** exercise identity attestation (it can
  still run the game and LAN/local play):
  ```sh
  sdkmanager "platform-tools" "emulator" "system-images;android-34;google_apis_playstore;x86_64"
  avdmanager create avd -n newtonia -k "system-images;android-34;google_apis_playstore;x86_64" -d pixel_6
  emulator -avd newtonia          # or Android Studio → Device Manager
  ```
  Then sign into a Google account inside the emulator (Settings → Passwords &
  accounts) so Play Games can authenticate.
- *Car (Android Automotive OS)*: the same flow on an automotive image —
  `system-images;android-33;android-automotive;x86_64`, device
  `automotive_1024p_landscape` (Android Studio → Device Manager → Automotive).
  CI boots the minified APK on exactly that image in `android.yml`'s
  `automotive-boot` job (`android/emulator_boot_check.sh`: installs, launches,
  checks it gets past GL + audio setup and stays resumed, saves a screenshot
  in the `android-automotive-boot` artifact).

**Build + install** (full toolchain — NDK + SDL2/SDL2_mixer siblings — per the
`### Android` build section in CLAUDE.md):
```sh
make android-install            # build the debug APK + adb install onto the attached target
# or install a CI artifact instead: adb install -r app-debug.apk   (from an android.yml run)
```

**Register the debug keystore's SHA-1 for a locally-built APK.** Play Games
matches *package name + signing SHA-1* against a registered OAuth Android
client, and only the **release / Play App Signing** SHA-1 is registered by
default. A locally-built APK is **debug-signed** (a different SHA-1), so Play
Games sign-in fails with `DEVELOPER_ERROR` ("Play Games not signed in — earns
held in memory" in logcat), and with no sign-in the phone fetches no name and
mints no server auth code → it sends an empty credential and the worker logs
`identity … platform=5 verified=false`. Fix: in **Google Cloud Console → APIs &
Services → Credentials → Create credentials → OAuth client ID → Android** (the
game's project — `717199808901`), add package `org.newtonia` + the debug SHA-1,
and make sure the test account is on the Play Games Services **testers** list.
The failing `SignInAuthenticator` logcat dump prints the exact SHA-1 to
register; or `keytool -list -v -keystore ~/.android/debug.keystore -alias
androiddebugkey -storepass android`. Play Store builds are unaffected (their
Play App Signing SHA-1 is already registered) — this is only for local/debug
installs. Give it a few minutes to propagate, then force-stop + relaunch.

**Play Games identity attestation smoke test** (NETPLAY.md V2). Prereqs: a
signal worker with the OAuth secrets set (`signal/README.md` — the beta worker
has them once master's `signal/` deploy has run, and Play Games needs BOTH
`PLAY_GAMES_OAUTH_CLIENT_ID`/`_SECRET` set with `--env beta`, not just the Steam
key), the debug SHA-1 registered (above), and **two** Google accounts (two
devices, or two accounts on one device). Launch each side pointed at the
beta relay with net debug on — Android delivers env via intent extras, and
`net:` lines are gated on `NEWTONIA_NET_DEBUG` (`-S` forces a fresh process so
the extras are read; see §5):
```sh
adb shell am start -S -n org.newtonia/.NewtoniaActivity \
    --es NEWTONIA_NET_DEBUG 1 \
    --es NEWTONIA_SIGNAL_URL wss://newtonia-signal-beta.gfmcc.workers.dev/ws
adb logcat -s SDL/APP | grep "net: identity"     # fallback if the tag differs: adb logcat | grep "net:"
```
HOST on one side, JOIN with the room code on the other. **Pass** = each side
logs the peer's *attested* identity and the lobby "HOSTED BY" / badge shows the
real name (not "PLAYER 1/2"):
```
net: identity attested name='<real Play Games name>' platform=ANDROID(5)
```
Negative cases degrade gracefully to the role label (never a crash): a build/
worker without the OAuth secret, a plain-AOSP emulator, or a not-signed-in
account all stay `net: identity` (claim) without the `attested` line.

**Last run: PASSED 2026-07-26**, alongside the equivalent Steam two-account
smoke (NETPLAY.md V1 §5.5). Both verifiers are live-verified; re-run this
procedure after any change to the credential mint, the worker's
`attest_identity` dispatch, or the per-platform verify modules.

## 6. What CI runs where

| Gate | Where |
|------|-------|
| Native build + `NEWTONIA_NET_SELFTEST` loopback | linux.yml, windows.yml on every push; every native deploy job |
| Xcode project compile with netplay vars (pbxproj regressions) | ios.yml |
| Web/Emscripten compile (only web-code gate — no emcc in dev containers) | web.yml |
| Xbox compile paths | xbox-dev.yml, xbox-console-smoke.yml |
| Worker unit + protocol tests (`signal/test/`) | deploy-signal.yml, as the deploy gate (prod on v* tags, beta worker on master pushes touching signal/) |
| Worker deploy | deploy-signal.yml (manual `npx wrangler deploy` still works — see signal/README.md) |
| **The e2e suite (§4) + both worker suites** | **e2e.yml, on every PR and every push to master** |

### The e2e suite in CI (e2e.yml)

One build job uploads the binary + `libdatachannel.so`; six shards download
it, boot their own local relay, and run their drivers. The lists live in
`test/e2e/ci_shard.sh`, not in the workflow, so the same split runs locally:

```sh
test/e2e/ci_shard.sh list                 # shard names
test/e2e/ci_shard.sh netplay-core         # one shard (boots its own relay)
test/e2e/ci_shard.sh all                  # everything, serially (~58 min)
```

Measured 2026-08-12 on 4 vCPU + llvmpipe, driver by driver: the suite is
~58 min serial, ~11 min per shard, ~15 min for the workflow. Notes that the
numbers came with, all of them load-bearing:

- **Drivers run one at a time inside a shard.** Two solo drivers in parallel
  cost nothing (309 s vs 424 s sequential, both passing), but four netplay
  drivers at once lost a shock bolt in one of them — `shock_net` passes alone
  in 54 s. Parallelism goes across shards, not inside one.
- **The shared relay is PLAIN** (no `FAKE_VERIFY`): `identity.sh` asserts an
  unattested claim stays unattested. `identity_attested.sh`,
  `identity_tick.sh` and `leaderboard.sh` stand up their own workers on their
  own ports, so they need no shared relay at all.
- **`RATE_HOST_LIMIT`/`RATE_JOIN_LIMIT` are widened** for it. `wrangler dev`
  sees no `CF-Connecting-IP`, so every socket shares the key `local` and
  production's 10 host-creates / 10 min would start refusing a shard's later
  drivers — which reads exactly like a protocol bug (§3).
- **Killing the `npx` wrapper leaves `workerd` holding :8787**, and the next
  boot dies with "Address already in use". `ci_shard.sh` takes the whole
  process tree down.
- **Each driver gets one retry**, and a driver that needed it is reported as
  `FLAKY … (passed on retry)` — a creeping flake stays visible rather than
  being laundered by the green tick. `leaderboard.sh` is the exception: it
  runs alone in its own shard on MASTER PUSHES ONLY, with no retry and a
  1500 s cap. It stands up
  its own board worker, plays six scenarios through it, and its S1 scoring
  spray retries until a fresh world actually scores — measured at 524 s,
  735 s, 886 s and once past 900 s on identical code. Sharing a shard meant
  that variance decided another shard's fate, and a retry meant doubling a
  15-minute run. Keeping it off pull requests holds the PR budget at ~15 min;
  the board protocol it exercises is also covered by the workers job's unit
  and protocol tests, which DO run on every PR.
- **A driver that stands up its own worker must not leak it.** Killing the
  npx wrapper leaves `workerd` holding the port, and the next attempt then
  binds nothing, silently talks to the PREVIOUS attempt's worker and inherits
  its database — leaderboard.sh's retry found the first attempt's rows
  already on the board. `ci_shard.sh` clears driver-owned workers between
  attempts, sparing the relay by PROCESS TREE (wrangler runs two workerd
  processes and only one carries the port, so matching on the port killed the
  relay and cascaded "no signal relay" through seven drivers).
- **`missile_net.sh`'s muzzle threshold is 2900, not 2800** (2026-08-13). A
  loaded runner produced one vanish at 2840 — 160 ms of flight, matching
  neither population: the grace-disabled bug logs 2990-3000, the closest real
  detonation on record is 2576. That middle ground is the delayed-INPUT case
  `ship.h`'s NET_DEPLOY_GRACE comment already calls out and accepts (deploy
  vanishes, reappears as the late echo, no desync). The real signature still
  has 90 ms of margin.
- `turnexpiry.sh` is **not** in any shard: it needs real Cloudflare TURN
  credentials and UDP egress (§4). The web drivers (§8) are not either — they
  need playwright, and the replay pair an emcc build (`web_promo_banner.mjs`
  self-serves the site and tsc output, no emcc).
- **A driver in no shard is a FATAL, not a gap.** `ci_shard.sh` checks that
  every `test/e2e/*.sh` appears in a shard list or in its `UNSHARDED` roster
  (each entry with the reason it is deliberately absent) before running
  anything. The lint exists because the gap happened: the four kick/ban
  drivers (`nseat_kick`, `nseat_anon`, `nseat_lobby_kick`,
  `nseat_lobby_mouse`) shipped present in the tree but listed nowhere, so no
  CI job ever ran them. They now live in `seats-and-soak` (the two that
  self-host a FAKE_VERIFY relay) and `lobby-and-lan` (the two that use the
  shard relay); those shards' 2026-08-12 wall-time balance predates the
  additions, so rebalance from fresh measurements if either starts crowding
  its neighbours.

## 7. Hardware-only checks

Things no headless rig covers — verify on device after a `netplay-v*` tag:

- **Steam Deck**: floating keyboard pops on CodeEntry (Steam build only),
  stick feel in lobby/menu, picker as fallback.
- **iOS**: soft keyboard code entry, share sheet, background/resume rejoin.
- **Android**: back button paths, soft keyboard, background/resume rejoin.
- **Cross-play**: browser <-> native against the production relay and TURN
  (the local relay hands out no TURN credentials).
- Controller navigation generally — synthetic controller events can't be
  injected under Xvfb, so lobby/menu pad handling is verified by pattern
  (mirrors of proven menu code) plus on-device feel.

### Replay recorder overhead on low-end Android (REPLAY.md open item)

The headless e2e prove the recorder is *correct*; only a real low-end phone
proves it's *cheap enough* — the last open item in REPLAY.md (mobile
overhead). One phone can't cover it: the recorder has three cost axes and no
single sub-$200 handset stresses all three. Two cheap devices between them do
(both bought 2026-07; add newer equivalents as they replace these):

| Device | SoC | RAM | Storage | Stresses |
|--------|-----|-----|---------|----------|
| **Moto E14** | Unisoc T606 (weakest current) | 2 GB, Android 14 **Go** | UFS 2.2 | CPU (10 Hz snapshot build) + RAM (buffer + whole-file Reader) + **lifecycle** (Go kills backgrounded apps hardest) |
| **Moto G05** | Helio G81 | 4 GB | **eMMC 5.1** | **storage-flush I/O** (the checkpoint appends — small slow writes) |

Counterintuitively the *cheaper* E14 has the *faster* storage (UFS), so it
does NOT exercise the flush-latency worry — the eMMC G05 is the only one that
does. Get the eMMC device for storage, the 2 GB Go device for everything else.

**Method (both devices).** Isolate the recorder's cost with an A/B — its
`perf: fps` contribution is the delta between recording on and off:

```sh
# Late-generation load (100+ asteroids is the worst case); KEYCODE_N marches
# levels fast (works on the intro screens too). NEWTONIA_* ride intent extras
# (see "Env vars on Android"); -S forces a fresh process that reads them.
# Recording defaults ON, but the device's INI may hold it off — force it.
adb shell am start -S -n org.newtonia/.NewtoniaActivity \
    --es NEWTONIA_BETA 1 --es NEWTONIA_START_GENERATION 9 --es NEWTONIA_REPLAY_ENABLE 1
adb shell input keyevent KEYCODE_N        # ... march to a dense generation, play
adb logcat -s SDL/APP | grep "perf:"      # capture the perf lines

adb shell am start -S -n org.newtonia/.NewtoniaActivity \
    --es NEWTONIA_BETA 1 --es NEWTONIA_START_GENERATION 9      # recording OFF (default)
# ... same play, same capture. The fps/tick delta vs the first run = recorder cost.
```

**No `perf:` lines is the pass, not a broken capture** — the report is gated
on the second's frame count falling under 55 fps (`GLGame::perf_report`), so
a fast device is silent. Two things do have to be ruled out before banking
that silence: that recording was actually on (grep the same `SDL/APP` tag for
`replay: recording started (run_id=…)`, or `adb shell run-as org.newtonia ls
-l files/replays/`), and that the extras were read at all (`-S`, and a
`NEWTONIA_START_GENERATION` that visibly lands proves the whole extras path).
If the ON run is silent the A/B is already decided — the OFF run can at best
also be silent, so the delta cannot exceed the threshold. Note too that
`perf_report` restarts its window on any frame gap over 500 ms (intros, state
handoffs, backgrounding), which is what keeps bogus `fps=0` lines out; it
can also swallow a hitch landing exactly on a level boundary, so the
subjective "no perceptible hitch" check still earns its place below.

**Per-device focus:**
- **E14 (durability / onPause budget):** background the app mid-run, then kill
  it from the task switcher; relaunch and confirm the replay plays back intact
  (`NEWTONIA_REPLAY_PLAY=last`, or the REPLAYS menu). Android Go suspends/kills
  most aggressively, so if the checkpoint flush fits *its* onPause window it
  fits everywhere. (This is the same guarantee the Xbox suspend-budget rule
  needs — REPLAY.md.) **Know what a killed file looks like before judging
  it:** `finalize()` never runs, so the header keeps its initial score,
  generation and duration and `FLAG_CLEAN` stays unset — expected, not a
  failure, and it gates only best-promotion (`maybe_promote_best`), never
  playback. A truncated final record is likewise a designed-for crash
  artifact the reader's walk simply stops at. So "intact" means playable up
  to roughly the moment of backgrounding: losing the seconds after the last
  flush is a pass, losing the run is the failure. Play it back *before*
  starting anything else — `NEWTONIA_REPLAY_PLAY=last` resolves to
  `current.nrp` while its header reads, but a new game rotates that to
  `recent.nrp` (and the zero-tick rule can delete it outright if the new
  game records nothing).
- **G05 (flush latency):** watch for a frame hitch landing exactly on a
  checkpoint flush — level clear, pause, focus loss — where a slow eMMC write
  would show. The bounded-append design means each flush is ~one level of
  records; the eMMC G05 is where that bound gets its on-device proof.

**Pass:** no perceptible hitch through play or at level boundaries, the on/off
`perf` delta stays below the ~55 fps report threshold (recorder below the
noise floor), and the E14 replay survives a switcher-kill. Green on both
closes the REPLAY.md mobile-overhead question on real low-end hardware. The
first field pass (2026-07-20, a mid-range Android) already came back clean;
these two devices extend it to the low end.

**E14: PASSED 2026-07-27.** Generation 13 with recording forced on — live,
not assumed: the file was watched playing back afterwards — logged **no
`perf:` lines at all**, i.e. it held ≥55 fps throughout. Per the note above
that also settles the A/B on its own, so the recording-off control run was
skipped as a formality. Durability green in the same session: force-quit
mid-run, and the replay played back after relaunch, so the background flush
fits Android Go's `onPause` window — the tightest one going. CPU, RAM and
lifecycle are therefore all confirmed on the weakest current SoC.
**G05: PASSED 2026-07-28**, closing the storage axis and with it the
REPLAY.md mobile-overhead question. No `perf:` lines through play or death
at generation 9 (recording confirmed on — a replay was watched back), the
replay survived a force-quit, and repeated background/resume cycles stayed
clean. On flush latency specifically, which is the only axis the E14's UFS
2.2 could not reach: ~50 level boundaries marched back to back with no
perceptible hitch, and — the case that actually matters — a normally
played level of ~3.6 minutes (2614 records banked over 2149 slots, ~100x
what a two-second level skip produces) cleared with no hitch at the
boundary. Rapid skipping
alone would NOT have proved this: it banks the smallest possible chunk, so
it tests flush frequency rather than flush size.

Two notes for anyone repeating it. A live recording reads `duration_ms=0`
— the header's tail is patched only at a clean stop, and the reader is
built to tolerate a header staler than the records behind it. Judge chunk
size by `records`, but note records EXCEED slots — events and effects
attach to the upcoming slot without advancing it, so 2614 records spanned
2149 slots here (~1.2x). `duration_ms` after a clean stop is the honest
play-time figure; the record count is the honest write-volume one. And
the perf logger cannot answer this on its own: its window restarts on any
frame gap over 500 ms, so a hitch landing exactly on a level boundary can
fall into a discarded window — the subjective check is load-bearing here,
not a formality.

## 8. Web build in a dev container (emcc + a real browser)

The web target was long the one platform a container could not build —
`web.yml` was "the only emcc gate". It can, with two workarounds for the
agent proxy. Worth the ten minutes whenever a change touches
`web_main.cpp`, IDBFS persistence, or anything whose failure mode is
browser-shaped.

### Install the SDK

```sh
git clone --depth 1 https://github.com/emscripten-core/emsdk.git ~/emsdk
cd ~/emsdk && ./emsdk install latest && ./emsdk activate latest
source ~/emsdk/emsdk_env.sh          # every shell that runs `make web`
```

### Work around the blocked port archives

`emcc` fetches SDL2/SDL2_mixer as GitHub **archive zips**, and the proxy
403s `github.com/*/archive/*` and `codeload.github.com` alike (plain `git`
and `raw.githubusercontent.com` are fine — that asymmetry is the whole
trick). Clone the ports at the exact tags the SDK asks for instead:

```sh
mkdir -p ~/ports && cd ~/ports
# tags come from upstream/emscripten/tools/ports/{sdl2,sdl2_mixer}.py
git clone -q --depth 1 -b release-2.32.10 https://github.com/libsdl-org/SDL.git       SDL-release-2.32.10
git clone -q --depth 1 -b release-2.8.0   https://github.com/libsdl-org/SDL_mixer.git SDL_mixer-release-2.8.0
```

Then one build with `EMCC_LOCAL_PORTS` to unpack them into the SDK cache:

```sh
export EMCC_LOCAL_PORTS="sdl2=$HOME/ports/SDL-release-2.32.10,sdl2_mixer=$HOME/ports/SDL_mixer-release-2.8.0"
make web
```

Two snags, both in the SDK rather than this repo, both one-line fixes to
`~/emsdk/upstream/emscripten/tools/ports/`:

- `sdl2_mixer.py` has no `SUBDIR`, which `EMCC_LOCAL_PORTS` requires —
  add `SUBDIR = 'SDL_mixer-' + TAG` next to `TAG`.
- With `EMCC_LOCAL_PORTS` still set, the parallel compile subprocesses each
  try to re-unpack the port and trip an `EM_CACHE_IS_LOCKED` assert. Once
  `cache/ports/{sdl2,sdl2_mixer}/` are populated, **unset it** and make the
  two `get()` functions skip their `ports.fetch_project(...)` call — the
  sources are already there, and the fetch is the only thing the proxy
  blocks. (mpg123 downloads fine; only the GitHub archives are refused.)

`make web` then works normally, and stays working — the cache persists.

### Drive it in a browser

Chromium is pre-installed (`/opt/pw-browsers`), but the npm `playwright`
package usually wants a newer build number than the image ships, so pass
the binary explicitly rather than running `playwright install`:

```sh
npm install playwright --no-save           # AT THE REPO ROOT (node_modules
                                           # is gitignored): these are ESM
                                           # drivers, so `import 'playwright'`
                                           # resolves from the SCRIPT's
                                           # directory upward — installing it
                                           # elsewhere and cd-ing there does
                                           # not work, and NODE_PATH is
                                           # CommonJS-only
python3 -m http.server 8099 --bind 127.0.0.1 -d web/dist/play &
CHROME=/opt/pw-browsers/chromium-1194/chrome-linux/chrome \
  node test/e2e/web_replay_tabkill.mjs     # tab-close durability
CHROME=/opt/pw-browsers/chromium-1194/chrome-linux/chrome \
  node test/e2e/web_replay_promote.mjs     # best-promotion regression
CHROME=/opt/pw-browsers/chromium-1194/chrome-linux/chrome \
  node test/e2e/web_promo_banner.mjs       # promo funnel: would-place bar,
                                           # store CTAs, /join routing
```

`web_promo_banner.mjs` is the odd one out: it needs NO emcc build and no
`http.server` — it serves `web/site/` itself (stubbing the board worker's
snapshot), compiles `main.ts` with tsc on demand, and drives the site
leaderboard's would-place bar, the game-over banner, and `/join` under
desktop/iPhone/Android user agents. It guards the `[hidden]`-vs-author-
`display` trap (the empty gold bar + COMPETE CTA that drew on every plain
visit, field 2026-08-27) by asserting COMPUTED visibility, and the
device-store routing that lives once in `web/site/store_route.js`
(the Android expectations track `ANDROID_PUBLIC` — public since
2026-09-14, so they assert the Play CTAs and /join's install-referrer
code — plus the zero-score no-rank-link case).

`web_replay_promote.mjs` guards a bug worth remembering: `copy_file` used a
64 KB stack buffer, and emscripten's default stack is 64 KB, so promoting a
run to `best.nrp` aborted the module. It hid because promotion skips
cheat-flagged runs and EVERY skip-level soak run is cheat-flagged — the
driver therefore plays a clean run with no skips. Build with
`EMCC_CFLAGS="-sASSERTIONS=2 -sSAFE_HEAP=1 -g2"` when chasing a trap: it
turns `index out of bounds` at some wasm offset into
`Aborted(stack overflow ... stack limits [0x00065da0 - 0x00075da0])`.

`launchPersistentContext(profileDir)` is what makes a returning player
testable: IDBFS lives in IndexedDB, so a fresh `newPage` on the same
profile is the same save, and deleting the profile dir is a fresh install
(how a driver would prove the replay default-ON flip reaches new installs
— a fresh profile must record with no pref set; the flip itself lives in
§5's `NEWTONIA_REPLAY_ENABLE` row and REPLAY.md's revised decision).

### Reading the game's files back out

IDBFS keeps one IndexedDB database named after the mount point, with an
object store `FILE_DATA` keyed by absolute path — so a driver can pull the
bytes out and hand them to the same checkers the native tests use:

```js
const db = await new Promise(res => {
  const r = indexedDB.open('/libsdl/cc.gfm/newtonia'); r.onsuccess = () => res(r.result); });
const store = db.transaction('FILE_DATA', 'readonly').objectStore('FILE_DATA');
const v = await new Promise(res => {
  const r = store.get('/libsdl/cc.gfm/newtonia/replays/current.nrp'); r.onsuccess = () => res(r.result); });
// v.contents is a Uint8Array -> write it to disk -> test/e2e/replay_check.py
```

**A file's presence proves nothing about its contents** — a 64-byte
`current.nrp` is a header with no records. Always run `replay_check.py` on
the bytes and read `last_slot` (slots are 10 Hz, so `last_slot/10` is
seconds of play persisted); that number is what distinguishes "saved the
run" from "saved the level boundary".

### The measurement that separates flushing from committing

Web writes are two-stage — a flush writes MEMFS, `FS.syncfs` commits to
IndexedDB on a later turn of the event loop — so "the data is missing"
has two very different causes. Force the hook by hand and vary only the
grace period before the close:

```sh
EXPLICIT=wait   node test/e2e/web_replay_tabkill.mjs   # 2.5 s before closing
EXPLICIT=nowait node test/e2e/web_replay_tabkill.mjs   # close immediately
```

Same code path, so a difference is entirely commit timing. Measured
2026-07-29: `wait` persisted 171 records (the whole 13.8 s run), `nowait`
26 (only up to the level boundary) — which is how we know the flush is
correct and no close-time hook can be made reliable. That result is why
the recorder flushes on a slot interval on web (`Recorder::record_delta`)
rather than trusting `pagehide`.

**Field-confirmed on Safari private browsing (2026-07-29)** once the
coalescer and the scaled interval shipped: no freeze through play, ESC to
menu or level clears, and no `FS.syncfs operations in flight` warning. The
container work sized the fix; only the browser that showed the bug can
close it.

### Replay end-states and crash artifacts (headless drivers)

Two conditions that only appear on files no CI test produces, both
reproducible with the Xvfb pattern from §4:

- **REPLAY ENDED (records ran out, no game over).** Record a run and
  ABANDON it (Esc to menu) so the file ends without a death, then play it
  back (`NEWTONIA_REPLAY_PLAY=current`) and outrun the recording. The card
  draws EXIT TO MENU; ENTER must return to the menu, not only ESC. Verify
  by screenshot — the process stays alive either way, so liveness proves
  nothing here.
- **Crash artifact header.** Play across a level boundary (a flush), then
  `kill -9` the process, and read the header with `replay_check.py`. A
  killed run never finalizes, so the check is whether the header still
  DESCRIBES the run: `score`/`generation`/`duration_ms` non-zero,
  `clean=0`. Comparing the same driver before and after a change is the
  useful form — the record count stays identical, so only the summary
  moves (2026-07-29: score 0/gen 0/dur 0 → score 31/gen 2/dur 4700 across
  52 records).

### Measuring replicated-ship rotation (the end-of-turn correction)

A replay ghost is a client with none of the setup: its records arrive at
the same 10 Hz cadence the wire uses, so any extrapolation artifact a
netplay client shows is reproducible from a file, single process, no
relay. The technique, used to size `NET_ROTATION_DAMP`:

1. Record a run of DELIBERATE turn/stop cycles — hold a rotate key ~1 s,
   then a full stop ~1 s, alternating. The artifact lives in the stop.
2. Play it back with a temporary trace printing the ghost's drawn facing
   (`Ship::facing` after `net_smooth_facing` — the reconcile rewinds
   `facing` and feeds the error back in, so `facing` IS what the player
   sees) and its `rotation_direction`, one line per 8 ms step.
3. Analyse per-step signed deltas around each rotating→stopped edge: how
   far the drawn facing continues in the turn's direction (lag being paid
   back) versus how far it travels BACKWARD (the visible correction).

Make the tuning constant env-overridable for the sweep and the whole
curve comes out of one recording. Measured 2026-07-29 over six cycles:

```
damp  reversal med  reversal max  fwd med  turn rate
 0.4         0.0°          1.3°    14.2°   2.25 deg/step
 0.6         0.0°          8.5°     7.0°   2.30
 0.8         4.2°         15.6°     0.0°   2.36
 1.0        11.4°         22.7°     0.0°   2.42
```

The turn-rate column is the check that matters as much as the reversal:
it barely moves, because the per-snapshot reconcile makes up whatever the
damping holds back. Damping changes WHERE the correction points, not how
fast the ship turns.
