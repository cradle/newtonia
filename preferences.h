#pragma once

#include <string>

// User preferences persisted to an INI file in the SDL pref path.
// Each setting has a sensible default; missing keys in the file are silently
// ignored so old preference files remain valid after new settings are added.

// Internal key codes match the unsigned-char values passed through the game's
// keyboard dispatch: printable ASCII (0–127) plus GLUT special keys encoded as
// 128 + GLUT_KEY_* (e.g. F1 = 129, F8 = 136, F11 = 139).

// Local co-op player cap (FOURPLAYER.md D1). Lives here because every
// per-player slot in the game — key bindings, options rows, pad registries —
// sizes off the preference slots.
const int MAX_PLAYERS = 4;

// The live local seat cap. Held at 2 through the Phase A dark launch
// (FOURPLAYER.md §3) and flipped to MAX_PLAYERS once every piece —
// renderer, joins, saves, pads, tests — had landed and been verified.
// Netplay seats are capped by NET_PLAYER_CAP below, independently.
const int LOCAL_PLAYER_CAP = MAX_PLAYERS;

// The live ONLINE seat cap — the Phase B dark-launch gate (FOURPLAYER.md
// §4), the netplay twin of LOCAL_PLAYER_CAP above. Held at 2 while the
// B1–B6 plumbing (NetPeer fan-out, PROTO 25, worker multi-join, lobby
// waiting room, per-seat resume, e2e) landed inert on the 2P wire, and
// flipped to MAX_PLAYERS at B7 with the whole chain verified. Shipping
// note: the production signal worker must carry the B3 multi-join
// protocol before a build with this cap reaches players (a pre-multi-join
// worker degrades every room to the classic single pair — safe, but 2P).
const int NET_PLAYER_CAP = MAX_PLAYERS;

// One game action's keyboard binding: up to two key aliases (slot 0 is the
// primary shown on the keymap, slot 1 an alternate; 0 = empty slot).
//
// INI compatibility both ways (Steam testers switch between the netplay and
// stable branches, which share preferences.ini): save_preferences() keeps the
// canonical line in the old single-value format ("p1_thrust=w") so OLDER
// builds still parse it, and writes the alternate on a separate
// "p1_thrust_alt=up" line older builds silently ignore ("none" = explicitly
// cleared). Loading, a bare single value replaces the primary and KEEPS the
// current (default) alternate — that is what every pre-multibind file
// contains, and clearing the alternate on upgrade would silently strip the
// arrow aliases from existing installs. A comma list ("thrust=w,up" /
// "w,none", no spaces) is also accepted for hand edits and sets the binding
// exactly as listed. Assigning a plain int replaces the whole binding (used
// by the P2 ctor defaults, which deliberately carry no arrows).
struct KeyBinding {
    int keys[2];
    KeyBinding(int primary = 0, int alt = 0) : keys{primary, alt} {}
    bool matches(unsigned char key) const {
        return (keys[0] != 0 && key == (unsigned char)keys[0]) ||
               (keys[1] != 0 && key == (unsigned char)keys[1]);
    }
    int primary() const { return keys[0]; }
};

struct PlayerKeys {
    // P1's directions carry the arrow keys as built-in alternates (encoded
    // 128 + GLUT_KEY_*, like the F-keys); the P2 ctor overrides assign bare
    // ints, which clears the alternates so arrows drive player 1 only.
    KeyBinding left               = {'a', 128 + 100}; // + left arrow
    KeyBinding right              = {'d', 128 + 102}; // + right arrow
    KeyBinding thrust             = {'w', 128 + 101}; // + up arrow
    KeyBinding shoot              = ' ';
    KeyBinding reverse            = {'s', 128 + 103}; // + down arrow
    KeyBinding mine               = 'x';
    KeyBinding next_weapon        = 'q';
    KeyBinding next_secondary     = 'c';
    KeyBinding boost              = 'e';
    KeyBinding teleport           = 't';
    KeyBinding help               = 129; // F1  (128 + GLUT_KEY_F1)
    KeyBinding toggle_rotate_view = 'v'; // P1 default; P2 default is ';' (set in ctor)
    // Camera zoom step keys — the touch zoom zones' keyboard twin: one
    // Options ZOOM step closer / wider per press (GLShip::step_zoom).
    // Each player takes the number-row pair above their cluster — P1 1/2
    // over Q/W, P2 8/9 over I/O (the ctor) — under ONE rule: the higher
    // digit zooms IN. The letters still free near WASD (r, z) don't pair,
    // f/t are the fullscreen toggle and teleport, and brackets sit on
    // P2's side of the keyboard.
    KeyBinding zoom_in            = '2';
    KeyBinding zoom_out           = '1';
    float keyboard_sensitivity = 1.0f;  // rotation speed multiplier
    float camera_smoothing     = 0.004f; // camera follow rate (0 = instant snap)
    bool  rotate_view          = true;  // camera follows this ship's heading
    // Camera zoom (the Options CAMERA sub-menu): visible-span scale in
    // tan-space over the classic 85-degree view — 1.0 IS that view, <1
    // sits closer, >1 sees more (Options steps 0.8..1.2). Cosmetic only:
    // quantum observation stays pinned to the classic view for everyone
    // (GLGame::is_point_faced_by_any_player).
    float camera_zoom          = 1.0f;
    // Speed-follow zoom amount, 0 (off) .. 1: the view widens with the
    // ship's speed on top of camera_zoom, eased on the sim clock
    // (GLShip::smooth_camera). Default SUBTLE (0.25, the Options row's
    // second step): a touch of lead room at speed, well under the point
    // where the widen reads as the camera moving on its own.
    float speed_zoom           = 0.25f;
};

// The Options ZOOM row's five steps, shared with the in-game touch zoom
// zones (GLShip::step_zoom) so a tap and the menu can never disagree about
// what a step is. Index 2 (1.0) is the classic view.
static const int CAMERA_ZOOM_STEPS = 5;
extern const float CAMERA_ZOOM_VALUES[CAMERA_ZOOM_STEPS];
extern const char *const CAMERA_ZOOM_LABELS[CAMERA_ZOOM_STEPS];
// Nearest step to a stored camera_zoom (a hand-edited INI lands on one).
int camera_zoom_index(float value);

struct GeneralKeys {
    int pause                = 'p';
    int menu                 = 27;  // Escape
    int add_player2          = 13;  // Return
    int toggle_friendly_fire = 'g';
    int skip_level           = 'n';
    int toggle_debug_grid    = 'b';
    int time_speed_up        = '=';
    int time_slow_down       = '-';
    int time_reset           = '0';
    int toggle_fullscreen    = 'f';
};

struct Preferences {
    bool fullscreen          = true;   // desktop only; ignored on mobile/web
    // Which fullscreen, when fullscreen is set (desktop, the Options WINDOW
    // MODE row, port_display.h): false = FULLSCREEN (exclusive on Windows,
    // the fullscreen Space on macOS), true = BORDERLESS (a frameless window
    // over the screen at its own mode). A separate key beside fullscreen so
    // an older build reading the INI still opens fullscreen or windowed as
    // the player left it; the F / Alt+Enter toggle returns to this kind.
    bool borderless          = false;
    bool rotate_view         = true;   // LEGACY global (pre-per-player): only a
                                       // migration/downgrade seed now — the game
                                       // reads PlayerKeys::rotate_view per player
    // Players damage each other. OFF for new installs (2026-10-08); an
    // existing INI keeps whatever it holds — the Options row can change it.
    bool friendly_fire       = false;
    // Render height where the build can change it (NEWTONIA_PORT_RESOLUTION,
    // port_display.h — the desktop builds and the Xbox UWP port): 0 = the
    // screen's native size, else 720/1080/1440/2160 lines, width following
    // the window's aspect. Desktop defaults to native, which is what it has
    // always drawn; the console to 1080, what IT has always drawn (its GLES2
    // path can't fill a 4K TV at frame rate). Ignored everywhere else.
#if defined(_GAMING_XBOX)
    int  render_height       = 1080;
#else
    int  render_height       = 0;
#endif
    // Hosting policy (FOURPLAYER.md O3): may players the signalling worker
    // could not vouch for take a seat? Default YES, which is the behaviour
    // that always existed. NO refuses every peer the worker did not attest
    // as bannable — an attested name or an account ban token
    // (net_identity_bannable; Xbox and iOS pilots pass on the token
    // alone) — at the two points a handshake
    // first says who answered — the waiting room and the mid-game rejoin
    // door. Note this is strict by design: a room of desktop builds attests
    // nobody, so turning it off there closes the room to everyone.
    bool allow_anonymous     = true;
    // Touch input method (the Options INPUT row on touch layouts): false =
    // TWO HANDS, the classic layout — left-half joystick, right-hand
    // shoot/mine/boost buttons; true = ONE HAND — the whole screen is one
    // slightly larger joystick resting centred just below the ship, a tap
    // fires the primary and a long press the secondary (touch_controls.h,
    // the one-hand gesture layer). Desktop/controller input is untouched;
    // the flag only matters where the touch OSD runs. STRUCT default false
    // = what every install before 2026-09-13 played on and what an INI
    // without the key still means; a NEW install starts on ONE HAND
    // (load_preferences, first_launch_defaults).
    bool touch_one_hand      = false;
    // Handedness (the Options HANDEDNESS row, touch layouts): 0 = LEFT,
    // 1 = CENTRE (the struct default — the layouts as originally shipped,
    // and what an INI without the key means), 2 = RIGHT (a NEW install's
    // start, with ONE HAND above). One hand:
    // LEFT/RIGHT rest the stick's resting ring where that thumb
    // naturally sits, near its screen edge; CENTRE keeps it centred.
    // LEFT additionally MIRRORS the inputs to the left
    // (touch_layout_mirrored, touch_controls.h): in one hand the pause
    // circle and zoom column, in TWO HANDS the whole layout — stick on
    // the right half, shoot/mine/boost on the left, pause and zoom
    // crossing with them (CENTRE and RIGHT are both the classic
    // right-handed arrangement there).
    int  touch_handedness    = 1;
    // Touch controls help card: latched once the card has auto-shown (the
    // first ONE HAND game — those gestures are invisible, unlike the
    // two-hand buttons). The pause screen's CONTROLS band reopens it any
    // time on either layout (GLGame::touch_help_*). Roams with the INI;
    // old builds ignore the unknown key.
    bool touch_help_done     = false;
    // Boost discoverability: the in-game "boost with e" hint keeps
    // appearing (on the F1 hint's alternate flash phase) until the pilot
    // has actually boosted once — GLShip latches this on the first boost
    // from any input path and saves. Roams with the INI; old builds
    // ignore the unknown key.
    bool boost_hint_done     = false;
    // The first-time pilot's tutorial (tutorial.h): while false the main
    // menu is the new-player START SCREEN — the full menu with a TUTORIAL
    // row on top and no STATS or REPLAYS row (Menu::new_player_) — and either finishing the tutorial,
    // flying into its skip beacon, or picking NEW GAME latches this true
    // for good. STRUCT default TRUE: an
    // INI without the key belongs to an install that has already played
    // (the old-install rule every new key follows here), so a veteran is
    // never sent back to school by an upgrade; a NEW install starts false
    // (first_launch_defaults). NEWTONIA_TUTORIAL=0/1 overrides the menu's
    // reading of it (test drivers, screenshots) without touching the file.
    bool tutorial_done       = true;
    // Auto-record replays (REPLAY.md). Default ON since 2026-07-28: the
    // low-end field pass cleared the recorder on real hardware across all
    // four axes (Moto E14 for CPU/RAM/lifecycle, Moto G05 for storage
    // flush — TESTING.md §7), which was the condition the original
    // record-silently design was held back on.
    //
    // Flipping the default alone is deliberately the WHOLE migration.
    // save_preferences() writes every key, so anyone who has already
    // launched the game carries an explicit `auto_record_replays=0` from
    // the old default and keeps it; only a fresh install (no INI, or one
    // predating the key) takes the new default. A migration marker to
    // sweep those zeros to ON was considered and rejected — it would
    // override exactly the people the rule is meant to leave alone.
    //
    // Reachable from Options ("RECORD REPLAYS", last row); NEWTONIA_REPLAY_ENABLE
    // forces it on and NEWTONIA_REPLAY_DISABLE off, both overriding the
    // pref. The recorder checks the result at game start
    // (GLGame::replay_start).
    bool auto_record_replays = true;
    // How a qualifying new personal best is handled at game over
    // (LEADERBOARD.md). ON (ASK) offers "UPLOAD TO LEADERBOARD?" — the
    // per-run opt-out; OFF (AUTO) uploads it straight away, showing the
    // same UPLOADING/UPLOADED status text on the card. Never "don't
    // upload": the LEADERBOARD screen's explicit upload action also
    // always works.
    bool leaderboard_prompts = true;
    int  window_width        = 800;    // last windowed resolution (desktop only)
    int  window_height       = 600;
    float star_density       = 1.0f;   // star-count multiplier; user-editable in INI
    // 3D layered starfield (Options VIDEO -> PARALLAX): ON (default) draws the
    // multi-depth rear + foreground star layers; OFF flattens all stars onto a
    // single fixed plane behind game objects in render order (no front layers).
    bool  parallax           = true;
    // HUD SIZE (Options, desktop list): a multiplier on the in-game HUD
    // text — LEVEL, score, lives, the weapons list, the countdowns and the
    // bottom hint row — for big or far-away screens (field, 2026-09-18: a
    // 4K display, where the classic sizes read too small). 1 = the classic
    // size, the floor; Overlay::hud_fit caps the effective value per
    // viewport so the top row still fits, and the touch layout ignores it
    // (its buttons are placed off the classic HUD stack). User-editable
    // in the INI, 1..1.75 (the Options steps' range; out of range keeps
    // the default).
    float hud_scale          = 1.0f;
    // AUDIO sub-menu (Options): overall mixer level, and the music level
    // relative to it (title stream + the intro/pause tune loops — see
    // audio_volume.h for what each covers). 0..1; both default full, the
    // behaviour that always existed, so a missing key changes nothing.
    float master_volume      = 1.0f;
    float music_volume       = 1.0f;
    // Haptics (haptics.h): phone vibration on touch, controller rumble on a
    // pad. On by default; the AUDIO sub-menu's VIBRATION row turns it off.
    bool  vibration          = true;
    bool  lan_visible        = true;   // broadcast this host on the local network
                                       // (NETPLAY.md LAN play): when false the lobby
                                       // and mid-game re-host skip the UDP beacon +
                                       // TCP blob listener, so the machine is never
                                       // discoverable — the relay/manual flows are
                                       // untouched. INI-only (no Options row).
    std::string signal_url;            // netplay room server override (empty = baked default)
    std::string last_hosted_code;      // last room code this install hosted — the
                                       // lobby's clipboard auto-join refuses it, so a
                                       // killed-and-relaunched host can't walk into its
                                       // own dead room (typing it manually still works)
    // Per-player key bindings + camera scalars, slot 0 = player 1. The ctor
    // gives slot 1 the IJKL layout and ships slots 2–3 keyboard-inert
    // (FOURPLAYER.md D3: P3/P4 join by controller; empty bindings match
    // nothing, and p3_*/p4_* INI lines can still hand-bind them). NOTE for
    // downgrades: an older build rewriting the INI drops the p3_/p4_ lines —
    // the whole-file rewrite in save_preferences() only writes slots it
    // knows about.
    PlayerKeys  player_keys[MAX_PLAYERS];
    GeneralKeys general_keys;

    Preferences(); // sets slot 1 to player-2 defaults, clears slots 2-3's keys
};

// Returns the star-count multiplier from g_prefs (clamped to a safe range).
float star_density_scale();

// Canonical lowercase name for a named special key ("space", "escape",
// "left", ...), NULL when the code has no name (printable ASCII, F-keys and
// the decimal fallback are handled by the callers). THE one code→name table:
// the INI serializer/parser and the keymap HUD's labels all read it, so a
// new special key is added here once.
const char *special_key_name(int key);

// Populate g_prefs from disk.  Call once at startup (after the pref path is
// available, i.e. after IDBFS sync on web).  Returns defaults when no file
// exists or a key is absent — the STRUCT defaults, which are deliberately
// the values an OLD install played on, so a key an older build never wrote
// reads back as the layout that install had. A NEW install (no INI and no
// other game file in the pref path — see preferences.cpp's
// kPlayerDataEntries) instead starts on the new-install defaults (ONE HAND,
// RIGHT) and has them written to the INI on the spot, so the decision is
// made exactly once per install. `startup` false is a PEEK: read the file
// as-is, never decide first launch and never write — for the side loads
// (the shot/video harnesses, the signal self-test) that only want an INI
// override and must leave player data untouched.
void load_preferences(bool startup = true);

// True after a load_preferences() that found a fresh install and applied
// the new-install defaults (this process only; not persisted).
bool preferences_first_launch();

// Write g_prefs to disk immediately.  On web, also flushes to IndexedDB.
// A no-op while explicit read-only mode is active (switched on by
// set_preferences_read_only(true) in the offline shot/video harnesses), so
// scene overrides poked into g_prefs can never leak to disk.
void save_preferences();

// Suppress (or re-enable) all writes from save_preferences(). Switched on
// explicitly by name in the offline harnesses — load_preferences(false) itself
// leaves saving enabled so ports that peek at startup can still save later.
void set_preferences_read_only(bool read_only = true);

// Global preferences instance.  Read/write it directly; call save_preferences()
// to persist changes.
extern Preferences g_prefs;
