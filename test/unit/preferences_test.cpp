// New-install detection for the touch layout defaults (preferences.cpp
// load_preferences): a fresh pref path starts on ONE HAND + RIGHT and
// has that written on the spot; anything that predates the change — an
// INI without the keys, or no INI beside any other game file — keeps
// the classic TWO HANDS + CENTRE. Linux only (SDL's pref path honours
// XDG_DATA_HOME, so every case gets its own empty directory). Run via
// test/unit/preferences.sh.
#include "preferences.h"
#include "audio_volume.h"
#include <SDL.h>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <sys/stat.h>

void web_fs_sync(const char *) {}
namespace AudioVolume { void apply() {} }

// GNU ld --wrap=fopen: while set, every READ open fails with EACCES (the
// file is there but unreadable — a permission or I/O error, not a missing
// INI); writes still succeed, which is exactly the shape that let the
// first-launch branch overwrite an existing INI (review, PR #547).
static bool fail_reads = false;
extern "C" FILE *__real_fopen(const char *, const char *);
extern "C" FILE *__wrap_fopen(const char *path, const char *mode) {
  if (fail_reads && mode[0] == 'r') { errno = EACCES; return nullptr; }
  return __real_fopen(path, mode);
}

static std::string contents(const std::string &path) {
  std::ifstream f(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(f),
                     std::istreambuf_iterator<char>());
}

static bool exists(const std::string &path) {
  struct stat st;
  return stat(path.c_str(), &st) == 0;
}

// A fresh XDG_DATA_HOME per case; returns the game's pref directory in it.
static std::string fresh_pref_dir() {
  char root[] = "/tmp/newtonia-prefs-test.XXXXXX";
  assert(mkdtemp(root));
  assert(setenv("XDG_DATA_HOME", root, 1) == 0);
  char *pref = SDL_GetPrefPath("cc.gfm", "newtonia");
  assert(pref);
  std::string dir(pref);
  SDL_free(pref);
  return dir;
}

static void touch(const std::string &path, const char *text = "") {
  FILE *f = fopen(path.c_str(), "wb");
  assert(f);
  fputs(text, f);
  fclose(f);
}

int main() {
  // 1. Nothing in the pref path: a new install. ONE HAND + RIGHT, and the
  //    INI is written at once so the decision sticks.
  {
    std::string dir = fresh_pref_dir();
    load_preferences();
    assert(preferences_first_launch());
    assert(g_prefs.touch_one_hand);
    assert(g_prefs.touch_handedness == 2);
    assert(!g_prefs.touch_help_done);  // the first game still shows the card
    assert(!g_prefs.tutorial_done);
    std::string ini = contents(dir + "preferences.ini");
    assert(ini.find("touch_one_hand=1\n") != std::string::npos);
    assert(ini.find("touch_handedness=2\n") != std::string::npos);
    assert(ini.find("tutorial_done=0\n") != std::string::npos);
    // The install now looks old on every later launch, whatever play
    // leaves beside the INI — and reads back as the layout it chose.
    touch(dir + "stats.dat");
    g_prefs.touch_one_hand = false;
    load_preferences();
    assert(!preferences_first_launch());
    assert(g_prefs.touch_one_hand);
    assert(g_prefs.touch_handedness == 2);
    assert(!g_prefs.tutorial_done); // pending tutorial survives a restart
    g_prefs.tutorial_done = true;
    save_preferences();
    load_preferences();
    assert(g_prefs.tutorial_done);
  }

  // 2. No INI, but play left a file behind (a mobile install that never
  //    changed a setting): an old install — classic layout, no write.
  {
    static const char *const files[] = {
        "savegame.dat", "online_savegame.dat", "stats.dat", "highscore.dat",
        "pending_achievements.dat", "netplay_resume.dat"};
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
      std::string dir = fresh_pref_dir();
      touch(dir + files[i]);
      load_preferences();
      assert(!preferences_first_launch());
      assert(!g_prefs.touch_one_hand);
      assert(g_prefs.touch_handedness == 1);
      assert(g_prefs.tutorial_done);
      assert(!exists(dir + "preferences.ini"));
    }
    // The replays DIRECTORY counts too.
    std::string dir = fresh_pref_dir();
    assert(mkdir((dir + "replays").c_str(), 0700) == 0);
    load_preferences();
    assert(!preferences_first_launch());
    assert(!g_prefs.touch_one_hand);
    assert(!exists(dir + "preferences.ini"));
    assert(g_prefs.tutorial_done);
  }

  // 3. An INI from a build that predates the keys: the layout that INI was
  //    written under, i.e. the classic one; the file is left alone.
  {
    std::string dir = fresh_pref_dir();
    touch(dir + "preferences.ini", "fullscreen=0\nstar_density=0.50\n");
    load_preferences();
    assert(!preferences_first_launch());
    assert(!g_prefs.touch_one_hand);
    assert(g_prefs.touch_handedness == 1);
    assert(!g_prefs.fullscreen);
    assert(g_prefs.tutorial_done);
    assert(contents(dir + "preferences.ini") == "fullscreen=0\nstar_density=0.50\n");
  }

  // 4. Explicit values win, whatever they are.
  {
    std::string dir = fresh_pref_dir();
    touch(dir + "preferences.ini", "touch_one_hand=0\ntouch_handedness=0\n");
    load_preferences();
    assert(!g_prefs.touch_one_hand);
    assert(g_prefs.touch_handedness == 0);
    touch(dir + "preferences.ini", "touch_one_hand=1\ntouch_handedness=1\n");
    load_preferences();
    assert(g_prefs.touch_one_hand);
    assert(g_prefs.touch_handedness == 1);
  }

  // 5. An INI that exists but cannot be READ (EACCES, an I/O error): not
  //    a fresh install, whatever else the directory holds — the file is
  //    left exactly as it was and the struct defaults stand.
  {
    std::string dir = fresh_pref_dir();
    const std::string ini = "touch_one_hand=0\ntouch_handedness=0\nstar_density=0.50\n";
    touch(dir + "preferences.ini", ini.c_str());
    fail_reads = true;
    load_preferences();
    fail_reads = false;
    assert(!preferences_first_launch());
    assert(!g_prefs.touch_one_hand);
    assert(g_prefs.touch_handedness == 1);
    assert(contents(dir + "preferences.ini") == ini);
    // Readable again: the saved values are still there to read.
    load_preferences();
    assert(!g_prefs.touch_one_hand);
    assert(g_prefs.touch_handedness == 0);
  }

  // 6. A peek on an empty pref path (the shot/video harnesses, the signal
  //    self-test): struct defaults, no decision, nothing written.
  {
    std::string dir = fresh_pref_dir();
    load_preferences(false);
    assert(!preferences_first_launch());
    assert(!g_prefs.touch_one_hand);
    assert(g_prefs.touch_handedness == 1);
    assert(!exists(dir + "preferences.ini"));
    // ...and a peek still reads an INI that is there.
    touch(dir + "preferences.ini", "touch_one_hand=1\ntouch_handedness=2\n");
    load_preferences(false);
    assert(g_prefs.touch_one_hand);
    assert(g_prefs.touch_handedness == 2);
  }

  // 7. The RESOLUTION row's height (port_display.h): native by default,
  //    round-trips, ignores heights the row can't show, and reads the first
  //    console builds' render_4k key.
  {
    std::string dir = fresh_pref_dir();
    touch(dir + "preferences.ini", "fullscreen=0\n");
    load_preferences();
    assert(g_prefs.render_height == 0);
    g_prefs.render_height = 1440;
    save_preferences();
    load_preferences();
    assert(g_prefs.render_height == 1440);
    touch(dir + "preferences.ini", "render_height=999\n");
    load_preferences();
    assert(g_prefs.render_height == 0);
    touch(dir + "preferences.ini", "render_4k=1\n");
    load_preferences();
    assert(g_prefs.render_height == 2160);
    touch(dir + "preferences.ini", "render_4k=0\n");
    load_preferences();
    assert(g_prefs.render_height == 1080);
  }

  // 8. The WINDOW MODE row (port_display.h): fullscreen + borderless. An
  //    INI from before the key opens the classic (non-borderless)
  //    fullscreen; both keys round-trip, and fullscreen= stays the line an
  //    older build reads.
  {
    std::string dir = fresh_pref_dir();
    touch(dir + "preferences.ini", "fullscreen=1\n");
    load_preferences();
    assert(g_prefs.fullscreen);
    assert(!g_prefs.borderless);
    g_prefs.borderless = true;
    save_preferences();
    load_preferences();
    assert(g_prefs.fullscreen && g_prefs.borderless);
    assert(contents(dir + "preferences.ini").find("fullscreen=1\n") != std::string::npos);
    g_prefs.fullscreen = false;  // WINDOWED keeps the kind for the toggle
    save_preferences();
    load_preferences();
    assert(!g_prefs.fullscreen && g_prefs.borderless);
  }

  // 9. The VIDEO sub-menu's PARALLAX row: ON by default (and for pre-key
  //    INIs), round-trips OFF and ON through preferences.ini.
  {
    std::string dir = fresh_pref_dir();
    touch(dir + "preferences.ini", "star_density=0.50\n");
    load_preferences();
    assert(g_prefs.parallax);
    g_prefs.parallax = false;
    save_preferences();
    assert(contents(dir + "preferences.ini").find("parallax=0\n") != std::string::npos);
    load_preferences();
    assert(!g_prefs.parallax);
    g_prefs.parallax = true;
    save_preferences();
    load_preferences();
    assert(g_prefs.parallax);
  }

  // 10. Explicit read-only mode (set_preferences_read_only, switched on by
  //     ShotScene and VideoCapture): save_preferences() is suppressed at the
  //     save boundary so temporary scene overrides never overwrite a player's
  //     preferences.ini, while load_preferences(false) itself leaves saving
  //     enabled for ports that peek at startup when storage is not ready yet.
  {
    std::string dir = fresh_pref_dir();
    const std::string seeded = "parallax=1\nhud_scale=1.5000\n";
    touch(dir + "preferences.ini", seeded.c_str());

    // A bare peek does NOT disable later saves (console port invariant).
    load_preferences(false);
    assert(g_prefs.parallax && g_prefs.hud_scale == 1.5f);
    g_prefs.parallax = false;
    save_preferences();
    assert(contents(dir + "preferences.ini").find("parallax=0\n") != std::string::npos);

    // Explicit read-only suppresses writes to both missing and existing INIs.
    std::string ro_dir = fresh_pref_dir();
    set_preferences_read_only(true);
    load_preferences(false);
    g_prefs.parallax = false;
    g_prefs.hud_scale = 1.75f;
    save_preferences();
    assert(!exists(ro_dir + "preferences.ini"));

    touch(ro_dir + "preferences.ini", seeded.c_str());
    load_preferences(false);
    assert(g_prefs.parallax && g_prefs.hud_scale == 1.5f);
    g_prefs.parallax = false;
    g_prefs.hud_scale = 1.0f;
    save_preferences();
    assert(contents(ro_dir + "preferences.ini") == seeded);

    set_preferences_read_only(false);
    save_preferences();
    assert(contents(ro_dir + "preferences.ini").find("parallax=0\n") != std::string::npos);
  }

  std::printf("preferences_test: all checks passed\n");
  return 0;
}
