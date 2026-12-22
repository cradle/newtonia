// Integration regressions against the real game and tutorial. The runner
// uses -fno-access-control to inspect state without adding production APIs.
#include "glgame.h"
#include "tutorial.h"
#include "glship.h"
#include "asteroid.h"
#include "preferences.h"
#include "touch_controls.h"
#include "typer.h"
#include "gl_compat.h"
#include "achievements.h"
#include "stats.h"
#include "port_display.h"
#include "menu.h"
#include "shot_scene.h"
#include <SDL.h>
#include <SDL_mixer.h>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <fstream>
#include <iterator>

#if defined(NEWTONIA_PORT_RESOLUTION)
// The desktop entry point (glut.cpp, left out of this build) supplies the
// RESOLUTION hooks; the test draws at the window size and changes nothing.
void port_render_resolution_changed() {}
void port_render_size(int *w, int *h) { *w = 0; *h = 0; }
int port_render_max_height() { return 0; }
bool port_render_windowed() { return false; }
#endif
#if defined(NEWTONIA_PORT_WINDOW_MODE)
int port_window_modes(const int **modes) {
  static const int m[] = {PORT_WINDOW_WINDOWED};
  *modes = m;
  return 1;
}
int port_window_mode() { return PORT_WINDOW_WINDOWED; }
void port_set_window_mode(int) {}
bool port_window_mode_offered() { return true; }
#endif

static void press(GLGame &g, unsigned char key) {
  g.keyboard(key, 0, 0);
  g.keyboard_up(key, 0, 0);
}

// Let an open prompt's answer window arm (PROMPT_ARM_MS) without running
// the sim: the tutorial's own clock is all it reads.
static void arm(GLGame &g) { g.tutorial_->time_ += 600; }

static void tap_row(GLGame &g, int index, int count, unsigned char release = '\r') {
  arm(g);
  TapBand row = Tutorial::prompt_row(index, count);
  // A real native/web tap: key-down, position, synthesized key-up.
  g.keyboard('\r', 0, 0);
  g.touch_tap(0.5f, 0.5f - (row.y - row.size) / (2 * Typer::scaled_window_height));
  g.keyboard_up(release, 0, 0);
}

static std::string contents(const std::string &path) {
  std::ifstream f(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

int main(int argc, char **argv) {
  assert(argc == 2);
  const std::string scenario = argv[1];
  if (scenario == "touch" || scenario == "touch-one" || scenario == "touch-resume")
    SDL_setenv("NEWTONIA_FORCE_TOUCH", "1", 1);
  assert(SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) == 0);
  assert(Mix_OpenAudio(44100, MIX_DEFAULT_FORMAT, 2, 1024) == 0);
  SDL_Window *window = SDL_CreateWindow("Tutorial regression", 0, 0, 800, 600,
                                       SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
  if (!window) { fprintf(stderr, "%s\n", SDL_GetError()); return 1; }
  assert(SDL_GL_CreateContext(window));
  gles2_init();
  Typer::resize(800, 600);
  g_prefs.tutorial_done = false;
  g_prefs.touch_handedness = 2;
  GLGame *g = GLGame::start_tutorial(PAD_NONE);
  g->resize(800, 600);
  Tutorial *t = g->tutorial_;
  Ship *ship = g->players->front()->ship;
  if (scenario == "handoff") {
    t->enter_step(*g, Tutorial::FIRE);
    assert(Asteroid::num_killable == 3);
    t->finish(*g);
    GLGame *next = dynamic_cast<GLGame *>(g->get_next_state());
    assert(next && !next->in_tutorial());
    const int expected = (int)next->objects->size();
    delete g;
    assert(Asteroid::num_killable == expected);
    next->tick(16);
    assert(!next->level_cleared && next->generation == 0);
    // Avoid writing a save from the fixture's real-game successor.
    next->save_dirty_ = false;
    delete next;
  } else if (scenario == "touch" || scenario == "touch-one") {
    assert(t->step() == Tutorial::INPUT);
    bool one = scenario == "touch-one";
    tap_row(*g, one ? 0 : 1, 2);
    assert(t->step() == Tutorial::HAND);
    assert(g_prefs.touch_one_hand == one);
    assert(!g->touch_zoom_active());
    g->keyboard('\r', 0, 0);
    g->touch_tap(0.5f, 0.02f); // outside the card must not confirm
    g->keyboard_up('\r', 0, 0);
    assert(t->step() == Tutorial::HAND);
    // Native/web centre pause zones send Enter down but P up. Choosing
    // HAND must consume that release even though the prompt just closed.
    tap_row(*g, one ? 2 : 1, one ? 3 : 2, 'p');
    assert(t->step() == Tutorial::LAUNCH && g_prefs.touch_handedness == 2);
    assert(g->running);
    // A subsequent deliberate pause still works.
    g->keyboard('\r', 0, 0);
    g->keyboard_up('p', 0, 0);
    assert(!g->running);
    press(*g, 'p');
    assert(g->running);
    // A tap may have no legacy release after changing the touch layout.
    t->enter_step(*g, Tutorial::HAND);
    arm(*g);
    TapBand left = Tutorial::prompt_row(0, one ? 3 : 2);
    g->touch_tap(0.5f, 0.5f - (left.y - left.size) / (2 * Typer::scaled_window_height));
    assert(t->step() == Tutorial::LAUNCH && g_prefs.touch_handedness == 0);
    press(*g, 'p');
    assert(!g->running);
    press(*g, 'p');
    assert(g->running);
    ship->respawn(g->grid, false);
    t->tick(*g, 16);
    assert(t->step() == Tutorial::TURN);
    t->enter_step(*g, Tutorial::THRUST);
    ship->position = t->beacon_;
    t->tick(*g, 16);
    assert(t->step() == Tutorial::FIRE && !t->beacon_on_);
    assert(g->touch_zoom_active());
    delete g;
  } else if (scenario == "pause") {
    t->enter_step(*g, Tutorial::CAMERA);
    g->focus_lost();
    assert(!g->running);
    g->keyboard_up('p', 0, 0);
    assert(g->running);
    assert(t->step() == Tutorial::CAMERA && t->owns_input());
    // A held gameplay fire released into a new card cannot answer it.
    g->keyboard_up(' ', 0, 0);
    assert(t->step() == Tutorial::CAMERA);
    // Too soon: a confirm the instant the card opens is not an answer.
    press(*g, '\r');
    assert(t->step() == Tutorial::CAMERA);
    arm(*g);
    press(*g, 's'); press(*g, '\r');
    assert(t->step() == Tutorial::TURN && !g_prefs.player_keys[0].rotate_view);
    t->enter_step(*g, Tutorial::CAMERA);
    arm(*g);
    press(*g, '\r');
    assert(t->step() == Tutorial::FIRE);
    delete g;
  } else if (scenario == "coasting") {
    ship->respawn(g->grid, false);
    ship->velocity = Point(0, 0.4f);
    ship->facing = Point(0, 1);
    t->enter_step(*g, Tutorial::FIRE);
    for (Asteroid *rock : *g->objects) {
      Point offset = rock->position.closest_to(ship->position) - ship->position;
      assert(std::fabs(offset.x()) > ship->radius + rock->radius + 120.0f);
      assert(rock->velocity.magnitude() == 0);
    }
    for (int ms = 0; ms < 3000; ms += 16) g->tick(16);
    assert(ship->is_alive() && t->step() == Tutorial::FIRE);
    delete g;
  } else if (scenario == "actions") {
    ship->respawn(g->grid, false);
    ship->boost(); // a boost from the previous lesson is not completion
    t->enter_step(*g, Tutorial::BOOST);
    t->tick(*g, 16);
    assert(t->step() == Tutorial::BOOST);
    ship->boost_cooldown_left = 0;
    ship->boost();
    ship->weapons_fired_mask = 1u << (int)Save::WeaponEntry::Kind::Missile;
    t->tick(*g, 16);
    assert(t->step() == Tutorial::SECONDARY);
    t->tick(*g, 16);
    assert(t->step() == Tutorial::SECONDARY);
    // Collect the actual tutorial crate and fire its weapon through the sim.
    g->pickups->front()->apply(ship);
    press(*g, 'x');
    for (int ms = 0; ms < 400; ms += 16) g->tick(16);
    assert(t->step() == Tutorial::WRAP && g_prefs.tutorial_done);
    // A shot fired as the card opens is absorbed, not an answer.
    press(*g, ' '); t->tick(*g, 16);
    assert(t->step() == Tutorial::WRAP);
    for (int ms = 0; ms < 1100; ms += 16) t->tick(*g, 16);
    assert(t->step() == Tutorial::WRAP);
    press(*g, ' '); t->tick(*g, 16);
    assert(t->step() == Tutorial::DONE);
    press(*g, ' '); t->tick(*g, 16);
    assert(t->step() == Tutorial::DONE && !g->get_next_state());
    delete g;
  } else if (scenario == "persistence") {
    char *dir = SDL_GetPrefPath("cc.gfm", "newtonia");
    const char *files[] = {"savegame.dat", "stats.dat", "highscore.dat"};
    for (const char *file : files) std::ofstream(std::string(dir) + file) << "existing player data";
    ship->respawn(g->grid, false);
    for (int ms = 0; ms < 61000; ms += 16) g->tick(16);
    g->save_progress();
    assert(Achievements::unlocks_suppressed());
    assert(!g->replay_);
    delete g;
    for (const char *file : files)
      assert(contents(std::string(dir) + file) == "existing player data");
    SDL_free(dir);
  } else if (scenario == "controller") {
    int device = SDL_JoystickAttachVirtual(SDL_JOYSTICK_TYPE_GAMECONTROLLER,
                                          SDL_CONTROLLER_AXIS_MAX, SDL_CONTROLLER_BUTTON_MAX, 0);
    assert(device >= 0);
    SDL_GameController *pad = SDL_GameControllerOpen(device);
    assert(pad);
    PadId id = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(pad));
    g->players->front()->set_controller(id);
    t->enter_step(*g, Tutorial::CAMERA);
    SDL_Event event = {};
    event.type = SDL_CONTROLLERBUTTONDOWN;
    event.cbutton.which = id + 100; // unseated pads cannot choose for P1
    event.cbutton.button = SDL_CONTROLLER_BUTTON_A;
    g->controller(event);
    assert(t->step() == Tutorial::CAMERA);
    g->toggle_pause();
    event.cbutton.which = id;
    event.cbutton.button = SDL_CONTROLLER_BUTTON_START;
    g->controller(event);
    assert(g->running && t->step() == Tutorial::CAMERA);
    event.cbutton.button = SDL_CONTROLLER_BUTTON_A;
    g->controller(event);
    assert(t->step() == Tutorial::CAMERA);  // too soon to answer
    arm(*g);
    g->controller(event);
    assert(t->step() == Tutorial::FIRE);
    delete g;
  } else if (scenario == "pad-adopt") {
    // TUTORIAL picked with the keyboard: seat 1 holds no pad, and the
    // join paths are closed. The first press on a pad adopts seat 1.
    int device = SDL_JoystickAttachVirtual(SDL_JOYSTICK_TYPE_GAMECONTROLLER,
                                          SDL_CONTROLLER_AXIS_MAX, SDL_CONTROLLER_BUTTON_MAX, 0);
    assert(device >= 0);
    SDL_GameController *pad = SDL_GameControllerOpen(device);
    assert(pad);
    PadId id = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(pad));
    GLShip *pilot = g->players->front();
    assert(pilot->controller_id() == PAD_NONE);
    SDL_Event event = {};
    event.type = SDL_CONTROLLERBUTTONDOWN;
    event.cbutton.which = id;
    event.cbutton.button = SDL_CONTROLLER_BUTTON_A;
    g->controller(event);
    assert(g->players->size() == 1 && pilot->controller_id() == id);
    assert(pilot->using_pad());
    delete g;
  } else if (scenario == "touch-resume") {
    // Disconnecting a pad pauses INPUT/HAND without closing the question.
    // The web bridge must relinquish prompt ownership so its play button
    // sends P instead of forwarding an inert canvas tap.
    int device = SDL_JoystickAttachVirtual(SDL_JOYSTICK_TYPE_GAMECONTROLLER,
                                          SDL_CONTROLLER_AXIS_MAX, SDL_CONTROLLER_BUTTON_MAX, 0);
    assert(device >= 0);
    SDL_GameController *pad = SDL_GameControllerOpen(device);
    assert(pad);
    PadId id = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(pad));
    for (Tutorial::Step step : {Tutorial::INPUT, Tutorial::HAND}) {
      t->enter_step(*g, step);
      g->players->front()->set_controller(id);
      assert(g->tutorial_prompt_active());
      g->controller_removed(id);
      assert(!g->running && t->owns_input());
      assert(!g->tutorial_prompt_active());
      press(*g, 'p');  // the HTML play button's key pair
      assert(g->running && g->tutorial_prompt_active());
      assert(t->step() == step);
      tap_row(*g, 0, step == Tutorial::INPUT ? 2 : 3);
      assert(t->step() == (step == Tutorial::INPUT ? Tutorial::HAND : Tutorial::LAUNCH));
    }
    SDL_GameControllerClose(pad);
    SDL_JoystickDetachVirtual(device);
    delete g;
  } else if (scenario == "portrait") {
    // A portrait phone shows ~420 units either side: the skip beacon and
    // the practice fan must land inside that.
    g->resize(540, 1170);
    ship->respawn(g->grid, false);
    t->tick(*g, 16);
    assert(t->step() == Tutorial::TURN && t->skip_on_);
    Point sk = t->skip_beacon_.closest_to(ship->position) - ship->position;
    assert(sk.magnitude() < 400.0f);
    t->enter_step(*g, Tutorial::FIRE);
    for (Asteroid *rock : *g->objects) {
      Point o = rock->position.closest_to(ship->position) - ship->position;
      assert(o.magnitude() + rock->radius < 420.0f);
    }
    delete g;
  } else if (scenario == "shot-options") {
    // Closing OPTIONS inside a NEWTONIA_SHOT scene calls Menu::close_options()
    // -> save_preferences(), which must leave the profile's preferences.ini
    // byte-for-byte untouched despite scene overrides like `parallax off`.
    delete g;
    char *pref = SDL_GetPrefPath("cc.gfm", "newtonia");
    assert(pref);
    std::string dir(pref);
    SDL_free(pref);
    const std::string ini_path = dir + "preferences.ini";
    const std::string seeded = "parallax=1\nhud_scale=1.5000\n";
    {
      FILE *f = fopen(ini_path.c_str(), "wb");
      assert(f);
      fputs(seeded.c_str(), f);
      fclose(f);
    }
    const std::string scene_path = dir + "close_options.shot";
    {
      FILE *f = fopen(scene_path.c_str(), "wb");
      assert(f);
      fputs("seed 3\n"
            "parallax off\n"
            "menu\n"
            "sim 4500\n"
            "key enter 200\n"
            "key down 700\n"
            "key enter 1200\n"
            "key down 1600\n"
            "key down 1900\n"
            "key down 2200\n"
            "key down 2500\n"
            "key down 2800\n"
            "key enter 3300\n"
            "key esc 3600\n"
            "key esc 3900\n", f);
      fclose(f);
    }
    SDL_setenv("NEWTONIA_TUTORIAL", "0", 1);
    SDL_setenv("NEWTONIA_SHOT", (dir + "out.png").c_str(), 1);
    SDL_setenv("NEWTONIA_SHOT_SCENE", scene_path.c_str(), 1);
    assert(ShotScene::init());
    load_preferences(false);
    State *st = ShotScene::build_state();
    Menu *m = dynamic_cast<Menu *>(st);
    assert(m);
    m->resize(800, 600);
    assert(!g_prefs.parallax && g_prefs.hud_scale == 1.0f);
    bool saw_video = false;
    for (int t_ms = 0; t_ms < ShotScene::sim_ms(); t_ms += 16) {
      ShotScene::pump_keys(m, t_ms);
      m->tick(16);
      if (m->options_mode_ && m->video_mode_) saw_video = true;
    }
    assert(saw_video);
    assert(!m->options_mode_ && !m->video_mode_);  // second Esc closed Options
    assert(contents(ini_path) == seeded);
    delete m;
  } else {
    assert(false && "unknown scenario");
  }
  printf("tutorial_test: %s passed\n", scenario.c_str());
  return 0;
}
