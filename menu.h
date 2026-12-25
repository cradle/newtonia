#ifndef MENU_H
#define MENU_H

#include <SDL.h>
#include <map>
#include <string>
#include <vector>
#include "state.h"
#include "savegame.h"
#include "net_board.h"
#include "net_identity.h"
#include "preferences.h"  // MAX_PLAYERS sizes the per-player option arrays

class Menu : public State {
public:
  Menu();
  virtual ~Menu();

  void draw() override;
  void keyboard(unsigned char key, int x, int y) override;
  void keyboard_up(unsigned char key, int x, int y) override;
  void controller(SDL_Event event) override;
  void tick(int delta) override;
  void touch_tap(float nx, float ny) override;
  bool back_pressed() override;

private:
  // The single menu decision ladder: w/s move, a/d adjust (options),
  // Enter/space confirm, Esc backs out one level. Fed by keyboard_up (after
  // per-platform touch filtering) and by controller() via the shared
  // State::nav_key_from_controller translation, so keyboard and pad behave
  // identically on every menu screen. src is the pad that produced a
  // confirm (bound to player 1), null for real keyboard input.
  void nav_input(unsigned char key, PadId src);
  void confirm_selection(PadId pad);
  int  max_menu_items() const;
  // RESUME HOSTING row (NETPLAY.md host process-death resume): shown at
  // the top when a fresh NetResume ticket + online save survived a killed
  // hosting process and the room's reclaim grace may still be open.
  // Expiry, or picking any other way into a game, deletes both files.
  int  base_menu_rows() const;  // rows above ONLINE: tutorial?/resume?/continue?/new
  int  continue_row_index() const;  // -1 when hidden
  bool take_launch_shortcut();       // act on a launcher shortcut (launch_shortcut.h)
  void decline_net_resume();
  void scan_net_resume();
  // ONLINE row (netplay lobby): only on builds with a net backend.
  bool show_online_row() const;
  int  online_row_index() const;  // -1 when the row is hidden
  // OPTIONS row: always shown. The options screen works on keyboard,
  // controller, and touch (tap a row to cycle its value).
  bool show_options_row() const;
  int  options_row_index() const;  // -1 when hidden
  // REPLAYS row (REPLAY.md R3): shown only while at least one .nrp exists.
  // The list screen offers one row per existing file — CURRENT RUN
  // (live/resumable offline), LAST RUN (most recently completed offline),
  // ONLINE RUN (the most recent online session, ended or abandoned) and
  // BEST RUN — with score/level/date; files this build can't parse render
  // as unselectable rows naming the reason (damaged / newer version).
  // Selecting a row starts R2 playback. A replay only exists once the
  // pilot has played (the tutorial records none), so the start screen
  // shows it too — an online-only pilot never latches tutorial_done.
  bool show_replays_row() const { return !replay_rows_.empty(); }
  int  replays_row_index() const;  // -1 when hidden
  void scan_replays();             // rebuild replay_rows_ from disk
  void open_replays();
  // LEADERBOARD row/screen (LEADERBOARD.md L3): shown only when the build
  // has a NetBoard backend and online play is allowed. The list screen
  // fetches the current season's top rows (SOLO/CO-OP toggle on the first
  // selectable row), shows the player's own standing (rank-of footer, or
  // " - YOU" on their visible row), lets a row with a stored replay be
  // downloaded and watched, and carries the UPLOAD BEST RUN retry action.
  bool show_board_row() const;
  int  board_row_index() const;    // -1 when hidden
  void open_board();
  void close_board();
  // STATS screen: read-only lifetime numbers (stats.dat + the high score)
  // with the killable-special-type checklist. The new-player start screen
  // hides it only while there is nothing to show: once stats.dat or a high
  // score says the pilot has played (online play never latches
  // tutorial_done), it appears there too.
  bool show_stats_row() const { return !new_player_ || has_stats_; }
  int  stats_row_index() const;    // -1 when hidden
  // EXIT row (last): only on the Android Auto car display, which has no
  // Back/Home route out of the app (see menu.cpp).
  bool show_account_row() const;   // SWITCH PROFILE (cloud_sync.h)
  int  account_row_index() const;  // -1 when hidden
  bool show_exit_row() const;
  int  exit_row_index() const;     // -1 when hidden
  void quit_app();                 // leave the app (platform-appropriate)
  // The HIGH SCORE block under the rows: only with a score to show, and
  // never on the new-player start screen (stat-free by design; the
  // tutorial nudge sits in its slot).
  bool show_high_score() const { return high_score > 0 && !new_player_; }
  // Structured board-screen geometry (one definition for draw AND taps):
  // a compact control pair up top, a fixed-pitch score table under column
  // headers, the UPLOAD action and status footer anchored at the bottom —
  // NOT the options screens' spread-N-rows-over-the-band layout, which
  // scattered this screen's few entries structurelessly.
  int  board_entry_y(int e) const;   // centre y of entry e (or offscreen)
  int  board_entry_at(float y) const;// entry at ortho y, -1 = none
  void board_ensure_visible();       // slide the window onto board_sel_
  void board_request();            // (re)fetch top + rank-of for board_players_
  void board_load_best();          // load the browsed board's best slot
  int  board_up_phase_shown() const; // board_up_phase_, but only on ITS board
  void board_poll();               // drive NetBoard events (from tick)
  void board_nav_confirm();        // confirm on the current selection
  // A score row whose player's platform profile can be shown (net_policy.h)
  // answers confirm with a short picker, WATCH REPLAY / VIEW PROFILE /
  // BACK, where every other row goes straight to its replay. Cursor
  // screens only: no touch platform has a profile to show.
  NetIdentity board_row_identity(const NetBoard::Row &r) const;
  bool board_row_can_profile(const NetBoard::Row &r) const;
  std::string board_row_name(const NetBoard::Row &r, bool *attested) const;
  // account -> the platform's name last logged for it (board_row_name).
  mutable std::map<std::string, std::string> board_named_;
  enum BoardPick { BOARD_PICK_WATCH, BOARD_PICK_PROFILE, BOARD_PICK_BACK };
  int  board_pick_count() const;
  BoardPick board_pick_at(int i) const;
  void board_pick_nav(unsigned char key, bool confirm);
  void board_pick_confirm();
  void board_draw_pick();
  void board_watch_row(const NetBoard::Row &r);
  void board_cycle_season(int dir);// step the browsed season (SEASON row)
  bool board_transfer_busy() const;// a fetch or upload is in flight
  int  board_entry_count() const;  // toggle row + score rows + upload row
  bool board_upload_row_shown() const;
  bool board_best_on_board() const;   // local best is a visible row
  const char *board_upload_status_text() const;  // phase-3 label
  void board_start_upload();
  struct ReplayRow {
    std::string label;   // CURRENT RUN / LAST RUN / ONLINE RUN / BEST RUN
    std::string path;
    bool ok;             // readable by this build (status == HEADER_OK)
    // Why not, when !ok — the row prints this instead of score/level/date,
    // so a damaged file and one from a newer build read differently.
    int status;          // Replay::HeaderStatus
    uint32_t score, level;
    std::string date;    // YYYY-MM-DD from the header's creation date
  };
  // The unselectable row's text for a status that isn't HEADER_OK.
  static const char *replay_status_text(int status);
  // Shared vertical row layout for the main menu (desktop cursor rows and
  // touch tap targets use the same geometry).
  static int menu_row_size();
  // dimmed (optional, one flag per row): rows drawn at the dim colour.
  void draw_menu_rows(const std::vector<std::string> &rows,
                      const std::vector<bool> *dimmed = nullptr);
  // The launch cloud hold (CloudSync::first_sync_pending): TUTORIAL,
  // CONTINUE and NEW GAME wait until this launch's first cloud copy has
  // merged, or the hold gives up, so a run is never started or resumed
  // over a stale local save. True when row is one of them and it holds.
  bool cloud_held_row(int row) const;
  // Back on the top level while a port's hold can be given up
  // (CloudSync::save_hold_cancel): true when it was.
  bool cancel_save_hold();
  int  menu_row_at(float ny) const;  // -1 when the tap misses every row
  void open_options();
  void close_options();
  // AUDIO sub-screen (volume rows, drawn with the options row machinery).
  // Opened from the options list's AUDIO row; back returns to options.
  void open_audio();
  void close_audio();
  // CAMERA sub-screen (per-player smoothing/rotation/zoom rows, same
  // machinery). Opened from the options list's CAMERA row.
  void open_camera();
  void close_camera();
  // VIDEO sub-screen (star density, parallax, HUD size, resolution, window
  // mode). Opened from the options list's VIDEO row.
  void open_video();
  void close_video();
  void rebuild_starfield();
  void adjust_active_row(int delta, bool wrap = false);

  int currentTime;
  int high_score;
  bool has_stats_ = false;  // Stats::any() or a high score (ctor)
  bool has_save_ = false;
  // The new-player START SCREEN (tutorial.h): while the tutorial has not
  // been done or skipped — and no save exists — the full menu gains a
  // TUTORIAL row on top, drops STATS and REPLAYS, and shows a nudge in
  // the high score slot. Decided in
  // the ctor from Preferences::tutorial_done, NEWTONIA_TUTORIAL=0/1
  // overriding.
  bool new_player_ = false;
  int  tutorial_rows() const { return new_player_ ? 1 : 0; }
  // CloudSync::local_generation() when the fields above were last read: a
  // save or high score arriving from another device (iCloud, cloud_sync.h)
  // refreshes them on the top-level menu.
  uint32_t cloud_gen_ = 0;
  void refresh_from_cloud();
  bool storage_moving();
  bool has_net_resume_ = false;      // RESUME HOSTING row shown
  bool net_resume_scanned_ = false;  // ticket checked (first tick, not ctor)
  std::string net_resume_code_;      // its room code, for the row label
  Uint32 net_resume_expire_at_ = 0;  // SDL_GetTicks() when grace runs out
  int  menu_selection = 0;
  bool options_mode_ = false;
  bool replays_mode_ = false;
  bool stats_mode_   = false;      // STATS screen up (read-only; band exits)
  int  replay_sel_ = 0;                 // cursor in the replays list
  std::vector<ReplayRow> replay_rows_;  // rebuilt by scan_replays()
  // ---- leaderboard screen state (LEADERBOARD.md L3) ----
  bool board_mode_ = false;
  NetBoard *board_net_ = nullptr;       // owned; non-null while screen open
  int  board_players_ = 1;              // 1 = SOLO board, 2 = CO-OP
  int  board_sel_ = 0;                  // cursor over board_entry_count()
  int  board_scroll_ = 0;               // first visible table row
  std::vector<NetBoard::Row> board_rows_;
  bool board_loading_ = false;          // top fetch in flight
  bool board_error_ = false;            // socket closed / worker error
  int  board_your_rank_ = 0;            // rank-of answer (0 = none); a stale
                                        // answer is dropped by matching the
                                        // worker-echoed players field
  std::string board_season_;            // the BROWSED season (SEASON row)
  std::string board_build_season_;      // this build's stamp (the default)
  // The browsed board's OWN best slot (best is per-board: solo best.nrp /
  // co-op best_coop.nrp — LEADERBOARD.md). Reloaded by board_load_best()
  // on every board_request so a SOLO/CO-OP flip swaps the upload
  // candidate along with the rows.
  std::string board_best_season_;       // that slot's season (upload gate)
  // The worker's season list (newest first; the build's season is kept at
  // the front even before it has rows). Single-entry until the seasons
  // answer lands — cycling is a no-op then.
  std::vector<NetBoard::Season> board_seasons_;
  std::string board_best_run_id_;       // own-row detection (decimal string)
  uint32_t board_best_score_ = 0;       // rank-of query + upload row label
  bool board_best_clean_ = false;       // upload row shown only for a clean best
  int  board_up_phase_ = 0;             // 0 idle, 1 uploading, 2 placed, 3 failed
  int  board_up_players_ = 1;           // the board that upload belongs to
  int  board_up_rank_ = 0;
  std::string board_up_reason_;
  bool board_up_retried_ = false;       // an unverified upload retried once
  int  board_up_retry_deadline_ = 0;    // currentTime to give up polling (0=idle)
  std::string board_up_sent_cred_;      // rejected credential (retry waits for
                                        // a different one)
  bool board_fetching_ = false;         // replay download in flight
  bool board_viewer_sent_ = false;      // this socket's list said who asks
  bool board_pick_ = false;             // the row picker is up
  int  board_pick_sel_ = 0;
  NetBoard::Row board_pick_row_;        // its row, copied: the list can
                                        // be replaced under the picker
  int  sensitivity_index_[MAX_PLAYERS] = {2, 2, 2, 2};  // per-player index into SENSITIVITY_VALUES
  int  smoothing_index_[MAX_PLAYERS]   = {1, 1, 1, 1};  // per-player index into SMOOTHING_VALUES (1=NORMAL=0.004)
  int  star_density_index_   = 4;       // index into STAR_DENSITY_MULTIPLIERS (4=full)
  bool star_density_dirty_   = false;   // true once STAR DENSITY was stepped (preserves custom INI values otherwise)
  int  parallax_index_       = 1;       // 0=OFF, 1=ON (Preferences::parallax)
  int  hud_size_index_       = 0;       // index into HUD_SIZE_VALUES (0=NORMAL=1.0)
  int  camera_index_[MAX_PLAYERS]      = {1, 1, 1, 1};  // per-player: 0=FIXED, 1=ROTATE
  int  friendly_fire_index_  = 0;       // 0=OFF, 1=ON (Preferences::friendly_fire)
  int  vibration_index_      = 1;       // 0=OFF, 1=ON (Preferences::vibration)
  int  resolution_index_     = 0;       // RESOLUTION_LABELS index (Preferences::render_height; port_display.h)
  int  window_mode_index_    = 0;       // WINDOW MODE row step (port_window_modes; port_display.h)
  int  auto_record_index_    = 0;       // 0=OFF, 1=ON (Preferences::auto_record_replays)
  int  input_index_          = 0;       // 0=TWO HANDS, 1=ONE HAND (Preferences::touch_one_hand)
  int  handedness_index_     = 1;       // 0=LEFT, 1=CENTRE, 2=RIGHT (Preferences::touch_handedness)
  int  leaderboard_index_    = 1;       // 0=OFF, 1=ON (Preferences::leaderboard_prompts)
  int  master_volume_index_  = 4;       // index into VOLUME_VALUES (4=FULL)
  int  music_volume_index_   = 4;       // index into VOLUME_VALUES (4=FULL)
  int  zoom_index_[MAX_PLAYERS]        = {2, 2, 2, 2};  // per-player index into ZOOM_VALUES (2=NORMAL=1.0)
  int  speed_zoom_index_[MAX_PLAYERS]  = {1, 1, 1, 1};  // per-player index into SPEED_ZOOM_VALUES (1=SUBTLE=0.25)
  bool audio_mode_ = false;             // AUDIO sub-screen up (options_mode_ stays true under it)
  bool camera_mode_ = false;            // CAMERA sub-screen up (same nesting)
  bool video_mode_ = false;             // VIDEO sub-screen up (same nesting)
  int  active_row_ = 0;                 // index into the current row list (options or audio)
  WrappedPoint viewpoint;
  GLStarfield *starfield;
  static const int default_world_width, default_world_height;

  Mix_Music *music = NULL;

  bool quit_confirm_ = false;
  int  quit_selection_ = 0;  // 0 = Yes, 1 = No
  bool new_confirm_ = false; // confirm NEW GAME when it would overwrite a save
  int  new_selection_ = 1;   // 0 = Yes, 1 = No — No is the safe default
  bool attract_mode_ = true; // flashing PRESS ENTER/START (TAP TO START on touch) before the menu
};

#endif
