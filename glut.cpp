// Desktop-only entry point. Android uses android_main.cpp; web uses web_main.cpp.
#if !defined(__ANDROID__) && !defined(__EMSCRIPTEN__)

#include <stdlib.h> // For EXIT_SUCCESS
#include <time.h>   // For time()

#include <SDL.h>
#include <SDL_mixer.h>

#include "pad.h"
#include "keyboard_seen.h"
#include "startup_trace.h"
#include "steam_input.h"
#include "state_manager.h"
#include "asteroid.h"
#include "typer.h"
#include "preferences.h"
#include "shot_scene.h"
#include "video_capture.h"
#include "state.h"
#include "touch_controls.h"
#include "net_transport.h"
#include "net_signal.h"
#include "net_identity.h"
#include "achievements.h"
#include "presence.h"
#include "invites.h"
#include "world_sound.h"

// gl_compat.h pulls in GLUT (for window management) and gles2_compat.h
// (for the VBO/VAO/shader shim that replaces all legacy GL calls).
#include "gl_compat.h"
#include "mat4.h"
#include "replay.h"
#include "port_display.h"
#include "render_target.h"

#include <cstdio>
#include <csignal>
#include <string>
#include <cstring>

#ifdef __APPLE__
// CGL is needed for VSync configuration only.
#include <OpenGL/OpenGL.h>
extern "C" void activate_app_macos();
extern "C" void enable_game_mode_macos();
extern "C" void set_native_fullscreen_macos(int want_fullscreen);
extern "C" int is_native_fullscreen_macos();
extern "C" void install_macos_focus_observer(void (*lost)(), void (*gained)());
extern "C" void macos_lower_cover_window();
extern "C" void macos_restore_cover_window(int still_covering);
#endif

#ifdef __linux__
// GLX lets us retrieve the X11 Display/drawable so we can poll keyboard focus.
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <X11/Xatom.h>
// XInput2 for the direct touchscreen listener (Steam Deck) — see
// touch_listener_init below.
#include <X11/extensions/XInput2.h>
static void activate_window_x11();
#endif
// On Windows, <windows.h> is already pulled in by gl_compat.h.

// Glut callbacks cannot be member functions. Need to pre-declare game object
StateManager *game;

// The SDL pad backend's table (pad.h): the opened handles and their
// instance ids, which ARE the game's PadIds on this path. One -1 per slot:
// 0 is a VALID SDL instance id. Beside the Steam Input backend
// (steam_input.h) it holds only pads Steam does NOT present — Steam's own
// virtual gamepads are skipped (pad_sdl_device_is_steam_virtual), so a
// pad never arrives twice.
SDL_GameController *controllers[MAX_PLAYERS] = {};
SDL_JoystickID controller_ids[MAX_PLAYERS] = {-1, -1, -1, -1};
bool ENABLE_AUDIO = true;

int last_render_time;
#if defined(__APPLE__) || defined(__linux__)
static bool s_needs_activation = true;
static int  s_activation_retries = 0;
void activate_app_timer(int);
// Bring our window to the front and give it keyboard focus: NSApp
// activation on macOS, an EWMH activation request on Linux.
static void activate_app() {
#ifdef __APPLE__
  activate_app_macos();
#else
  activate_window_x11();
#endif
}
#endif
#ifdef __APPLE__
// The window mode the game launches into (port_display.h), when it is not
// WINDOWED. We defer the transition until the window is on screen (handled
// in draw()), since toggleFullScreen: is unreliable before the app has
// finished launching.
static int s_launch_window_mode = -1;
void hide_cursor_after_fullscreen(int);
#endif
#ifdef _WIN32
// Windows FULLSCREEN switches the display mode (see apply_exclusive_display);
// set when that has to be redone, and done between frames in draw().
static bool s_win_display_pending = false;
static void win_apply_display_pending();
static int  win_desktop_height();
#endif
static int s_window_mode = PORT_WINDOW_WINDOWED;   // what is on screen
static void apply_window_mode(int want);

static int s_last_frame_draws = 0, s_last_frame_segs = 0;

static void draw_tap_debug();
static void draw_pads_loading();

// The Options RESOLUTION row (port_display.h). The window is s_win_w x
// s_win_h; the game is handed s_render_w x s_render_h, which differs only
// while Preferences::render_height asks for a height the window isn't — then
// the game draws into a RenderTarget of that size, scaled up onto the
// window by draw(). Only smaller: a taller pick draws at the window's size
// (port_render_max_height). Every viewport and projection the game sets up is sized from
// what resize() hands it, so nothing else needs to know.
static int s_win_w = 0, s_win_h = 0;
static int s_render_w = 0, s_render_h = 0;
static int s_applied_height = -1;        // the render_height in force
static bool s_resolution_pending = false;

static void apply_render_size() {
  int want = g_prefs.render_height;
  int rw = s_win_w, rh = s_win_h;
  bool ok = true;
  if (want > 0 && want < s_win_h && s_win_w > 0) {
    rh = want;
    rw = (int)((long long)s_win_w * want / s_win_h);
    ok = RenderTarget::ensure(rw, rh);
  } else {
    RenderTarget::release();
  }
  if (!ok) {
    // Back to the size in force before, and the setting with it, so the
    // row and the next launch match what is on screen (the menu shows a
    // notice). Only a size that was working comes back: at launch, native.
    port_render_resolution_failed(want);
    g_prefs.render_height = s_applied_height > 0 ? s_applied_height : 0;
    save_preferences();
    if (g_prefs.render_height > 0 && g_prefs.render_height < s_win_h) {
      rh = g_prefs.render_height;
      rw = (int)((long long)s_win_w * rh / s_win_h);
      if (!RenderTarget::ensure(rw, rh)) {
        g_prefs.render_height = 0;
        save_preferences();
        rw = s_win_w; rh = s_win_h;
      }
    } else {
      rw = s_win_w; rh = s_win_h;
    }
  }
  s_applied_height = g_prefs.render_height;
  s_render_w = rw;
  s_render_h = rh;
  Typer::resize(rw, rh);
  // Size the touch OSD layout too: only the shot/video harness reshapes
  // did this, so an interactive NEWTONIA_FORCE_TOUCH run drew the OSD
  // with zero-sized geometry — invisible buttons. Harmless off touch
  // (drawing still gates on touch_osd_enabled()).
  touch_controls_resize(rw, rh);
  if (game) game->resize(rw, rh);
}

void port_render_resolution_changed() { s_resolution_pending = true; }

void port_render_size(int *w, int *h) {
  if (s_render_w > 0) {
    *w = s_render_w;
    *h = s_render_h;
  } else {  // the shot/video harnesses, which never go through resize()
    *w = glutGet(GLUT_WINDOW_WIDTH);
    *h = glutGet(GLUT_WINDOW_HEIGHT);
  }
}

// Nothing above the window's own height: rendering bigger and scaling down
// through one linear blit drops the game's one-pixel lines (a 4K render on
// an 800-line window broke the menu text up), so a taller pick draws at the
// window's size and the Options line says so, as on the console.
int port_render_max_height() {
#ifdef _WIN32
  // Exclusive FULLSCREEN changes the display to the pick, so the limit is
  // the screen's own (desktop) mode, not the window it is in right now.
  if (s_window_mode == PORT_WINDOW_FULLSCREEN) {
    int dh = win_desktop_height();
    if (dh > 0) return dh;
  }
#endif
  int w = 0, h = 0;
  port_render_size(&w, &h);
  return s_win_h > 0 ? s_win_h : h;
}

extern bool is_fullscreen;
bool port_render_windowed() { return !is_fullscreen; }

void draw() {
  if (!game) return;
  if (s_resolution_pending) {
    s_resolution_pending = false;
#ifdef _WIN32
    // In exclusive FULLSCREEN the RESOLUTION pick is the display mode.
    if (s_window_mode == PORT_WINDOW_FULLSCREEN) s_win_display_pending = true;
#endif
    apply_render_size();
  }
#ifdef _WIN32
  win_apply_display_pending();
#endif
  int current_time = glutGet(GLUT_ELAPSED_TIME);
  last_render_time = current_time;
  RenderTarget::bind();
  game->draw();  // StateManager::draw zeroes the dbg counters at entry
  s_last_frame_draws = g_gles2_dbg_draws;
  s_last_frame_segs  = g_gles2_dbg_line_segs;
  draw_tap_debug();
  draw_pads_loading();
  RenderTarget::present(s_win_w, s_win_h);
  glutSwapBuffers();
  // A Steam join accepted while the game is already running (steam://run into
  // an already-open game) does not bring us to the front. Drain the request
  // each frame; on macOS and Linux re-run the activate/retry cycle so our
  // window rises above Steam. (Windows Steam focuses the game itself, so
  // the drained request is a harmless no-op there.)
  if (Invites::take_focus_request()) {
#if defined(__APPLE__) || defined(__linux__)
    s_needs_activation = true;
#endif
  }
#if defined(__APPLE__) || defined(__linux__)
  // Activate after the first rendered frame so the window is on screen before
  // we request focus (a 0ms timer fires before the window is visible), then
  // once more 200 ms later — twice total. activate_app() re-raises the
  // window every call, so hammering it for seconds yanks focus back if the
  // user alt-tabs away right after launch; two quick attempts get us in
  // front without fighting the user after that. Linux needs it at launch
  // too: freeglut's bare X11 window carries no startup-notification id and
  // no _NET_WM_USER_TIME, so a launch from Steam (another app active) hits
  // the desktop's focus-stealing prevention and opened behind Steam,
  // unfocused (field, 2026-09-07) — see activate_window_x11.
  if (s_needs_activation) {
    s_needs_activation = false;
    s_activation_retries = 0;
    activate_app();
    glutTimerFunc(200, activate_app_timer, 0);
  }
#endif
#ifdef __APPLE__
  // Enter the saved window mode once the window is actually on screen.
  if (s_launch_window_mode >= 0) {
    int mode = s_launch_window_mode;
    s_launch_window_mode = -1;
    apply_window_mode(mode);
  }
#endif
}

int old_x = 50;
int old_y = 50;
int old_width = 800;
int old_height = 600;
bool is_fullscreen = false;
bool cursor_hidden = false;

#ifdef __APPLE__
void hide_cursor_after_fullscreen(int);
#endif

void set_cursor_hidden(bool hide) {
  if (!hide && !cursor_hidden) return;
  cursor_hidden = hide;
  if (hide) {
#ifdef __APPLE__
    glutSetCursor(GLUT_CURSOR_LEFT_ARROW);
#endif
    glutSetCursor(GLUT_CURSOR_NONE);
  } else {
    glutSetCursor(GLUT_CURSOR_LEFT_ARROW);
  }
}

// ---- Window mode: the Options WINDOW MODE row and the F / Alt+Enter toggle
// (port_display.h for what each mode means on each platform). ----

#if defined(_WIN32) || defined(__APPLE__)
#  define NEWTONIA_HAS_BORDERLESS 1
#endif

// The mode the saved preferences ask for.
static int pref_window_mode() {
  if (!g_prefs.fullscreen) return PORT_WINDOW_WINDOWED;
#if defined(NEWTONIA_HAS_BORDERLESS)
  if (g_prefs.borderless) return PORT_WINDOW_BORDERLESS;
#endif
  return PORT_WINDOW_FULLSCREEN;
}

int port_window_modes(const int **modes) {
#if defined(NEWTONIA_HAS_BORDERLESS)
  static const int m[] = {PORT_WINDOW_FULLSCREEN, PORT_WINDOW_BORDERLESS,
                          PORT_WINDOW_WINDOWED};
#else
  // Linux: the window manager's fullscreen state is already a frameless
  // window at the screen's own mode, so a BORDERLESS step would draw the
  // same thing, and an undecorated window sized to the screen stays under
  // the desktop's panels. Two steps only.
  static const int m[] = {PORT_WINDOW_FULLSCREEN, PORT_WINDOW_WINDOWED};
#endif
  *modes = m;
  return (int)(sizeof(m) / sizeof(m[0]));
}

int port_window_mode() { return s_window_mode; }

// Launched from Steam's TV interface — Big Picture (SteamTenfoot) or the
// gamescope session of the Deck's Gaming Mode and SteamOS (SteamGamepadUI).
// There a window is never what the player wants, so a saved WINDOWED opens
// FULLSCREEN for that launch, without overwriting the saved choice (a Deck
// in Desktop Mode, or the same PC launched from the desktop, keeps it).
static bool steam_tv_launch() {
  const char *bp = getenv("SteamTenfoot");
  const char *ui = getenv("SteamGamepadUI");
  return (bp && bp[0] == '1') || (ui && ui[0] == '1');
}

// Inside gamescope (the Deck's Gaming Mode, SteamOS): the compositor shows
// the game full screen whatever it asks for, so a window mode means nothing
// there. Big Picture on a desktop is still a desktop, and keeps the row.
static bool gamescope_session() {
  const char *ui = getenv("SteamGamepadUI");
  const char *gs = getenv("GAMESCOPE_WAYLAND_DISPLAY");
  const char *de = getenv("XDG_CURRENT_DESKTOP");
  return (ui && ui[0] == '1') || (gs && gs[0])
      || (de && strcmp(de, "gamescope") == 0);
}

bool port_window_mode_offered() { return !gamescope_session(); }

#ifdef _WIN32
// FULLSCREEN on Windows is exclusive: freeglut's glutFullScreen() is
// already a frameless window over the monitor (what BORDERLESS is), so on
// top of it the display itself switches to the RESOLUTION pick — the
// monitor scales the picture instead of our blit, the classic exclusive
// mode. NATIVE (or a pick the monitor has no mode for) keeps the desktop
// mode, where FULLSCREEN and BORDERLESS draw the same picture and differ
// only in FULLSCREEN minimising while another app is in front. The change
// is CDS_FULLSCREEN, which Windows undoes by itself if the process dies.
static bool  s_display_changed = false;
static WCHAR s_display_device[CCHDEVICENAME] = {0};

static HWND game_hwnd() {
  HDC dc = wglGetCurrentDC();
  return dc ? WindowFromDC(dc) : NULL;
}

static bool game_monitor(HWND h, MONITORINFOEXW *mi) {
  mi->cbSize = sizeof(*mi);
  return GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST),
                         (MONITORINFO *)mi) != 0;
}

static void cover_monitor(HWND h) {
  MONITORINFOEXW mi;
  if (!game_monitor(h, &mi)) return;
  const RECT &r = mi.rcMonitor;
  SetWindowPos(h, HWND_TOP, r.left, r.top, r.right - r.left, r.bottom - r.top,
               SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
}

static void restore_display() {
  if (!s_display_changed) return;
  s_display_changed = false;
  ChangeDisplaySettingsExW(s_display_device, NULL, NULL, 0, NULL);
}

static int win_desktop_height() {
  HWND h = game_hwnd();
  MONITORINFOEXW mi;
  DEVMODEW dm;
  ZeroMemory(&dm, sizeof(dm));
  dm.dmSize = sizeof(dm);
  if (!h || !game_monitor(h, &mi) ||
      !EnumDisplaySettingsW(mi.szDevice, ENUM_REGISTRY_SETTINGS, &dm))
    return 0;
  return (int)dm.dmPelsHeight;
}

static void apply_exclusive_display() {
  HWND h = game_hwnd();
  MONITORINFOEXW mi;
  if (!h || !game_monitor(h, &mi)) return;
  DEVMODEW desk;
  ZeroMemory(&desk, sizeof(desk));
  desk.dmSize = sizeof(desk);
  if (!EnumDisplaySettingsW(mi.szDevice, ENUM_REGISTRY_SETTINGS, &desk)) return;
  int want = g_prefs.render_height;
  DEVMODEW best;
  ZeroMemory(&best, sizeof(best));
  bool found = false;
  if (want > 0 && want < (int)desk.dmPelsHeight) {
    // That height at the desktop's aspect if the monitor has it, else the
    // nearest width; the highest refresh rate among equals.
    long target_w = (long)desk.dmPelsWidth * want / (long)desk.dmPelsHeight;
    DEVMODEW dm;
    ZeroMemory(&dm, sizeof(dm));
    dm.dmSize = sizeof(dm);
    for (DWORD i = 0; EnumDisplaySettingsW(mi.szDevice, i, &dm); i++) {
      if ((int)dm.dmPelsHeight != want || dm.dmBitsPerPel < 32) continue;
      long dw = labs((long)dm.dmPelsWidth - target_w);
      long bw = labs((long)best.dmPelsWidth - target_w);
      if (!found || dw < bw ||
          (dw == bw && dm.dmDisplayFrequency > best.dmDisplayFrequency)) {
        best = dm;
        found = true;
      }
    }
  }
  if (found) {
    best.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL |
                    DM_DISPLAYFREQUENCY;
    LONG r = ChangeDisplaySettingsExW(mi.szDevice, &best, NULL, CDS_FULLSCREEN,
                                      NULL);
    if (r == DISP_CHANGE_SUCCESSFUL) {
      s_display_changed = true;
      wcsncpy(s_display_device, mi.szDevice, CCHDEVICENAME - 1);
      std::cout << "window mode: display at " << (unsigned)best.dmPelsWidth
                << "x" << (unsigned)best.dmPelsHeight << " "
                << (unsigned)best.dmDisplayFrequency << " Hz" << std::endl;
    } else {
      std::cout << "window mode: display switch to " << want
                << " lines refused (" << (long)r << "), keeping the desktop mode"
                << std::endl;
      restore_display();
    }
  } else {
    restore_display();  // NATIVE, or a height this monitor has no mode for
  }
  cover_monitor(h);
}

// Between frames: the frameless window freeglut made last frame now sits on
// the monitor, so the display can change under it and the window be laid
// over the result.
static void win_apply_display_pending() {
  if (!s_win_display_pending) return;
  s_win_display_pending = false;
  if (s_window_mode == PORT_WINDOW_FULLSCREEN) {
    apply_exclusive_display();
  } else {
    restore_display();
    HWND h = game_hwnd();
    if (h && s_window_mode == PORT_WINDOW_BORDERLESS) cover_monitor(h);
  }
}
#endif // _WIN32

#ifdef __APPLE__
// macOS moves one state at a time: its fullscreen Space is animated and has
// to be fully left before GLUT's cover-the-screen fullscreen (BORDERLESS)
// can take the window, and GLUT's must be left before the Space is entered.
// A timer polls the Space's exit; s_macos_gen drops a stale chain when the
// mode changes again mid-way.
static bool s_macos_glut_cover = false;  // glutFullScreen() in force
static bool s_macos_leaving = false;     // a Space exit is animating
static int  s_macos_gen = 0, s_macos_polls = 0;

static void macos_window_step(int gen) {
  if (gen != s_macos_gen) return;
  bool in_space = is_native_fullscreen_macos() != 0;
  if (s_macos_leaving) {
    if (in_space && ++s_macos_polls < 50) {
      glutTimerFunc(100, macos_window_step, gen);
      return;
    }
    s_macos_leaving = false;
    s_macos_polls = 0;
  }
  int want = s_window_mode;
  if (want == PORT_WINDOW_FULLSCREEN) {
    if (s_macos_glut_cover) {
      s_macos_glut_cover = false;
      glutPositionWindow(old_x, old_y);
      glutReshapeWindow(old_width, old_height);
      glutTimerFunc(100, macos_window_step, gen);
      return;
    }
    // Use a real fullscreen Space so macOS 14+ can engage Game Mode.
    if (!in_space) set_native_fullscreen_macos(1);
    glutTimerFunc(300, hide_cursor_after_fullscreen, 0);
    return;
  }
  if (in_space) {
    s_macos_leaving = true;
    s_macos_polls = 0;
    // Leaving the fullscreen Space restores the previous window frame.
    set_native_fullscreen_macos(0);
    glutTimerFunc(100, macos_window_step, gen);
    return;
  }
  if (want == PORT_WINDOW_BORDERLESS) {
    if (!s_macos_glut_cover) {
      s_macos_glut_cover = true;
      glutFullScreen();
    }
    glutTimerFunc(300, hide_cursor_after_fullscreen, 0);
  } else {
    set_cursor_hidden(false);
    if (s_macos_glut_cover) {
      s_macos_glut_cover = false;
      glutPositionWindow(old_x, old_y);
      glutReshapeWindow(old_width, old_height);
    }
  }
}
#endif // __APPLE__

// Put the window into `want` (screen only — port_set_window_mode saves).
static void apply_window_mode(int want) {
  if (want == s_window_mode) return;
  int from = s_window_mode;
  if (from == PORT_WINDOW_WINDOWED) {
    old_x = glutGet(GLUT_WINDOW_X);
    old_y = glutGet(GLUT_WINDOW_Y);
    old_width = glutGet(GLUT_WINDOW_WIDTH);
    old_height = glutGet(GLUT_WINDOW_HEIGHT);
  }
  s_window_mode = want;
  is_fullscreen = (want != PORT_WINDOW_WINDOWED);
#ifdef __APPLE__
  macos_window_step(++s_macos_gen);
#else
#ifdef _WIN32
  // The desktop mode comes back before the window leaves the monitor, so
  // freeglut restores the window into desktop coordinates.
  if (from == PORT_WINDOW_FULLSCREEN) restore_display();
  s_win_display_pending = (want != PORT_WINDOW_WINDOWED);
#endif
  if (want == PORT_WINDOW_WINDOWED) {
    set_cursor_hidden(false);
    glutPositionWindow(old_x, old_y);
    glutReshapeWindow(old_width, old_height);
    return;
  }
  if (from == PORT_WINDOW_WINDOWED) glutFullScreen();
  set_cursor_hidden(true);
#endif
}

void port_set_window_mode(int mode) {
  g_prefs.fullscreen = (mode != PORT_WINDOW_WINDOWED);
  // WINDOWED keeps the kind of fullscreen, for the F / Alt+Enter toggle.
  if (mode != PORT_WINDOW_WINDOWED)
    g_prefs.borderless = (mode == PORT_WINDOW_BORDERLESS);
  save_preferences();
  apply_window_mode(mode);
}

// GLUT delivers the ASCII char with modifiers applied, so Caps Lock (or a
// held Shift) turns every letter binding into its uppercase twin and the
// whole keyboard goes dead except Space (field: "keys stopped working
// except space/shoot" — caps lock). Fold case at the entry point so every
// consumer (ship bindings, general keys, menu nav) sees lowercase; a live
// text field keeps real case for typing.
static unsigned char fold_case(unsigned char key) {
  if (key >= 'A' && key <= 'Z' && !game->text_entry_active())
    return key + ('a' - 'A');
  return key;
}

void keyboard(unsigned char key, int x, int y) {
  note_keyboard_used();
  key = fold_case(key);
  // The bare F toggle yields while a text field is consuming keystrokes
  // (the lobby's room-code entry): the Deck's floating keyboard typing F
  // flickered fullscreen. Alt+Enter still works — no keyboard types it.
  bool do_fullscreen =
      (key == (unsigned char)g_prefs.general_keys.toggle_fullscreen &&
       !game->text_entry_active())
    || (key == '\r' && glutGetModifiers() == GLUT_ACTIVE_ALT);
  if (do_fullscreen && port_window_mode_offered()) {
    // Between a window and the player's kind of fullscreen (the WINDOW
    // MODE row's last non-window pick).
    int full = PORT_WINDOW_FULLSCREEN;
#if defined(NEWTONIA_HAS_BORDERLESS)
    if (g_prefs.borderless) full = PORT_WINDOW_BORDERLESS;
#endif
    port_set_window_mode(s_window_mode == PORT_WINDOW_WINDOWED
                             ? full : PORT_WINDOW_WINDOWED);
  }
  game->keyboard(key, x, y);
}

void special(int key, int x, int y) {
  switch (key) {
    case GLUT_KEY_F4:
      if(glutGetModifiers() == GLUT_ACTIVE_ALT) {
        glutLeaveMainLoop();
      }
      break;
  }
  keyboard(key+128, x, y);
}

void keyboard_up(unsigned char key, int x, int y) {
  key = fold_case(key);
  bool is_fullscreen_key =
      (key == (unsigned char)g_prefs.general_keys.toggle_fullscreen &&
       !game->text_entry_active())
    || (key == '\r' && glutGetModifiers() == GLUT_ACTIVE_ALT);
  if (!is_fullscreen_key)
    game->keyboard_up(key, x, y);
}

void special_up(int key, int x, int y) {
  keyboard_up(key+128, x, y);
}

// Steam Deck touch on menus: the Deck's touchscreen (and any desktop
// touchscreen) reaches a GLUT window as synthesized pointer clicks —
// gamescope in Gaming Mode and the desktop compositors both emulate a
// left-button press/release at the touch point. Forward releases as taps,
// matching the mobile ports where menu selections fire on finger-up; this
// doubles as plain mouse support on the menus. In-game clicks stay inert
// (GLGame::touch_tap guards on is_touch_mode()).
//
// NEWTONIA_TAP_DEBUG=1 (Steam launch options: NEWTONIA_TAP_DEBUG=1
// %command%) overlays the last input event on screen — field diagnosis for
// whether clicks/touches reach the game at all, and where, without needing
// a terminal. The overlay is persistent while enabled (it starts as a
// status line the moment the env var is set), so "no overlay at all"
// always means the env var isn't set, never "no events yet". Every event
// is also logged to stdout (greppable in headless driver runs and
// Desktop-Mode terminal launches).
static bool s_tap_debug = false;
// NEWTONIA_TRACE=stderr: one unbuffered stderr line per startup step (and one
// when the main loop returns), for a launch that dies before the first
// stdout print — a Steam-launched process whose output Steam swallows, a
// sandbox that ends it silently. stderr, not cout: it must survive an
// exit that never flushes. Dev-only; no shipped launch sets it.
// NEWTONIA_TRACE=/absolute/path appends to that file instead — for a
// launch whose stdio never reaches anything (Steam's runtime container
// swallowed even unbuffered stderr, field 2026-09-05).
static std::string s_tap_debug_line;

static void tap_debug_note(const char *line) {
  std::cout << "tap: " << line << std::endl;
  if (s_tap_debug) s_tap_debug_line = line;
}

// The one tap delivery point for both input paths (mouse release, XI2
// touch end). The mouse path and the touch listener can BOTH see the same
// physical tap in environments that emulate clicks from touch, so a second
// tap right on top of the previous one (time and place) is dropped.
static void forward_tap(float px, float py) {
  static int last_ms = -100000;
  static float last_px = -1000, last_py = -1000;
  int now = glutGet(GLUT_ELAPSED_TIME);
  float dx = px - last_px, dy = py - last_py;
  bool dup = (now - last_ms) < 250 && dx * dx + dy * dy < 30.0f * 30.0f;
  last_ms = now; last_px = px; last_py = py;
  if (dup || !game) return;
  int w = glutGet(GLUT_WINDOW_WIDTH), h = glutGet(GLUT_WINDOW_HEIGHT);
  if (w <= 0 || h <= 0) return;
  game->touch_tap(px / (float)w, py / (float)h);
}

void mouse(int button, int state, int x, int y) {
  char buf[96];
  snprintf(buf, sizeof(buf), "MOUSE B%d %s %d,%d", button,
           state == GLUT_DOWN ? "DOWN" : "UP", x, y);
  tap_debug_note(buf);
  if (button != GLUT_LEFT_BUTTON || state != GLUT_UP) return;
  forward_tap((float)x, (float)y);
}

// Drawn from draw() after the state renders, ortho like the menus'.
static void draw_tap_debug() {
  if (!s_tap_debug || s_tap_debug_line.empty()) return;
  int w = 0, h = 0;
  port_render_size(&w, &h);   // drawn into the same buffer as the game
  if (w <= 0 || h <= 0) return;
  float ortho[16];
  mat4_ortho(ortho, (float)-w, (float)w, (float)-h, (float)h, -1.0f, 1.0f);
  gles2_set_vp(ortho);
  // Typer coordinates are virtual units (multiplied by Typer::scale), so
  // convert the ortho half-height into Typer units, as Intro::draw does.
  float top = h / Typer::scale;
  Typer::draw_centered(0, -top * 0.8f, s_tap_debug_line.c_str(), 14);
}

// Windows: SDL's controller start-up is waiting on the slow-controller-scan
// probe (the guard above init_controllers_and_audio) while the menu runs.
// Never set elsewhere.
static bool s_pads_deferred = false;
#ifdef _WIN32
static void pads_deferred_poll();
#endif

// The line that says why no pad answers yet, over whatever the state drew.
static void draw_pads_loading() {
  if (!s_pads_deferred) return;
  int w = 0, h = 0;
  port_render_size(&w, &h);
  if (w <= 0 || h <= 0) return;
  float ortho[16];
  mat4_ortho(ortho, (float)-w, (float)w, (float)-h, (float)h, -1.0f, 1.0f);
  gles2_set_vp(ortho);
  float top = h / Typer::scale;
  Typer::draw_centered(0, -top * 0.9f, "LOADING CONTROLLERS", 18);
}

#ifdef __linux__
// Steam Deck touch, the real delivery path. Both gamescope (Gaming Mode)
// and the Plasma desktop present the touchscreen to X11 clients as
// XInput2 TOUCH events; the pointer-emulated clicks we first relied on
// never reached the freeglut window in either environment (field result
// 2026-07-25 on the beta depot — mouse clicks work, touches arrive as
// nothing). freeglut 2.8 (the Steam runtime's libglut) selects XI2
// pointer events but no touch masks, and its event loop drops XI2 event
// types it doesn't know, so touch can't be handled through it. Instead:
// a SECOND X connection announces XI 2.2 and selects touch on the GLUT
// window (a per-client selection — freeglut's own connection is
// unaffected), polled non-blocking each tick; a touch sequence's END
// forwards the same tap a mouse release does. Failure at any init step
// logs and degrades to mouse-only, exactly the pre-listener behavior.
static Display *s_touch_dpy = NULL;
static int s_touch_opcode = -1;
static int s_touch_active_id = -1;  // first-finger tracking: extra fingers
                                    // during a sequence don't fire taps

// X errors on either connection are fatal by default (Xlib exits the
// process); async errors from an XI2 selection would kill the game long
// after the offending call. Log-and-continue instead.
static int x_error_logger(Display *dpy, XErrorEvent *e) {
  char text[128];
  XGetErrorText(dpy, e->error_code, text, sizeof(text));
  char buf[192];
  snprintf(buf, sizeof(buf), "X ERROR %s req %d.%d", text,
           e->request_code, e->minor_code);
  tap_debug_note(buf);
  return 0;
}

// A real X server timestamp for the requests below: both KWin and Mutter
// refuse CurrentTime on an activation, and there is no event in hand to
// read one from. Change a private property on our window with
// PropertyChangeMask selected and take the time off the PropertyNotify —
// the standard round-trip. The mask is restored afterwards; freeglut never
// selects PropertyNotify, so nothing of its own is drained.
static Time x11_server_time(Display *dpy, Window win) {
  XWindowAttributes a;
  if (!XGetWindowAttributes(dpy, win, &a)) return CurrentTime;
  XSelectInput(dpy, win, a.your_event_mask | PropertyChangeMask);
  Atom probe = XInternAtom(dpy, "NEWTONIA_TIMESTAMP", False);
  long zero = 0;
  XChangeProperty(dpy, win, probe, XA_CARDINAL, 32, PropModeReplace, (unsigned char *)&zero, 1);
  XSync(dpy, False);
  Time t = CurrentTime;
  XEvent ev;
  while (XCheckTypedWindowEvent(dpy, win, PropertyNotify, &ev))
    if (ev.xproperty.atom == probe) t = ev.xproperty.time;
  XSelectInput(dpy, win, a.your_event_mask);
  return t;
}

// Ask the window manager to focus and raise our window. freeglut creates a
// bare X11 window: no startup-notification id, no _NET_WM_USER_TIME. A
// launch from Steam — another application active at the moment our window
// maps — therefore hits the desktop's focus-stealing prevention, and the
// game opened behind Steam with the keyboard still on Steam (field,
// 2026-09-07, Steam beta on a Linux desktop). SDL windows set both and
// never see it. _NET_ACTIVE_WINDOW with source 2 ("pager": a request on
// the user's behalf) is what wmctrl sends and what KWin and Mutter honour
// without a user-time contest, stamped with a real server time; the
// _NET_WM_USER_TIME property is set beside it so the manager also counts
// this as user interaction. Both are REQUESTS to a window manager and
// nothing without one — deliberately: a direct XSetInputFocus/XRaiseWindow
// for the manager-less case gave the newest instance real keyboard focus
// on the e2e suite's bare Xvfb, where xdotool then switched from synthetic
// events to XTEST for that window and the typed room code stopped
// landing (seats-and-soak, 2026-09-07). A bare server is not a target.
// x_error_logger is installed here as well as by the touch listener,
// since either may run first and X errors exit the process by default.
static void activate_window_x11() {
  Display *dpy = glXGetCurrentDisplay();
  Window win = dpy ? (Window)glXGetCurrentDrawable() : 0;
  if (!win) return;
  XSetErrorHandler(x_error_logger);
  Time t = x11_server_time(dpy, win);
  if (t != CurrentTime) {
    long stamp = (long)t;
    XChangeProperty(dpy, win, XInternAtom(dpy, "_NET_WM_USER_TIME", False), XA_CARDINAL, 32,
                    PropModeReplace, (unsigned char *)&stamp, 1);
  }
  XEvent ev;
  memset(&ev, 0, sizeof ev);
  ev.xclient.type = ClientMessage;
  ev.xclient.window = win;
  ev.xclient.message_type = XInternAtom(dpy, "_NET_ACTIVE_WINDOW", False);
  ev.xclient.format = 32;
  ev.xclient.data.l[0] = 2;         // source: pager / user request
  ev.xclient.data.l[1] = (long)t;   // timestamp
  ev.xclient.data.l[2] = 0;         // requestor's currently active window: none
  XSendEvent(dpy, DefaultRootWindow(dpy), False, SubstructureRedirectMask | SubstructureNotifyMask, &ev);
  XFlush(dpy);
}

static void touch_listener_init() {
  Display *glut_dpy = glXGetCurrentDisplay();
  Window win = glut_dpy ? (Window)glXGetCurrentDrawable() : 0;
  if (!win) { tap_debug_note("TOUCH LISTENER OFF - no GLX window"); return; }
  s_touch_dpy = XOpenDisplay(DisplayString(glut_dpy));
  if (!s_touch_dpy) { tap_debug_note("TOUCH LISTENER OFF - XOpenDisplay failed"); return; }
  XSetErrorHandler(x_error_logger);
  int event, error;
  int major = 2, minor = 2;  // must announce XI 2.2+ or touch is withheld
  if (!XQueryExtension(s_touch_dpy, "XInputExtension", &s_touch_opcode,
                       &event, &error) ||
      XIQueryVersion(s_touch_dpy, &major, &minor) != Success ||
      (major * 100 + minor) < 202) {
    tap_debug_note("TOUCH LISTENER OFF - no XInput 2.2");
    XCloseDisplay(s_touch_dpy);
    s_touch_dpy = NULL;
    return;
  }
  // XIAllDevices, not XIAllMasterDevices: a touchscreen that floats as an
  // unattached slave (input remapping setups do this) only matches an
  // all-devices selection; attached ones match either way. Duplicate
  // master+slave copies of one touch collapse in forward_tap's dedup.
  XIEventMask mask;
  unsigned char flags[XIMaskLen(XI_LASTEVENT)] = {0};
  mask.deviceid = XIAllDevices;
  mask.mask_len = sizeof(flags);
  mask.mask = flags;
  XISetMask(flags, XI_TouchBegin);
  XISetMask(flags, XI_TouchUpdate);
  XISetMask(flags, XI_TouchEnd);
  XISelectEvents(s_touch_dpy, win, &mask, 1);
  // Diagnostic spy (log-only, never forwards a tap): RAW touch/button on
  // the root window. Raw selections are non-exclusive and delivered no
  // matter which window the event routes to, so with NEWTONIA_TAP_DEBUG
  // the log answers the one question a silent window can't: does the X
  // server see the finger AT ALL, or is the touchscreen consumed upstream
  // (Steam Input) before X ever hears about it?
  if (s_tap_debug) {
    XIEventMask raw_mask;
    unsigned char raw_flags[XIMaskLen(XI_LASTEVENT)] = {0};
    raw_mask.deviceid = XIAllDevices;
    raw_mask.mask_len = sizeof(raw_flags);
    raw_mask.mask = raw_flags;
    XISetMask(raw_flags, XI_RawTouchBegin);
    XISetMask(raw_flags, XI_RawTouchEnd);
    XISetMask(raw_flags, XI_RawButtonPress);
    XISetMask(raw_flags, XI_RawButtonRelease);
    XISelectEvents(s_touch_dpy, DefaultRootWindow(s_touch_dpy), &raw_mask, 1);
  }
  XFlush(s_touch_dpy);
  tap_debug_note(s_tap_debug ? "TAP DEBUG ON - TOUCH LISTENER OK"
                             : "TOUCH LISTENER OK");
}

static void touch_listener_poll() {
  if (!s_touch_dpy) return;
  while (XPending(s_touch_dpy)) {
    XEvent ev;
    XNextEvent(s_touch_dpy, &ev);
    if (ev.type != GenericEvent || ev.xcookie.extension != s_touch_opcode)
      continue;
    if (!XGetEventData(s_touch_dpy, &ev.xcookie)) continue;
    char buf[96];
    switch (ev.xcookie.evtype) {
      case XI_TouchBegin: {
        XIDeviceEvent *de = (XIDeviceEvent *)ev.xcookie.data;
        snprintf(buf, sizeof(buf), "TOUCH BEGIN %d,%d dev %d/%d",
                 (int)de->event_x, (int)de->event_y, de->deviceid,
                 de->sourceid);
        tap_debug_note(buf);
        if (s_touch_active_id < 0) s_touch_active_id = de->detail;
        break;
      }
      case XI_TouchEnd: {
        XIDeviceEvent *de = (XIDeviceEvent *)ev.xcookie.data;
        snprintf(buf, sizeof(buf), "TOUCH END %d,%d dev %d/%d",
                 (int)de->event_x, (int)de->event_y, de->deviceid,
                 de->sourceid);
        tap_debug_note(buf);
        if (de->detail == s_touch_active_id) {
          s_touch_active_id = -1;
          forward_tap((float)de->event_x, (float)de->event_y);
        }
        break;
      }
      case XI_RawTouchBegin:
      case XI_RawTouchEnd:
      case XI_RawButtonPress:
      case XI_RawButtonRelease: {
        // Spy only — proves the server saw the input; never taps.
        XIRawEvent *re = (XIRawEvent *)ev.xcookie.data;
        const char *kind =
            ev.xcookie.evtype == XI_RawTouchBegin     ? "RAW TOUCH DOWN"
            : ev.xcookie.evtype == XI_RawTouchEnd     ? "RAW TOUCH UP"
            : ev.xcookie.evtype == XI_RawButtonPress  ? "RAW BTN DOWN"
                                                      : "RAW BTN UP";
        snprintf(buf, sizeof(buf), "%s dev %d/%d detail %d", kind,
                 re->deviceid, re->sourceid, re->detail);
        tap_debug_note(buf);
        break;
      }
      default:
        break;
    }
    XFreeEventData(s_touch_dpy, &ev.xcookie);
  }
}
#endif // __linux__

void resize(int width, int height) {
  // Minimised (Windows exclusive FULLSCREEN minimises on alt-tab): nothing
  // to draw into, and no size to remember. The restore reshapes again.
  if (width <= 0 || height <= 0) return;
  s_win_w = width;
  s_win_h = height;
  apply_render_size();
  if (!is_fullscreen) {
    g_prefs.window_width  = width;
    g_prefs.window_height = height;
    save_preferences();
  }
#ifndef __APPLE__
  set_cursor_hidden(is_fullscreen);
#endif
}

#if defined(__APPLE__) || defined(__linux__)
void activate_app_timer(int) {
  activate_app(); // macOS: no-op once [NSApp isActive].
  // One retry only: this is the SECOND (and final) activation — the first ran
  // in draw() when the window first appeared. Two attempts then stop, so we
  // never fight the user for focus after launch.
  if (++s_activation_retries < 1) {
    glutTimerFunc(200, activate_app_timer, 0);
  }
}
#endif

#ifdef __APPLE__
void hide_cursor_after_fullscreen(int) {
  if (is_fullscreen) {
    cursor_hidden = false;
    set_cursor_hidden(true);
  }
}

void mouse_passive(int x, int y) {
  if (!is_fullscreen) return;
  cursor_hidden = false;
  set_cursor_hidden(true);
}

// BORDERLESS must not stay above the app the player switched to.
static void on_focus_lost() {
  if (s_macos_glut_cover) macos_lower_cover_window();
  if (game) game->focus_lost();
}
static void on_focus_gained() {
  macos_restore_cover_window(s_macos_glut_cover ? 1 : 0);
  if (game) game->focus_gained();
}
#endif // __APPLE__


// Probe an SDL device ONCE for the Steam Input handle behind it (SDL >= 2.30
// reads it off Steam's virtual gamepad; 0 for a raw pad or an older SDL),
// so pad_sdl_device_is_steam_virtual can tell "the pad the Steam backend
// drives" from "a pad only SDL has" — by handle, live against the
// backend's adoption. Open/close for the read is refcounted and cheap;
// the note persists until DEVICEREMOVED.
static void sdl_probe_steam_handle(int device_index) {
  SDL_JoystickID inst = SDL_JoystickGetDeviceInstanceID(device_index);
  if (pad_sdl_steam_handle_known(inst)) return;
  Uint64 h = 0;
#if SDL_VERSION_ATLEAST(2, 30, 0)
  SDL_GameController *c = SDL_GameControllerOpen(device_index);
  if (c) {
    h = SDL_GameControllerGetSteamHandle(c);
    SDL_GameControllerClose(c);
  }
#endif
  pad_sdl_note_steam_handle(inst, (unsigned long long)h);
  startup_tracef("controllers: device %d (instance %d) %s vid=%04x pid=%04x steam handle %llu", device_index,
                 (int)inst, SDL_JoystickNameForIndex(device_index) ? SDL_JoystickNameForIndex(device_index) : "?",
#if SDL_VERSION_ATLEAST(2, 0, 6)
                 (unsigned)SDL_JoystickGetDeviceVendor(device_index), (unsigned)SDL_JoystickGetDeviceProduct(device_index),
#else
                 0u, 0u,
#endif
                 (unsigned long long)h);
}

// Beside the Steam Input backend, ownership of a physical pad can change
// while the game runs — the player switches its layout in the overlay
// between a gamepad template (SDL's emulated pad drives it) and one that
// uses the game's actions (the backend adopts it). Every ~250 ms: close an
// opened SDL pad the backend now drives, and open an unopened SDL pad it
// no longer does (or never did). DEVICEADDED/REMOVED still handle the
// arrivals and departures themselves.
// The unthrottled pass. The Steam backend calls it the moment it ADOPTS a
// handle, before announcing the new pad: the SDL twin that has been
// driving a seat must be closed first (the seat then waits for its next
// pad, GLShip::awaiting_pad) so the Steam pad lands on that seat. With the
// close left to the next throttled pass, the Steam pad arrived while the
// seat was still taken, sat unassigned, and its A joined a phantom player
// 2 — a layout switch on the Deck worked or not by which event won
// (field, 2026-09-07).
void sdl_pads_sync_now() {
  if (!steam_input_active() || !game || s_pads_deferred) return;
  // Close first, open second: a seat whose pad is closed here waits for
  // the next pad (GLShip::awaiting_pad), so the replacement opened below
  // lands on the same seat instead of a new one.
  int n = SDL_NumJoysticks();
  for (int i = 0; i < MAX_PLAYERS; i++) {
    if (!controllers[i]) continue;
    SDL_JoystickID id = controller_ids[i];
    int dev = -1;
    for (int d = 0; d < n; d++)
      if (SDL_JoystickGetDeviceInstanceID(d) == id) { dev = d; break; }
    // pad.h's whole rule — an adopted handle's device, or the raw pad
    // behind one Steam runs — not just the adopted case. Probe first: a
    // pad opened while the action sets were still resolving (the retry
    // window) was opened with no probe at all.
    if (dev < 0) continue;
    sdl_probe_steam_handle(dev);
    if (!pad_sdl_device_is_steam_virtual(dev)) continue;
    unsigned long long h = pad_sdl_steam_handle(id);
    SDL_GameControllerClose(controllers[i]);
    controllers[i] = NULL;
    controller_ids[i] = -1;
    pad_forget(id);
    pad_sdl_note_steam_handle(id, h);  // keep the note, no re-probe
    startup_tracef("controllers: SDL pad %d (instance %d) released — %s", i + 1, (int)id,
                   h ? "the Steam backend drives its handle" : "the raw pad behind Steam's virtual gamepad");
    game->controller_removed(id);
  }
  for (int d = 0; d < n; d++) {
    if (!SDL_IsGameController(d)) continue;
    SDL_JoystickID inst = SDL_JoystickGetDeviceInstanceID(d);
    bool opened = false;
    for (int i = 0; i < MAX_PLAYERS; i++)
      if (controller_ids[i] == inst) opened = true;
    if (opened) continue;
    sdl_probe_steam_handle(d);
    if (pad_sdl_device_is_steam_virtual(d)) continue;
    for (int i = 0; i < LOCAL_PLAYER_CAP; i++) {
      if (controllers[i] != NULL) continue;
      controllers[i] = SDL_GameControllerOpen(d);
      if (!controllers[i]) break;
      controller_ids[i] = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(controllers[i]));
      startup_tracef("controllers: SDL pad %d (instance %d) opened: %s (%s glyphs)", i + 1,
                     (int)controller_ids[i], SDL_GameControllerName(controllers[i]),
                     pad_style_name(pad_style_for_id(controller_ids[i])));
      game->controller_added(controller_ids[i]);
      break;
    }
  }
}

static void sdl_pads_sync() {
  if (!steam_input_active() || !game) return;
  static Uint32 last = 0;
  Uint32 now = SDL_GetTicks();
  if (now - last < 250) return;
  last = now;
  sdl_pads_sync_now();
}

void check_controller() {
#ifdef _WIN32
  pads_deferred_poll();
#endif
  sdl_pads_sync();
  SDL_Event e;
  while(SDL_PollEvent(&e)) {
    if(e.type == SDL_QUIT) {
      // SDL owns no window on desktop (GLUT does), so SDL_QUIT here means a
      // caught SIGINT/SIGTERM — SDL's event subsystem translates both into
      // this event instead of letting them kill the process. Leave through
      // the same clean path as Alt-F4: glutLeaveMainLoop() (freeglut) /
      // exit(0) (macOS shim), so the save + presence/invites/Steam teardown
      // runs. Unhandled, the event was silently dropped and `kill` never
      // stopped the game.
      std::cout << "SDL_QUIT received - shutting down" << std::endl;
      glutLeaveMainLoop();
      return;
    }
    if(e.type == SDL_CONTROLLERDEVICEADDED) {
      // SDL also queues DEVICEADDED for pads the startup scan already opened
      // — without this dedup the queued event re-opens the same pad into the
      // next free slot and eats it (mirrors xbox_main.cpp). Opens are bounded
      // by LOCAL_PLAYER_CAP, not the array size: an unseatable pad must stay
      // unopened so its events never reach the game (dark-launch rule).
      SDL_JoystickID added_id = SDL_JoystickGetDeviceInstanceID(e.cdevice.which);
      bool known = false;
      for(int i = 0; i < MAX_PLAYERS; i++)
        if(controller_ids[i] == added_id) known = true;
      // Beside the Steam backend, arrivals go through sdl_pads_sync, which
      // closes what the newcomer makes redundant BEFORE opening it (so a
      // seat's pad is replaced, not doubled). Probe the handle now — the
      // device's first sighting — and leave the open to the sync.
      if(steam_input_active()) {
        sdl_probe_steam_handle(e.cdevice.which);
        known = true;
      }
      if(!known) for(int i = 0; i < LOCAL_PLAYER_CAP; i++) {
        if(controllers[i] == NULL) {
          controllers[i] = SDL_GameControllerOpen(e.cdevice.which);
          if(controllers[i]) {
            controller_ids[i] = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(controllers[i]));
            std::cout << "Controller " << i+1 << " connected: " << SDL_GameControllerName(controllers[i])
                      << " (" << pad_style_name(pad_style_for_id(controller_ids[i])) << " glyphs)" << std::endl;
            game->controller_added(controller_ids[i]);
          }
          break;
        }
      }
    } else if(e.type == SDL_CONTROLLERDEVICEREMOVED) {
      SDL_JoystickID removed_id = e.cdevice.which;
      // Whether we held it or skipped it, its handle note is stale now.
      if(steam_input_active()) pad_forget(removed_id);
      for(int i = 0; i < MAX_PLAYERS; i++) {
        if(controller_ids[i] == removed_id) {
          SDL_GameControllerClose(controllers[i]);
          controllers[i] = NULL;
          controller_ids[i] = -1;
          pad_forget(removed_id);
          std::cout << "Controller " << i+1 << " disconnected" << std::endl;
          game->controller_removed(removed_id);
          break;
        }
      }
    }
    // Under NEWTONIA_TRACE, every raw press: the SDL button SDL decoded and
    // the joystick button index underneath it, so a pad whose bumper
    // arrives as nothing (or as the wrong button) names itself.
    if (startup_trace_enabled()) {
      if (e.type == SDL_CONTROLLERBUTTONDOWN)
        startup_tracef("pad event: instance %d controller button %d (%s)", (int)e.cbutton.which,
                       (int)e.cbutton.button,
                       SDL_GameControllerGetStringForButton((SDL_GameControllerButton)e.cbutton.button));
      else if (e.type == SDL_JOYBUTTONDOWN)
        startup_tracef("pad event: instance %d joystick button %d", (int)e.jbutton.which, (int)e.jbutton.button);
    }
    game->controller(e);
  }
}

#ifdef __linux__
// Poll X11 keyboard focus and fire focus_lost/gained on the game when it
// changes.  GLUT owns the window on desktop so SDL_WINDOWEVENT never fires;
// querying X11 directly via the current GLX display/drawable is the only
// portable way to detect focus transitions on Linux.
static bool linux_has_focus = true;

static void check_linux_focus() {
  Display *dpy = glXGetCurrentDisplay();
  if (!dpy) return;

  Window focused;
  int revert;
  XGetInputFocus(dpy, &focused, &revert);

  Window glut_win = (Window)glXGetCurrentDrawable();
  bool has_focus = (focused == glut_win);

  if (!has_focus && linux_has_focus) {
    linux_has_focus = false;
    if (game) game->focus_lost();
  } else if (has_focus && !linux_has_focus) {
    linux_has_focus = true;
    if (game) game->focus_gained();
  }
}
#endif // __linux__

#ifdef _WIN32
// GetActiveWindow() returns our HWND when this thread's window has focus,
// NULL when another application is in the foreground.
static bool windows_has_focus = true;

// While a screen-covering mode has focus, keep the window on the monitor's
// current rect. An exclusive display change resizes the monitor under the
// window, and at launch freeglut's queued glutFullScreen can still lay the
// window out at the desktop size afterwards: the display then shows only the
// window's top-left corner, stretched over the screen, until something else
// reshapes it (field, 2026-11-09, 720P on a 3440x1440 monitor).
static void keep_window_covering() {
  if (s_window_mode == PORT_WINDOW_WINDOWED) return;
  HWND h = game_hwnd();
  if (!h || IsIconic(h)) return;
  MONITORINFOEXW mi;
  if (!game_monitor(h, &mi)) return;
  RECT w;
  if (!GetWindowRect(h, &w)) return;
  const RECT &m = mi.rcMonitor;
  if (w.left == m.left && w.top == m.top && w.right == m.right &&
      w.bottom == m.bottom)
    return;
  std::cout << "window mode: window " << (long)(w.right - w.left) << "x"
            << (long)(w.bottom - w.top) << " re-laid over the "
            << (long)(m.right - m.left) << "x" << (long)(m.bottom - m.top)
            << " screen" << std::endl;
  cover_monitor(h);
}

// Logs the window leaving or returning from minimised, and its size
// changing, in the screen-covering modes: what a field alt-tab report needs.
static void trace_window_state() {
  static int last_iconic = -1;
  static long last_w = -1, last_h = -1;
  if (s_window_mode == PORT_WINDOW_WINDOWED) return;
  HWND h = game_hwnd();
  if (!h) return;
  int iconic = IsIconic(h) ? 1 : 0;
  RECT r;
  if (!GetWindowRect(h, &r)) return;
  long w = r.right - r.left, ht = r.bottom - r.top;
  if (iconic != last_iconic || (!iconic && (w != last_w || ht != last_h))) {
    std::cout << "window mode: window now "
              << (iconic ? std::string("minimised")
                         : std::to_string(w) + "x" + std::to_string(ht))
              << (GetActiveWindow() ? ", active" : ", inactive") << std::endl;
  }
  last_iconic = iconic;
  last_w = w;
  last_h = ht;
}

static void check_windows_focus() {
  bool has_focus = (GetActiveWindow() != NULL);
  trace_window_state();
  if (has_focus) keep_window_covering();
  if (!has_focus && windows_has_focus) {
    windows_has_focus = false;
    if (game) game->focus_lost();
    // Exclusive FULLSCREEN gives the display back while another app is in
    // front, and gets out of its way (what exclusive games do); the
    // taskbar or alt-tab brings it back and the mode is made again. It
    // minimises even when the display mode never changed (NATIVE, a pick
    // at or above the desktop height, or no matching mode): that is what
    // tells FULLSCREEN from BORDERLESS, and restore_display() does nothing
    // when there is no mode to give back.
    if (s_window_mode == PORT_WINDOW_FULLSCREEN) {
      // Minimise BEFORE the display goes back: restoring the mode under a
      // screen-sized window makes Windows grow it to the new desktop size,
      // and the game was left covering the screen behind the other app
      // (field, 2026-11-09).
      bool had_mode = s_display_changed;
      HWND h = game_hwnd();
      if (h) ShowWindow(h, SW_MINIMIZE);
      restore_display();
      std::cout << "window mode: focus lost, display "
                << (had_mode ? "given back" : "unchanged")
                << (h ? (IsIconic(h) ? ", minimised" : ", NOT minimised")
                      : ", no window to minimise")
                << std::endl;
    }
  } else if (has_focus && !windows_has_focus) {
    windows_has_focus = true;
    if (s_window_mode == PORT_WINDOW_FULLSCREEN) {
      HWND h = game_hwnd();
      std::cout << "window mode: focus back"
                << (h && IsIconic(h) ? " (still minimised)" : "") << std::endl;
      s_win_display_pending = true;
    }
    if (game) game->focus_gained();
  }
}
#endif // _WIN32

#if !defined(_WIN32)
// Test hook: NEWTONIA_NET_TEST_SUSPEND=1 makes SIGUSR1 run the console's
// suspend sequence (xbox_main.cpp: close the online links, give the close
// 150 ms, freeze) and then stop this process; SIGCONT resumes it, and the
// delta spanning the freeze is discarded as the console does. Lets an e2e
// driver reproduce a console suspend/resume on the desktop build
// (test/e2e/hostsuspend.sh).
static volatile sig_atomic_t s_test_suspend_req = 0;
static void test_suspend_signal(int) { s_test_suspend_req = 1; }
static void test_suspend_install() {
  const char *e = getenv("NEWTONIA_NET_TEST_SUSPEND");
  if (e && e[0] == '1') signal(SIGUSR1, test_suspend_signal);
}
static bool test_suspend_poll() {
  if (!s_test_suspend_req) return false;
  s_test_suspend_req = 0;
  std::cout << "test: suspending" << std::endl;
  if (game && game->platform_suspending()) SDL_Delay(150);
  raise(SIGSTOP);
  std::cout << "test: resumed" << std::endl;
  return true;
}

// Test hook: NEWTONIA_TEST_STALL_MS=N holds a tick up for N ms on a signal,
// as a Windows window drag or a slow controller scan holds the event pump
// (see tick()). SIGUSR2 stalls where the pump runs. SIGUSR1 stalls after the
// tick's clock read instead, so the game hears of the lost time one tick
// late: what a pump stall did before the clock read moved below the pump
// (not installed when NEWTONIA_NET_TEST_SUSPEND has SIGUSR1).
// test/e2e/joiner_stall.sh.
static volatile sig_atomic_t s_test_stall_pump_req = 0;
static volatile sig_atomic_t s_test_stall_late_req = 0;
static int s_test_stall_ms = 0;
static void test_stall_pump_signal(int) { s_test_stall_pump_req = 1; }
static void test_stall_late_signal(int) { s_test_stall_late_req = 1; }
static void test_stall_install() {
  const char *e = getenv("NEWTONIA_TEST_STALL_MS");
  s_test_stall_ms = e ? atoi(e) : 0;
  if (s_test_stall_ms <= 0) return;
  signal(SIGUSR2, test_stall_pump_signal);
  e = getenv("NEWTONIA_NET_TEST_SUSPEND");
  if (!(e && e[0] == '1')) signal(SIGUSR1, test_stall_late_signal);
}
static void test_stall_poll(volatile sig_atomic_t &req, const char *where) {
  if (!req) return;
  req = 0;
  std::cout << "test: stalling " << s_test_stall_ms << " ms " << where
            << std::endl;
  SDL_Delay(s_test_stall_ms);
}
#endif

int last_tick_time;
void tick() {
#if !defined(_WIN32)
  const bool resumed = test_suspend_poll();
  test_stall_poll(s_test_stall_pump_req, "in the event pump");
#endif
  check_controller();
  // check_controller's SDL_PollEvent pumps the whole THREAD's Win32 message
  // queue (SDL peeks with a NULL hwnd), so on Windows a click on the title
  // bar's close button is dispatched to freeglut's wndproc from inside the
  // call above: freeglut destroys the window right there, mid-tick. Ticking
  // on would end with glutPostRedisplay() on a window that no longer exists
  // — a freeglut fgError ("no current window defined") that turns every
  // close-button quit into an error + exit(1). Bail out instead; freeglut's
  // main loop sees the empty window list and leaves through the normal
  // atexit teardown. Linux/macOS SDL pumps only its own display connection,
  // so the guard never fires there.
  if (glutGetWindow() == 0) return;
#ifdef __linux__
  touch_listener_poll();
  check_linux_focus();
#endif
#ifdef _WIN32
  check_windows_focus();
#endif
  steam_run_callbacks();
  // Steam Input pads: RunFrame, hot-plug diff, action edges -> the same
  // controller events check_controller() would have delivered.
  steam_input_poll(game);
  // The clock is read HERE, after everything above that can block. The
  // pump can for seconds on Windows: a window drag or resize runs the
  // system's modal loop inside SDL_PollEvent, and SDL rescans controllers
  // there on a device change. Read at the top of the tick, a stall in the
  // pump reached the game one tick late. An online joiner applied the
  // host's whole backlog first, in a tick that knew nothing of the lost
  // time, and the next tick added that time on top of the host clock it had
  // just taken: its estimate of the host clock ran a whole stall ahead and
  // it dropped every update after that as stale (field, 2026-12-22: a 2.2 s
  // stall, then 19 s of "2300 ms behind" until a rejoin). The other entry
  // points read their clock after their event loop too.
  // test/e2e/joiner_stall.sh.
  int current_time = glutGet(GLUT_ELAPSED_TIME);
  int delta = current_time - last_tick_time;
  last_tick_time = current_time;
#if !defined(_WIN32)
  if (resumed) delta = 0;  // discard the delta spanning the freeze, like the console
  test_stall_poll(s_test_stall_late_req, "after the clock read");
#endif
  // NEWTONIA_FRAME_LOG=1: log every frame slower than 50 ms (sim + draw +
  // swap, since tick idles between redisplays). Greppable in headless runs
  // and cheap enough to leave in — field reports like "frame rate collapsed
  // when the mines went off" become measurable instead of anecdotal.
  static const bool frame_log = getenv("NEWTONIA_FRAME_LOG") != NULL;
  if (frame_log && delta > 50)
    std::cout << "frame: " << delta << " ms at t=" << current_time
              << " draws=" << s_last_frame_draws
              << " segs=" << s_last_frame_segs << std::endl;
  game->tick(delta);
  glutPostRedisplay();
}

void isVisible(int state) {
  if(state == GLUT_VISIBLE) {
    last_render_time = last_tick_time = glutGet(GLUT_ELAPSED_TIME);
    glutVisibilityFunc(NULL);
    glutIdleFunc(tick);
  }
}

#ifdef _WIN32
// ---- Slow-controller-scan guard --------------------------------------------
// SDL's joystick init runs on this thread, after the window is up, and two
// of its Windows drivers walk every HID device on the PC: DirectInput
// (IDirectInput8 create + EnumDevices) and HIDAPI (an open and a few
// questions per device). One device that is slow to answer holds each walk
// up for seconds, so the player sat on a white window: 10 to 15 s on the
// maintainer's PC with no controller attached at all (2026-12-14: an RGB
// lighting hub left in its firmware bootloader took 5 s over each first
// question; DirectInput8Create 5 s + EnumDevices 10 s, HIDAPI alone
// another 5 s, both off 5 ms). SDL's own source
// says of DirectInput "can take a minute even with no controllers" and
// offers only switches. Both scans also run again on every device change,
// so such a PC froze mid-game on a hot-plug too.
//
// So the same calls are made first on a thread of their own, started early
// in main(), and nothing waits for it. An answer by the time the controllers
// are asked for (the ordinary PC: tens of milliseconds, over before the
// window exists) leaves the start-up exactly as it was. Otherwise the menu
// comes up without controllers, with a LOADING CONTROLLERS line under it
// (draw_pads_loading), and the tick's pads_deferred_poll() starts them when
// the probe answers or PAD_SCAN_DEADLINE_MS after its start, whichever is
// first. A late answer starts SDL as it is: its own scan then holds the
// menu for about as long as the probe took, at most the deadline, and every
// pad is kept. No answer by the deadline, whenever the tick gets to read
// it, switches those two drivers off for this run
// (SDL_HINT_DIRECTINPUT_ENABLED, SDL_HINT_JOYSTICK_HIDAPI): SDL's scan
// cannot be moved off this thread, and with them on such a PC freezes again
// on every later plug-in. SDL's XInput, raw-input and Windows.Gaming.Input
// drivers do not open devices that way and stay on, so Xbox pads and the
// virtual pads Steam Input presents (its default for PlayStation and Switch
// pads) work as before; what is lost, on a PC where waiting for it cost the
// stall, is a pad only those two drivers see: a PlayStation or Switch pad
// read directly, or an old DirectInput-only pad. The thread is left to
// finish by itself; it touches only its own objects and the numbers below.
// The shot and video harnesses have no tick to defer into and wait out the
// deadline in pad_scan_decide() instead.
//
// SDL_DIRECTINPUT_ENABLED in the environment (either value) is the player's
// own decision and skips the probe: =1 is the old behaviour, stall and all.
// NEWTONIA_TEST_PAD_SCAN_STALL_MS=N makes the probe sleep N ms first, to
// walk both paths on a healthy PC: under the deadline for the late answer,
// over it for the fallback.
#ifndef DIRECTINPUT_VERSION
#define DIRECTINPUT_VERSION 0x0800
#endif
#include <dinput.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <hidpi.h>

static const DWORD PAD_SCAN_DEADLINE_MS = 3000;
enum { PAD_SCAN_IDLE = 0, PAD_SCAN_DINPUT_CREATE, PAD_SCAN_DINPUT_ENUM, PAD_SCAN_HID, PAD_SCAN_DONE };
static HANDLE        s_pad_scan_thread = NULL;
static DWORD         s_pad_scan_started = 0;          // GetTickCount at start
static volatile LONG s_pad_scan_stage = PAD_SCAN_IDLE;
static volatile LONG s_pad_scan_took_ms = 0;        // from s_pad_scan_started to the answer
static volatile LONG s_pad_scan_dinput_devices = 0;
static volatile LONG s_pad_scan_hid_opens = 0;

static BOOL CALLBACK pad_scan_count(const DIDEVICEINSTANCEW *, void *ctx) {
  ++*static_cast<LONG *>(ctx);
  return DIENUM_CONTINUE;
}

// What SDL_DINPUT_JoystickInit + its first detect do.
static void pad_scan_dinput() {
  // Loaded by name and the interface id spelled out, so this adds nothing
  // to any link line (dinput8 / dxguid).
  static const GUID iid_dinput8w =
    {0xBF798031, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}};
  typedef HRESULT (WINAPI *CreateFn)(HINSTANCE, DWORD, REFIID, void **, IUnknown *);
  HMODULE dll = LoadLibraryA("dinput8.dll");
  CreateFn create = dll ? (CreateFn)(void *)GetProcAddress(dll, "DirectInput8Create") : NULL;
  IDirectInput8W *di = NULL;
  LONG count = 0;
  InterlockedExchange(&s_pad_scan_stage, PAD_SCAN_DINPUT_CREATE);
  if (create && SUCCEEDED(create(GetModuleHandle(NULL), DIRECTINPUT_VERSION, iid_dinput8w,
                                 (void **)&di, NULL)) && di) {
    InterlockedExchange(&s_pad_scan_stage, PAD_SCAN_DINPUT_ENUM);
    di->EnumDevices(DI8DEVCLASS_GAMECTRL, pad_scan_count, &count, DIEDFL_ATTACHEDONLY);
    di->Release();
  }
  InterlockedExchange(&s_pad_scan_dinput_devices, count);
}

// What SDL's hid_enumerate does (src/hidapi/windows/hid.c): every present
// HID interface that is not an XInput one ("&ig_") and has a driver bound
// is opened for read and write, shared, and asked for its ids and usage;
// a gamepad or joystick is asked for its strings too. The open itself was
// never the slow step on the PC this was written for: the first question
// put to the handle was.
static void pad_scan_hid() {
  static const GUID hid_class =
    {0x4D1E55B2, 0xF16F, 0x11CF, {0x88, 0xCB, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30}};
  InterlockedExchange(&s_pad_scan_stage, PAD_SCAN_HID);
  // hid.dll by name, as SDL does, so no link line grows.
  typedef BOOLEAN (__stdcall *AttrFn)(HANDLE, PHIDD_ATTRIBUTES);
  typedef BOOLEAN (__stdcall *PreparsedFn)(HANDLE, PHIDP_PREPARSED_DATA *);
  typedef BOOLEAN (__stdcall *FreeFn)(PHIDP_PREPARSED_DATA);
  typedef NTSTATUS (__stdcall *CapsFn)(PHIDP_PREPARSED_DATA, PHIDP_CAPS);
  typedef BOOLEAN (__stdcall *StringFn)(HANDLE, PVOID, ULONG);
  HMODULE hid = LoadLibraryA("hid.dll");
  if (!hid) return;
  AttrFn      get_attributes = (AttrFn)(void *)GetProcAddress(hid, "HidD_GetAttributes");
  PreparsedFn get_preparsed  = (PreparsedFn)(void *)GetProcAddress(hid, "HidD_GetPreparsedData");
  FreeFn      free_preparsed = (FreeFn)(void *)GetProcAddress(hid, "HidD_FreePreparsedData");
  CapsFn      get_caps       = (CapsFn)(void *)GetProcAddress(hid, "HidP_GetCaps");
  static const char *const string_names[] =
    {"HidD_GetSerialNumberString", "HidD_GetManufacturerString", "HidD_GetProductString"};
  StringFn get_string[3];
  for (int n = 0; n < 3; n++) get_string[n] = (StringFn)(void *)GetProcAddress(hid, string_names[n]);
  if (!get_attributes || !get_preparsed || !free_preparsed || !get_caps
      || !get_string[0] || !get_string[1] || !get_string[2]) return;
  HDEVINFO set = SetupDiGetClassDevsA(&hid_class, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
  if (set == INVALID_HANDLE_VALUE) return;
  LONG opens = 0;
  for (DWORD i = 0; ; i++) {
    SP_DEVICE_INTERFACE_DATA iface;
    iface.cbSize = sizeof(iface);
    if (!SetupDiEnumDeviceInterfaces(set, NULL, &hid_class, i, &iface)) break;
    union { SP_DEVICE_INTERFACE_DETAIL_DATA_A detail; char room[1024]; } buf;
    buf.detail.cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_A);
    SP_DEVINFO_DATA info;
    info.cbSize = sizeof(info);
    if (!SetupDiGetDeviceInterfaceDetailA(set, &iface, &buf.detail, sizeof(buf) - 1, NULL, &info)) continue;
    buf.room[sizeof(buf.room) - 1] = '\0';
    const char *path = buf.detail.DevicePath;
    if (strstr(path, "&ig_")) continue;
    char text[256];
    if (!SetupDiGetDeviceRegistryPropertyA(set, &info, SPDRP_CLASS, NULL, (PBYTE)text, sizeof(text), NULL)
        || strcmp(text, "HIDClass") != 0) continue;
    if (!SetupDiGetDeviceRegistryPropertyA(set, &info, SPDRP_DRIVER, NULL, (PBYTE)text, sizeof(text), NULL)) continue;
    HANDLE h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    if (h == INVALID_HANDLE_VALUE) continue;
    opens++;
    HIDD_ATTRIBUTES attrib;
    attrib.Size = sizeof(attrib);
    attrib.VendorID = 0;
    get_attributes(h, &attrib);
    PHIDP_PREPARSED_DATA pp = NULL;
    HIDP_CAPS caps;
    bool pad = false;
    if (get_preparsed(h, &pp)) {
      const bool ok = get_caps(pp, &caps) == HIDP_STATUS_SUCCESS;
      free_preparsed(pp);
      // Generic desktop page; joystick, gamepad or multi-axis controller. Valve's devices always.
      pad = ok && (attrib.VendorID == 0x28de
                   || (caps.UsagePage == 0x0001 && (caps.Usage == 0x0004 || caps.Usage == 0x0005 || caps.Usage == 0x0008)));
    }
    if (pad) {
      wchar_t wstr[512];
      for (int n = 0; n < 3; n++) get_string[n](h, wstr, sizeof(wstr));
    }
    CloseHandle(h);
  }
  SetupDiDestroyDeviceInfoList(set);
  InterlockedExchange(&s_pad_scan_hid_opens, opens);
}

static DWORD WINAPI pad_scan_main(void *) {
  if (const char *stall = getenv("NEWTONIA_TEST_PAD_SCAN_STALL_MS")) Sleep((DWORD)atoi(stall));
  const HRESULT com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
  pad_scan_dinput();
  pad_scan_hid();
  if (SUCCEEDED(com)) CoUninitialize();
  InterlockedExchange(&s_pad_scan_took_ms, (LONG)(GetTickCount() - s_pad_scan_started));
  InterlockedExchange(&s_pad_scan_stage, PAD_SCAN_DONE);
  return 0;
}

static void pad_scan_start() {
  static bool ran = false;
  if (ran || getenv("SDL_DIRECTINPUT_ENABLED")) return;
  ran = true;
  s_pad_scan_started = GetTickCount();
  s_pad_scan_thread = CreateThread(NULL, 0, pad_scan_main, NULL, 0, NULL);
}

// True once there is nothing left to wait for: the probe has answered, its
// deadline has passed, or it never ran.
static bool pad_scan_settled() {
  if (!s_pad_scan_thread) return true;
  if (WaitForSingleObject(s_pad_scan_thread, 0) == WAIT_OBJECT_0) return true;
  return GetTickCount() - s_pad_scan_started >= PAD_SCAN_DEADLINE_MS;
}

// Called once, just before SDL's joystick init. Waits out what is left of
// the deadline, which is nothing when pad_scan_settled() already said so.
// The answer counts by when the probe gave it, not by when this runs: the
// first tick after the deadline can be late (a window held in a move or
// resize loop, a long start-up before the main loop), and a probe that took
// 5 s but had finished by then says SDL's own scan would take 5 s too.
static void pad_scan_decide() {
  pad_scan_start();   // the harness paths come here without main()'s early start
  if (!s_pad_scan_thread) {
    startup_trace("controllers: scan probe skipped (SDL_DIRECTINPUT_ENABLED set, or no thread)");
    return;
  }
  const DWORD waited = GetTickCount() - s_pad_scan_started;
  const DWORD left = waited < PAD_SCAN_DEADLINE_MS ? PAD_SCAN_DEADLINE_MS - waited : 0;
  const bool finished = WaitForSingleObject(s_pad_scan_thread, left) == WAIT_OBJECT_0;
  CloseHandle(s_pad_scan_thread);   // the thread itself runs on to its end
  s_pad_scan_thread = NULL;
  const bool answered = finished && (DWORD)s_pad_scan_took_ms < PAD_SCAN_DEADLINE_MS;
  if (answered) {
    startup_tracef("controllers: scan probe answered in %ld ms (%ld DirectInput devices, %ld HID opens)",
                   (long)s_pad_scan_took_ms, (long)s_pad_scan_dinput_devices, (long)s_pad_scan_hid_opens);
    return;
  }
  static const char *const stage_names[] =
    {"starting", "DirectInput8Create", "DirectInput EnumDevices", "the HID device opens", "done"};
  char stuck[64];
  if (finished) snprintf(stuck, sizeof(stuck), "answered after %ld ms", (long)s_pad_scan_took_ms);
  else          snprintf(stuck, sizeof(stuck), "in %s", stage_names[s_pad_scan_stage]);
  SDL_SetHint(SDL_HINT_DIRECTINPUT_ENABLED, "0");
  SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI, "0");
  std::cout << "Controller scan gave no answer in " << PAD_SCAN_DEADLINE_MS << " ms (" << stuck
            << "); DirectInput and HIDAPI are off for this run, Xbox and Steam Input pads are unaffected"
            << std::endl;
  startup_tracef("controllers: scan probe gave no answer in %u ms (%s), DirectInput + HIDAPI off for this run",
                 (unsigned)PAD_SCAN_DEADLINE_MS, stuck);
}
#endif // _WIN32

// The pads present when SDL's controller subsystem comes up: opened here,
// announced to the StateManager by main() once it exists.
static void open_startup_controllers() {
  SDL_JoystickEventState(SDL_ENABLE);
  int opened = 0;
  for (int i = 0; i < SDL_NumJoysticks() && opened < LOCAL_PLAYER_CAP; ++i) {
    if (steam_input_active() && SDL_IsGameController(i)) sdl_probe_steam_handle(i);
    if (SDL_IsGameController(i) && !pad_sdl_device_is_steam_virtual(i)) {
      controllers[opened] = SDL_GameControllerOpen(i);
      if (controllers[opened]) {
        controller_ids[opened] = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(controllers[opened]));
        std::cout << "Controller " << opened+1 << ": " << SDL_GameControllerName(controllers[opened])
                  << " (" << pad_style_name(pad_style_for_id(controller_ids[opened])) << " glyphs)" << std::endl;
        opened++;
      } else {
        std::cout << "Could not open gamecontroller " << i << ": " << SDL_GetError() << std::endl;
      }
    }
  }
  if(opened == 0 && !steam_input_active()) std::cout << "No controllers found" << std::endl;
  if(steam_input_active()) std::cout << "Controllers: Steam Input presents its pads; SDL keeps the rest" << std::endl;
  // The mapping SDL chose for each opened pad — the whole button table
  // in one line. On a Deck under the gamepad template, LB reached the
  // game as nothing at all (field, 2026-09-07): the emulated device
  // carries the Deck's own vid/pid, so whether SDL applied its Deck
  // mapping or an Xbox one to Steam's virtual pad is the question.
  for (int i = 0; i < opened; i++) {
    char *map = SDL_GameControllerMapping(controllers[i]);
    startup_tracef("controllers: pad %d mapping: %s", i + 1, map ? map : "(none)");
    if (map) SDL_free(map);
  }
  {
    char line[200];
    // Steam hides the physical pads behind its virtual ones from SDL games
    // through this env var; whether it reached this process is the first
    // question when a pad shows up twice.
    const char *ign = SDL_getenv("SDL_GAMECONTROLLER_IGNORE_DEVICES");
    snprintf(line, sizeof(line), "controllers: SDL_GAMECONTROLLER_IGNORE_DEVICES=%s", ign ? ign : "(unset)");
    startup_trace(line);
    snprintf(line, sizeof(line), "controllers: SDL_NumJoysticks=%d opened=%d steam_input=%d", SDL_NumJoysticks(), opened,
             (int)steam_input_active());
    startup_trace(line);
    for (int i = 0; i < SDL_NumJoysticks(); i++) {
      snprintf(line, sizeof(line), "  joystick %d: %s (gamecontroller=%d vid=%04x pid=%04x steam_handle=%llu steam_virtual=%d)", i,
               SDL_JoystickNameForIndex(i) ? SDL_JoystickNameForIndex(i) : "?", (int)SDL_IsGameController(i),
#if SDL_VERSION_ATLEAST(2, 0, 6)
               (unsigned)SDL_JoystickGetDeviceVendor(i), (unsigned)SDL_JoystickGetDeviceProduct(i),
#else
               0u, 0u,
#endif
               pad_sdl_steam_handle(SDL_JoystickGetDeviceInstanceID(i)),
               (int)pad_sdl_device_is_steam_virtual(i));
      startup_trace(line);
    }
  }
}

// may_defer (main() only, Windows only in effect): when the scan probe has
// not answered yet, bring up audio alone and let the menu run; the tick's
// pads_deferred_poll() starts the controllers once the probe settles. The
// harness paths have no such tick, so they wait here as before.
void init_controllers_and_audio(bool may_defer = false) {
  bool defer = false;
#ifdef _WIN32
  defer = may_defer && !pad_scan_settled();
  if (!defer) pad_scan_decide();
  else startup_trace("controllers: scan probe still running, menu first, controllers when it settles");
#else
  (void)may_defer;
#endif
  SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
  SDL_SetHint(SDL_HINT_GAMECONTROLLERCONFIG, "1");
  // STEAMINPUT.md §5 rule 1 — a pad has exactly one owner — is kept per
  // DEVICE, not per backend: SDL's controller subsystem comes up beside
  // the Steam Input backend, and the scans below skip Steam's own virtual
  // gamepads (the emulation of pads the API already presents), so a pad
  // Steam presents arrives once and a pad Steam does NOT present (Steam
  // Input disabled for it) still arrives through SDL. Silencing SDL
  // wholesale left the second kind with no controller at all (field,
  // 2026-09-06).
  Uint32 SDL_INIT_FLAGS = defer ? SDL_INIT_EVENTS : SDL_INIT_GAMECONTROLLER;
  if(ENABLE_AUDIO) {
    SDL_INIT_FLAGS |= SDL_INIT_AUDIO;
  }
#ifdef NEWTONIA_NET_RTC
  // The netplay lobby's clipboard signaling uses SDL's clipboard API, which
  // lives in the video subsystem (GLUT still owns the actual window).
  SDL_INIT_FLAGS |= SDL_INIT_VIDEO;
#endif
  if(SDL_Init(SDL_INIT_FLAGS) == 0) {
    if( ENABLE_AUDIO && Mix_OpenAudio( 44100, MIX_DEFAULT_FORMAT, 2, 1024 ) < 0) {
      std::cout << "Unable to open audio device" << std::endl;
      std::cout << Mix_GetError() << std::endl;
    }
    // 64 channels: gen-20+ firefights (enemy shot cues, booms, boost and
    // missile loops) can pin 32 and silently drop new sounds. Channels 0/1
    // are reserved out of -1 allocation as a guaranteed-loop-free fallback
    // for must-hear booms (see play_priority_chunk in glgame.cpp), plus
    // WorldSound's per-channel-volume pool behind them (world_sound.h).
    if(ENABLE_AUDIO) {
      Mix_AllocateChannels(128);
      Mix_ReserveChannels(WorldSound::FIRST_CHANNEL + WorldSound::POOL);
    }
    if (defer) s_pads_deferred = true;
    else open_startup_controllers();
  } else {
    std::cout << "SDL Failed to initialize" << std::endl;
    std::cout << SDL_GetError() << std::endl;
  }
}

#ifdef _WIN32
// The deferred half of the start-up, run from the tick: once the probe has
// answered or run out of time, decide the two hints and bring SDL's
// controller subsystem up. SDL queues DEVICEADDED for every pad present,
// so they arrive through check_controller's hot-plug path, as a pad
// plugged in at this moment would.
static void pads_deferred_poll() {
  if (!s_pads_deferred || !pad_scan_settled()) return;
  s_pads_deferred = false;
  pad_scan_decide();
  if (SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) != 0) {
    std::cout << "SDL controllers failed to initialize: " << SDL_GetError() << std::endl;
    return;
  }
  SDL_JoystickEventState(SDL_ENABLE);
  startup_tracef("controllers: started after the menu, SDL_NumJoysticks=%d steam_input=%d",
                 SDL_NumJoysticks(), (int)steam_input_active());
}
#endif

// Which set of GLUT callbacks init() installs. The two offline harnesses run
// their own minimal frame loops and must NOT get the interactive ones: those
// dereference the StateManager (never created here) and write preferences on
// reshape.
enum HarnessMode { HARNESS_NONE = 0, HARNESS_SHOT, HARNESS_VIDEO };

void init(int &argc, char* argv[], float width, float height,
          HarnessMode harness = HARNESS_NONE);

// ---- screenshot harness (NEWTONIA_SHOT; see shots/README.md) ----
// A parallel, minimal frame loop: no StateManager, no Steam, no preference
// writes, no saves. ShotScene builds the state; this loop ticks it on a
// FIXED 16 ms step (deterministic given the scene's seed, and faster than
// real time when the machine allows), draws, captures, and leaves.
static State *shot_state = nullptr;
static int shot_sim_done = 0;
static bool shot_ok = false;
static bool shot_written = false;

static void shot_reshape(int w, int h) {
  Typer::resize(w, h);
  // Mobile-store shots force touch mode (NEWTONIA_FORCE_TOUCH); the touch
  // OSD only draws once its layout has been sized, which on the real
  // platforms the mobile entry points do. Harmless when not in touch mode.
  touch_controls_resize(w, h);
  if (shot_state) shot_state->resize(w, h);
}

static void shot_display() {
  if (!shot_state) return;
  shot_state->draw();
  int w = glutGet(GLUT_WINDOW_WIDTH), h = glutGet(GLUT_WINDOW_HEIGHT);
  ShotScene::draw_overlays(w, h);
  if (shot_sim_done >= ShotScene::sim_ms() && !shot_written) {
    shot_written = true;
    // Read the back buffer BEFORE the swap — its contents are undefined
    // after.
    ShotScene::log_state(shot_state);
    shot_ok = ShotScene::capture(w, h);
    glutSwapBuffers();
    glutLeaveMainLoop();
    return;
  }
  glutSwapBuffers();
}

static void shot_tick() {
  if (!shot_state) return;
  if (shot_sim_done < ShotScene::sim_ms()) {
    ShotScene::pump_keys(shot_state, shot_sim_done);
    const int STEP = 16;
    shot_state->tick(STEP);
    shot_sim_done += STEP;
  }
  glutPostRedisplay();
}

static int shot_main(int argc, char *argv[]) {
  if (!ShotScene::init()) return 1;
  load_preferences(false);  // a peek: star density etc.; never written back
  int w = ShotScene::width()  > 0 ? ShotScene::width()  : g_prefs.window_width;
  int h = ShotScene::height() > 0 ? ShotScene::height() : g_prefs.window_height;
  init(argc, argv, (float)w, (float)h, HARNESS_SHOT);
  // A window taller than the desktop gets clamped by the WM (Windows
  // especially: title bar + taskbar make a 1080p display unable to hold a
  // 1080-tall window). Fullscreen sidesteps that — the capture is the
  // desktop resolution exactly.
  if (SDL_getenv("NEWTONIA_SHOT_FULLSCREEN")) glutFullScreen();
  init_controllers_and_audio();  // sound assets load; SDL_AUDIODRIVER=dummy
                                 // is the headless escape (TESTING.md)
  shot_state = ShotScene::build_state();
  if (!shot_state) return 1;
  shot_reshape(glutGet(GLUT_WINDOW_WIDTH), glutGet(GLUT_WINDOW_HEIGHT));
  glutMainLoop();
  return shot_ok ? EXIT_SUCCESS : 1;
}

// ---- video harness (NEWTONIA_VIDEO; see shots/README.md) ----
// The shot loop's sibling, replaying a recording instead of composing a scene:
// same absence of StateManager/Steam/saves, but it runs for thousands of
// frames and writes every one of them. Tick and capture live in the SAME
// callback (the shot loop can split them because it captures once) so the
// frame stream and the sim clock cannot drift apart by a frame. The audio pass
// runs the same loop with nothing to draw.
static State *video_state = nullptr;

static void video_reshape(int w, int h) {
  Typer::resize(w, h);
  touch_controls_resize(w, h);
  if (video_state) video_state->resize(w, h);
}

static void video_frame() {
  if (!video_state) return;
  video_state->tick(VideoCapture::next_delta_ms());
  if (VideoCapture::wants_frame()) {
    video_state->draw();
    // Read the back buffer BEFORE the swap — undefined afterwards.
    VideoCapture::capture(glutGet(GLUT_WINDOW_WIDTH),
                          glutGet(GLUT_WINDOW_HEIGHT));
    glutSwapBuffers();
  }
  VideoCapture::frame_done();
  if (VideoCapture::done()) glutLeaveMainLoop();
}

static int video_main(int argc, char *argv[]) {
  if (!VideoCapture::init()) return 1;
  if (VideoCapture::info_only()) return 0;
  load_preferences(false);  // a peek: star density etc.; never written back
  // The window is opened at the capture size in BOTH passes: the audio pass
  // never draws, but the distance attenuation is measured against the camera
  // viewport (CLAUDE.md "Audio"), so a different window would mix the world at
  // different volumes than the frames show.
  init(argc, argv, (float)VideoCapture::width(), (float)VideoCapture::height(),
       HARNESS_VIDEO);
  init_controllers_and_audio();
  VideoCapture::audio_start();  // after the mixer exists
  video_state = VideoCapture::build_state();
  if (!video_state) { VideoCapture::finish(); return 1; }
  video_reshape(glutGet(GLUT_WINDOW_WIDTH), glutGet(GLUT_WINDOW_HEIGHT));
  glutMainLoop();
  VideoCapture::finish();
  return VideoCapture::ok() ? EXIT_SUCCESS : 1;
}

int main(int argc, char* argv[]) {
  srand(time(NULL));
#ifdef NEWTONIA_NET_RTC
  // Hidden CI/debug hook (same as xbox_main.cpp): run the netplay loopback
  // self-test and exit. Works headless — no window or GL is created.
  {
    const char *st = SDL_getenv("NEWTONIA_NET_SELFTEST");
    if (st && st[0] == '1' && st[1] == '\0') {
      std::cout << "NEWTONIA_NET_SELFTEST: running loopback self-test..." << std::endl;
      // Stop the library's threads before main returns. Returning under
      // them let a worker run on into the C runtime's shutdown, where
      // winpthreads aborts (pthread_once, from the pool's task wrapper), and
      // UCRT's abort is a fast-fail that replaces the exit code: the Steam
      // deploy's Windows self-test printed PASS and then exited 0xC0000409
      // (2026-12-18, the first build under UCRT64; NETPLAY.md). The pair
      // that passed is still connected when that happens, which is how the
      // window's close button quits a game: the verdict is printed after
      // it, so a shutdown that hangs fails the gate.
      bool ok = net_selftest_quit();
      std::cout << (ok ? "NET SELFTEST PASS" : "NET SELFTEST FAIL") << std::endl;
      return ok ? 0 : 1;
    }
    // Same idea for the M2 room-code relay (needs a live signal server:
    // wrangler dev locally, or NEWTONIA_SIGNAL_URL / the preferences INI's
    // signal_url to point elsewhere).
    const char *ss = SDL_getenv("NEWTONIA_SIGNAL_SELFTEST");
    if (ss && ss[0] == '1' && ss[1] == '\0') {
      load_preferences(false);  // a peek: net_signal_url() honours the INI override
      std::cout << "NEWTONIA_SIGNAL_SELFTEST: running relay self-test..." << std::endl;
      // As above: no library thread may outlive main, and the library
      // stops with both relay sockets still open.
      bool ok = net_signal_selftest_quit();
      std::cout << (ok ? "SIGNAL SELFTEST PASS" : "SIGNAL SELFTEST FAIL") << std::endl;
      return ok ? 0 : 1;
    }
  }
#endif
  // Same hidden-hook shape, but NOT under NEWTONIA_NET_RTC: replays are a
  // solo feature and the netless binary records too. Deterministic check of
  // the recorder's keyframe-ordering invariant — the one the online host's
  // first 100 ms and every client rejoin depend on, and the one the e2e
  // drivers structurally cannot provoke (see replay_selftest.cpp).
  {
    const char *rs = SDL_getenv("NEWTONIA_REPLAY_SELFTEST");
    if (rs && rs[0] == '1' && rs[1] == '\0') {
      std::cout << "NEWTONIA_REPLAY_SELFTEST: running recorder self-test..."
                << std::endl;
      bool ok = Replay::selftest();
      std::cout << (ok ? "REPLAY SELFTEST PASS" : "REPLAY SELFTEST FAIL")
                << std::endl;
      return ok ? 0 : 1;
    }
  }
  // Screenshot harness: render one composed scene to an image and exit —
  // before Steam/achievements/invites init, none of which a shot needs.
  if (ShotScene::requested()) return shot_main(argc, argv);
  // Same deal for the video harness: a replay rendered to a frame or audio
  // stream, before any of the platform services a capture has no use for.
  if (VideoCapture::requested()) return video_main(argc, argv);
#ifdef _WIN32
  // Before Steam, the window and GL come up, so its answer is in long
  // before the controllers are asked for (the slow-controller-scan guard
  // above init_controllers_and_audio).
  pad_scan_start();
#endif
  s_tap_debug = SDL_getenv("NEWTONIA_TAP_DEBUG") != NULL;
  startup_trace("main: past the selftest/harness hooks");
  if (s_tap_debug) tap_debug_note("TAP DEBUG ON");
  if (!steam_init())
    std::cout << "Steam API unavailable (offline / direct-launch mode)" << std::endl;
  else if (steam_input_init())
    std::cout << "Steam Input owns the controllers (action sets)" << std::endl;
  startup_trace("steam_init done");
  // Must precede the first frame: the Steam backend registers its stat
  // callbacks here, and the SDK's automatic stats delivery is dispatched on
  // an early SteamAPI_RunCallbacks() — unheard registrations queue forever.
  Achievements::init();
  startup_trace("Achievements::init done");
  // Register the invite backend before the first callback pump (an invite
  // accepted while running arrives via a Steam callback), and capture a
  // "+connect <code>" the platform may have appended on a cold launch — the
  // menu drains it and joins the room.
  Invites::init();
  Invites::capture_launch(argc, argv);
  // Warm the netplay verification credential (NETPLAY.md V1): minting a Steam
  // Web-API ticket is async, so kick it off at startup — it completes during
  // menu navigation and is ready before the first host/join, closing the race
  // where a host announced its identity before the ticket existed and stayed
  // unverified for the session. A no-op off Steam (returns "").
  (void)net_local_verify_credential();
  startup_trace("invites + verify credential done");
  load_preferences();
  startup_trace("preferences loaded");
  old_width  = g_prefs.window_width;
  old_height = g_prefs.window_height;
  init(argc, argv, g_prefs.window_width, g_prefs.window_height);
  startup_trace("window + GL init done");
#ifdef __APPLE__
  enable_game_mode_macos();
#endif
  {
    int launch_mode = pref_window_mode();
    if (launch_mode == PORT_WINDOW_WINDOWED
        && (steam_tv_launch() || gamescope_session())) {
      std::cout << "window mode: Steam Big Picture / Gaming Mode launch, "
                   "fullscreen for this session" << std::endl;
      launch_mode = PORT_WINDOW_FULLSCREEN;
    }
#ifdef __APPLE__
    // Deferred until the window is on screen (handled in draw());
    // toggleFullScreen: is unreliable before launch finishes. The cursor is
    // hidden once that transition completes.
    if (launch_mode != PORT_WINDOW_WINDOWED) s_launch_window_mode = launch_mode;
#else
    apply_window_mode(launch_mode);
#endif
  }
  init_controllers_and_audio(true);
  startup_trace("controllers + audio done");
  atexit([]{
#ifdef _WIN32
    restore_display();
#endif
    save_preferences(); if (game) game->focus_lost(); Presence::clear(); Invites::clear_joinable(); steam_input_shutdown(); steam_shutdown();
    // Last, so nothing above waits on it: once any socket has opened (the
    // leaderboard's is enough) libdatachannel's threads are running, and on
    // Windows one of them aborts the process if it is still going when the
    // C runtime shuts down (the self-test note at the top of main). Windows
    // only: Linux and macOS quit cleanly under those threads, and this can
    // hold a quit for up to 10 s if the library does not stop. The room,
    // join or game this quit interrupted is still open here (nothing
    // deletes the StateManager), and net_shutdown closes what it left.
    // NEWTONIA_TEST_NET_SHUTDOWN=1 takes the same path on the other
    // desktops, for test/e2e/quit_online.sh.
#ifndef _WIN32
    if (SDL_getenv("NEWTONIA_TEST_NET_SHUTDOWN"))
#endif
      net_shutdown();
    });
  game = new StateManager();
  for(int i = 0; i < MAX_PLAYERS; i++) {
    if(controllers[i]) game->controller_added(controller_ids[i]);
  }
#ifdef __APPLE__
  install_macos_focus_observer(on_focus_lost, on_focus_gained);
#endif
  resize(glutGet(GLUT_WINDOW_WIDTH), glutGet(GLUT_WINDOW_HEIGHT));
#if !defined(_WIN32)
  test_suspend_install();
  test_stall_install();
#endif
  startup_trace("entering main loop");
  glutMainLoop();
  startup_trace("main loop returned");
  save_preferences();
  for(int i = 0; i < MAX_PLAYERS; i++) {
    if(controllers[i] && SDL_GameControllerGetAttached(controllers[i])) {
      SDL_GameControllerClose(controllers[i]);
    }
  }
  StateManager *g = game;
  game = nullptr;
  delete g;
  Asteroid::free_sounds();
  Typer::cleanup();
  gles2_shutdown();
  return EXIT_SUCCESS;
}

void init(int &argc, char* argv[], float width, float height,
          HarnessMode harness) {
  glutInit(&argc, argv);

  // Request an OpenGL 3.3 Core Profile context.
  // Legacy immediate-mode and display-list functions are not available in
  // Core Profile; all rendering goes through gles2_compat (VBO/VAO/GLSL).
#ifdef __APPLE__
  // Apple's GLUT uses a dedicated flag.  The driver promotes this to the
  // highest supported Core Profile version (up to 4.1 on macOS).
  glutInitDisplayMode(GLUT_RGBA | GLUT_DOUBLE | GLUT_3_2_CORE_PROFILE);
#else
  glutInitContextVersion(3, 3);
  glutInitContextProfile(GLUT_CORE_PROFILE);
  glutInitContextFlags(GLUT_FORWARD_COMPATIBLE);
  glutInitDisplayMode(GLUT_RGBA | GLUT_DOUBLE);
#endif

  glutInitWindowSize(width, height);
  glutCreateWindow("Newtonia");

#ifdef __APPLE__
  // VSync: block glutSwapBuffers() at the display's vertical blank.
  {
    CGLContextObj ctx = CGLGetCurrentContext();
    GLint swapInterval = 1;
    CGLSetParameter(ctx, kCGLCPSwapInterval, &swapInterval);
  }
#endif

  // Initialise the VBO/VAO/GLSL shim (compiles shaders, creates GPU buffers).
  gles2_init();

  glEnable(GL_BLEND);
  glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

  if (harness == HARNESS_SHOT) {
    glutDisplayFunc(shot_display);
    glutReshapeFunc(shot_reshape);
    glutIdleFunc(shot_tick);
    return;
  }
  if (harness == HARNESS_VIDEO) {
    // One tick and one captured frame per display callback, so the frame
    // stream cannot gain or lose a frame against the sim clock; idle only
    // asks for the next one. glutLeaveMainLoop has to RETURN here rather than
    // exit() (freeglut's default) — the capture is only finished once the
    // stream is closed and the summary logged. The option and its constants
    // are freeglut extensions (#defines, hence the guard); Apple's GLUT has
    // neither, and doesn't need them — its glutLeaveMainLoop is already the
    // exit(0) shim (gl_compat.h), where stdio teardown flushes the streams
    // and only the summary is lost.
#ifdef GLUT_ACTION_ON_WINDOW_CLOSE
    glutSetOption(GLUT_ACTION_ON_WINDOW_CLOSE, GLUT_ACTION_GLUTMAINLOOP_RETURNS);
#endif
    glutDisplayFunc(video_frame);
    glutReshapeFunc(video_reshape);
    glutIdleFunc(glutPostRedisplay);
    return;
  }
  glutDisplayFunc(draw);
  // Deliver only real presses: without this, holding a key streams
  // auto-repeat keydowns that re-arm the semi-automatic primaries
  // (Beam/Lance/Shock disarm after each bolt) every repeat — a held fire
  // key kept firing despite the one-bolt-per-pull design. The game tracks
  // held state itself via keyboard_up, so repeats carry no information.
  glutIgnoreKeyRepeat(1);
  glutKeyboardFunc(keyboard);
  glutKeyboardUpFunc(keyboard_up);
  glutSpecialFunc(special);
  glutSpecialUpFunc(special_up);
  glutMouseFunc(mouse);
  glutReshapeFunc(resize);
#ifdef __linux__
  // After glutCreateWindow: the GLX context is current (gles2_init above
  // relies on that too), so the window/display are retrievable.
  touch_listener_init();
#endif
#ifdef __APPLE__
  glutPassiveMotionFunc(mouse_passive);
#endif
  glutVisibilityFunc(isVisible);
}

#endif // !__ANDROID__ && !__EMSCRIPTEN__
