#ifndef NET_LOBBY_H
#define NET_LOBBY_H

// Online co-op lobby — see NETPLAY.md. Reached from the menu's ONLINE row
// (shown only when net_available()).
//
// Primary flow (Milestone 2): room codes through the signal worker.
//   HOST: a room is created and its 4-letter code shown on screen ->
//         tell your friend the code -> everything else is automatic.
//   JOIN: type the code -> the offer/answer relay is automatic.
//
// Fallback (Milestone 1): if the signal server is unreachable the lobby
// drops to the manual clipboard flow — offer/answer codes copied and
// pasted by hand (V pastes, C re-copies).
//
// Once the transport connects, NetSession runs HELLO/WELCOME; the host
// enters GLGame immediately and the joiner bootstraps from snapshot #1.
// Keyboard and controller throughout — code entry types on a keyboard or
// walks an on-screen character picker with a controller (Steam Deck has
// neither touch nor a soft keyboard in game mode). The menu hides ONLINE
// in touch mode.

#include <SDL.h>

#include <map>

#include <set>
#include <string>
#include <vector>

#include "net_lan.h"
#include "net_session.h"
#include "net_room_lookup.h"
#include "net_room_members.h"
#include "state.h"

class NetSession;
class NetTransport;
class NetSignal;

class NetLobby : public State {
public:
  NetLobby();
  virtual ~NetLobby();

  // True while the room-code field is consuming typed characters — the
  // platform layer suppresses global single-key hotkeys (the bare F
  // fullscreen toggle) so typing into the field can't trigger them
  // (StateManager::text_entry_active).
  bool code_entry_active() const { return screen_ == CodeEntry; }

  void draw() override;
  void keyboard(unsigned char key, int x, int y) override;
  void keyboard_up(unsigned char key, int x, int y) override;
  void controller(SDL_Event event) override;
  void tick(int delta) override;
  bool back_pressed() override;
  void touch_tap(float nx, float ny) override;

private:
  enum Screen {
    Choose,          // HOST / JOIN selection
    RoomHost,        // room created (or being created); code on screen
    CodeEntry,       // joiner types the 4-letter room code
    RoomJoining,     // code sent; waiting for the room / host's offer
    HostGathering,   // manual fallback: waiting for the local offer
    HostWaitAnswer,  // manual fallback: offer copied; V pastes the answer
    JoinWaitOffer,   // manual fallback: V pastes the host's offer
    JoinGathering,   // manual fallback: waiting for the local answer
    WaitConnect,     // signaling done on our side; transport connecting
    Connected,       // session Ready
    LobbyFailed,     // error headline; ENTER -> back to the HOST/JOIN chooser
  };

  void confirm();
  // The single lobby decision ladder off the CodeEntry screen: w/s pick
  // HOST/JOIN, Enter/space confirm, Esc leaves, V/C paste/copy. Fed by
  // keyboard_up (after touch/CodeEntry filtering) and by controller() via
  // State::nav_key_from_controller, so pad and keyboard behave identically.
  void nav_input(unsigned char key);
  void start_paste();
  void handle_paste(const std::string &blob);
  void copy_local_description();
  void reset_to_choose();
  void leave_to_menu();
  // Platform policy forbids online play (net_policy.h): shared refusal for
  // every lobby commit point (interactive HOST/JOIN and the rejoin/invite
  // ctor). Sets LobbyFailed with policy_blocked_, whose TRY AGAIN exits to
  // the menu — re-offering the HOST/JOIN chooser would just refuse again.
  // from_choose: refused at the HOST/JOIN chooser, which a sign-in can
  // return to (tick_policy_block).
  void fail_online_not_allowed(bool from_choose = false);
  // The refusal screen's words for net_online_play_refusal()'s reason.
  void set_policy_fail_text();
  // Each tick while a policy refusal is up: follow a changed reason, and go
  // back to the HOST/JOIN chooser once the player can play (a sign-in from
  // the platform's dialog) when the refusal came from the chooser.
  void tick_policy_block();
  // show_ms <= 0 = the default 4 s; known-error advisories pass longer.
  void set_status(const char *text, int show_ms = -1);
  // Summon (open=true) / dismiss the code-entry keyboard: the touch soft
  // keyboard, or the Steam Deck floating keyboard (returns true when the
  // floating keyboard actually came up). A programmatic dismiss issued
  // while the keyboard is believed up is counted, so its async
  // FloatingGamepadTextInputDismissed_t callback is absorbed by the tick
  // drain instead of being mistaken for a USER dismiss (which would clear
  // floating_kb_up_ while a re-summoned keyboard is still visible — the
  // rate-limit bounce dismissed-then-reshowed within one frame; Glenn).
  bool code_entry_keyboard(bool open);
  void pump_signal(int delta);
  void fall_back_to_manual(const char *why);
  void host_unreachable(const char *why);
  // The joiner's twin of the host's manual fallback: the signal server
  // never answered, but a joiner can't do anything by itself — fail to
  // LobbyFailed honestly instead of stranding it on the paste screen.
  void join_unreachable(const char *why);
  // A cold invite failed definitively (dead room, or the socket closed /
  // timed out before any offer): fail fast to LobbyFailed. Deletes
  // signal_, so callers inside the poll loop must return, not break.
  void cold_invite_failed(const char *headline);
  void code_entry_key(unsigned char key);
  void schedule_rejoin_retry(const char *why, int delay_ms);
  // Host: the relay socket closed after the room existed (the worker or a
  // network box dropped it — seen ~35 min into an idle waiting room on the
  // kit, 2026-10-27). Reclaim the room with room_token_ after delay_ms,
  // the same reattach the in-game host does (GLGame::net_host_signal_*).
  void schedule_host_reclaim(const char *why, int delay_ms);
  void host_reclaim_tick(int delta);
  // The reclaim was refused for good (the room is gone): say so.
  void host_room_lost(const std::string &reason);
  // A rejoin that got as far as a live session (handshake done) but then had
  // its transport flap — common in the first seconds after a network returns.
  // In rejoin mode with budget left, tear the dead session down and re-enter
  // the retry loop instead of failing terminally. Returns true if it did;
  // false means this isn't a retryable rejoin and the caller should fail.
  bool rejoin_retry_after_session_loss(const char *why);
  bool reconnect_to_waiting_room(const char *why);
  // A first join whose relay-only transport got no TURN relay: drop the
  // socket and join again once with a fresh one (net_lobby.cpp).
  bool retry_join_after_relay_failure();
  // A first room join whose transport never connected (an ICE check that
  // went nowhere): drop the socket and join again once (net_lobby.cpp).
  bool retry_join_after_connect_failure(const char *why);
  // The host reclaimed the room (host-back): re-join an unconnected
  // pairing on a fresh socket. Deletes signal_ when it acts.
  bool rejoin_after_host_back();
  void restart_join(NetSignal *fresh);  // shared by both retries above
  // Controller support (Steam Deck / gamepad-only setups): CodeEntry
  // shows a character-picker grid of the code alphabet once a controller
  // is seen — d-pad/stick moves, A or right trigger types, B deletes.
  void picker_move(int dx, int dy);
  // Shared picker-grid + LAN-row navigation in logical wasd, fed by the
  // controller translator AND the keyboard arrows (raw 128+specials —
  // nav_key's wasd outputs are code letters, so CodeEntry can't use it).
  void picker_nav(unsigned char key);
  void controller_confirm();  // A / right trigger
  void draw_picker();
  // LAN play (net_lan.h; NETPLAY.md "LAN is not a mode"): the host's
  // lobby always beacons + serves the manual INVITE blob over TCP as a
  // second door beside the relay; the joiner's CodeEntry lists beaconing
  // hosts above the code field. Whichever door's joiner completes first
  // takes the co-op slot.
  void lan_host_update(int delta);
  void lan_join_update(int delta);
  void lan_join_selected();
  // Open the host's LAN door (beacon + blob transport) — gated on
  // lan_visible AND allow_anonymous; see the definition. Called at the
  // HOST commit and when the policy toggles back to YES.
  void lan_door_start();
  void lan_teardown();
  // Round 3: every input flavour reaches the LAN rows. Controller walks
  // down off the picker grid into them; the caps keep the highlight on
  // rows that are actually drawn (2 under the picker, 3 keyboard-flow).
  bool picker_on_bottom_row() const;
  int lan_rows_shown() const;
  void lan_rejoin_restart(const char *why);

  // ---- B4b waiting room (PB-D6) ----------------------------------------
  // Active only while HOSTING with net_seat_cap() > 2 (every shipping
  // build since the B7 flip): joiners pair one transport/session per worker jid
  // and Ready sessions sit in seated_ until START GAME (Enter/pad-A on the
  // room screen) or until the room fills, which starts automatically. At
  // cap 2 every waiting-room path is cold and the classic pair-then-enter
  // flow runs byte-for-byte unchanged.
  bool waiting_room() const;
  // One joiner mid-pairing. The transport is owned here until its answer
  // arrives and a session takes it; the session is owned until seated.
  struct PendingJoiner {
    NetTransport *transport = nullptr;
    NetSession *session = nullptr;
    bool offer_sent = false;
    int seat = 0;      // reserved when the session forms (WELCOME is fixed)
    bool lan = false;  // came through the LAN door (synthetic key, no jid)
    std::string proof;  // ICE password of the joiner's answer (seat_replaced_by)
  };
  std::map<std::string, PendingJoiner> pending_;  // keyed by jid / "lan#N"
  struct SeatedPeer {
    NetSession *session;
    std::string jid;  // "" for LAN-door peers
    int seat;
    // Captured from jid_attested_ at seating time: a seated peer whose
    // SIGNAL socket later drops keeps its badge (the p2p link is what
    // seats it; PeerLeave erases the jid_attested_ entry).
    NetIdentity attested;
    // Turn-away asks (MSG_MEMBER_REFUSED) that beat this peer's worker
    // attestation, held until it lands or TURN_AWAY_HOLD_MS passes.
    std::vector<std::string> held_refusals;
    int held_refusals_ms = 0;
    // The joiner backed out of the waiting room and said so (EV_BYE).
    // Without it the host only learned of the leave when the link timed
    // out, which can be half a minute or more, and the roster kept the
    // seat the whole time.
    bool said_bye = false;
    // Waiting-room heartbeat: the host pings each seated joiner every
    // LOBBY_PING_MS and counts the time since its last answer. A joiner
    // whose app was killed sends no goodbye, and a relayed link can take
    // half a minute or more to fail, so without this the seat (and the
    // count line) stayed taken all that time. Only a joiner that has
    // answered once is held to it: an older build never answers.
    int ping_ms = 0;
    int silent_ms = 0;
    bool answered = false;
    // Answered a ping since the last seat was filled (the auto-start gate).
    bool fresh = false;
    // The ICE password of this link's answer: a later answer naming it
    // is the same player's reconnect and takes this seat over
    // (replace_old_links).
    std::string proof;
  };
  std::vector<SeatedPeer> seated_;
  // Waiting-room roster selection (host, FOURPLAYER.md O3). -1 = no row
  // picked, which is the resting state: confirm then means START GAME,
  // exactly as before this existed. 0..n-1 pick a seated peer, whose
  // confirm ARMS a kick and whose second confirm performs it — one press
  // must not end someone's game, and Enter is also the start key.
  int host_sel_ = -1;
  // The waiting room's rows in DRAWN order: one per seated peer, then START
  // GAME (only once someone is seated), then ALLOW ANONYMOUS PLAYERS. The
  // ladder walks THIS, and host_sel_ is the peer index it maps back to (-1
  // on the two trailing rows) — the drawn order and the selection cannot
  // disagree, which is how the cursor ended up walking backwards before.
  // ...then BACK TO MENU, which is the shared exit BAND rather than a line
  // in the list — but it is drawn on this screen, so the ladder has to
  // reach it (a drawn row the cursor walks past reads as broken).
  // INVITE FRIENDS (HostRowInvite) sits between START and the policy row
  // while the platform has its own invite picker for this room
  // (Invites::send_available — a console shell; cursor screens only).
  enum HostRow { HostRowPeer, HostRowStart, HostRowAnon, HostRowExit,
                 HostRowInvite };
  bool host_invite_offered() const;
  int host_invite_row() const;  // -1 when not offered
  int host_row_count() const;
  int host_start_row() const;  // -1 when nobody is seated
  int host_anon_row() const;
  int host_exit_row() const;
  HostRow host_row_kind(int row) const;
  int host_row_selected() const;      // current row in drawn order
  void host_row_select(int row);      // ...and move to one (clamped)
  // Which of the trailing rows holds the highlight when no peer does:
  // 0 = START (the resting row), 1 = the policy row, 2 = the exit band,
  // 3 = INVITE FRIENDS.
  int host_tail_sel_ = 0;
  int host_kick_armed_ = -1;
  // Which removal the highlighted row offers: false = KICK (they may come
  // back with the room code), true = BAN (their next handshake is refused).
  // Left/right picks it; moving the highlight resets to the softer one.
  bool host_ban_ = false;
  bool host_row_can_ban(int row) const;
  // A third action on a peer row where the platform has a profile to show
  // for that player and expects the game to offer it (net_policy.h
  // net_peer_profile_available; a console's own profile card). It sits to
  // the LEFT of KICK and is what such a row opens on: one confirm shows
  // the card, with nothing to arm. Read through host_row_profile_picked,
  // so a flag left over from another row can't pick an action the row
  // does not have.
  bool host_profile_ = false;
  bool host_row_can_profile(int row) const;
  bool host_row_profile_picked(int row) const {
    return host_profile_ && host_row_can_profile(row);
  }
  // The identity the profile call is given: the seating-time attestation,
  // else the one that landed after it (as host_row_can_ban reads them).
  NetIdentity host_row_profile_identity(int row) const;
  // Joiner, Connected screen: the host's identity with the worker's word
  // folded in, and whether the platform has a profile to show for it. The
  // screen then draws a VIEW PROFILE row that confirm answers.
  NetIdentity joiner_host_identity() const;
  bool joiner_profile_offered() const;
  int joiner_profile_line_ = -1;
  // That screen's cursor: 0 = VIEW PROFILE, 1 = the BACK TO MENU band.
  int joiner_sel_ = 0;
  // Which seats (bit n = seat n; bit 1 = the host, on a joiner) the last
  // tick offered a profile for: a change is logged, so a log says what the
  // screen offered without a screenshot.
  unsigned profile_offer_mask_ = 0;
  void profile_offer_log();
  // The names drawn from the platform's own lookup, logged on change.
  std::string platform_names_logged_;
  void platform_names_log();
  void host_kick_selected(bool ban);
  // Remove seated_[idx], telling them why (`event`: EV_KICKED, or
  // EV_ROOM_REFUSED when another player turned them away — `refused_by`
  // is that player's jid, and the door refuses them while it is seated).
  void remove_seated(size_t idx, bool ban, uint8_t event,
                     const std::string &refused_by = std::string());
  void host_poll_seated(int delta);
  // The one write site for the hosting policy: flip, log, persist. Every
  // input reaches it — the roster row's confirm, left/right, its mouse
  // click, and the touch band under the waiting count.
  void toggle_allow_anonymous();
  // ---- Touch manage view (FOURPLAYER.md O3, touch pass) ----
  // The desktop waiting room lists seated pilots inline with KICK/BAN;
  // touch has no room for rows between the fixed bands, so the count line
  // becomes a MANAGE band opening a full-screen roster instead. Blocks
  // and action zones come from TapBand::roster_* (shared with the
  // in-game host roster so the two grammars cannot drift): first tap on
  // an action arms it ("CONFIRM KICK"), a second on the same zone
  // performs, any other tap disarms — the touch spelling of the desktop
  // two-confirm rule.
  bool host_manage_ = false;
  // Armed removal, keyed by the pilot's SESSION (not row or seat: rows
  // reshuffle when a peer leaves mid-arm, and a freed SEAT is re-offered
  // to the next arrival — an armed seat number would let one tap remove a
  // pilot who was never armed) + which action. Null = nothing armed.
  // waiting_room_update sweeps it when the session leaves the roster.
  NetSession *manage_armed_session_ = nullptr;
  bool manage_armed_ban_ = false;
  void manage_disarm() {
    manage_armed_session_ = nullptr;
    manage_armed_ban_ = false;
  }
  // A seated peer's display name — the attested capture, the live
  // jid_attested_ entry, or (LAN door) the offline-context claim; empty
  // when nothing may render. Shared by the desktop rows and the manage
  // view.
  std::string seated_display_name(const SeatedPeer &sp) const;
  // Geometry of the centred text list the last draw() laid out, and where
  // the waiting room's rows landed in it (-1 = not on screen). RECORDED by
  // the draw, not re-derived: the list shrinks its step and size to fit
  // once the roster grows, so a second copy of that arithmetic would drift
  // exactly when the room is full. list_row_at maps a click back to a row
  // — the TapBand rule for a list whose geometry is dynamic.
  float list_origin_y_ = 0.0f;
  int list_line_h_ = 0, list_line_sz_ = 0, list_rows_ = 0;
  int host_peer_line0_ = -1, host_start_line_ = -1, host_anon_line_ = -1;
  int host_invite_line_ = -1;
  int list_row_at(float ny) const;
  // Kicked sessions waiting for their goodbye to leave before the
  // transport is destroyed (ms left). See host_kick_selected.
  std::vector<std::pair<NetSession *, int>> closing_;
  int lan_door_serial_ = 0;  // mints the synthetic "lan#N" pending keys
  int next_free_seat() const;         // lowest free 2..cap; 0 = room full
  // Tell the relay how many seats the waiting room would still offer, on
  // change and again after every Room frame (NetSignal::send_seats).
  void host_report_seats();
  int seats_reported_ = -1;
  std::string seated_jids_reported_;
  // Whether the room is advertised to the platform invite system right
  // now (Invites::set_joinable). The waiting room withdraws it while no
  // seat is free and puts it back when one opens (host_sync_joinable).
  bool joinable_advertised_ = false;
  void host_sync_joinable();
  void waiting_room_update(int delta);  // pump handshakes + seated liveness
  void waiting_room_start();          // hand every seated session to GLGame
  void drop_pending(const std::string &key, const char *why);
  // Install admit_verdict on a joiner's session, looking its attestation up
  // by jid on every call (it can land mid-hold). Empty jid = the LAN door.
  void install_admit_check(NetSession *s, const std::string &jid);
  void teardown_waiting_room();       // delete everything not handed off
public:
  // M3-1 auto-rejoin: skip Choose and join the known room immediately.
  explicit NetLobby(const std::string &rejoin_code,
                    const std::string &rejoin_token = "");
  // LAN rejoin (round 4): the session came through the LAN door, so the
  // way back is rediscovery, not a room code — browse for the remembered
  // host NAME and auto-run the blob exchange when its beacon reappears
  // (the host's GLGame re-beacons on loss; a restarted host app beacons
  // the same name from its lobby). The tag disambiguates from the
  // room-code ctor above.
  struct LanRejoinTag {};
  NetLobby(const std::string &lan_host_name, LanRejoinTag);
  // A cold invite / deep-link accept (Menu, from a tapped join link) is a
  // FRESH join, not a mid-game reconnect: the room is either up now or
  // gone, so a failure fails FAST to the retry screen instead of waiting
  // out the rejoin budget for a host that was never "coming back". Shares
  // the room-code ctor's connect setup but flips cold_invite_ so the
  // retry/wait behaviours fall through to a fast fail. (Glenn, Android
  // deep link: a dead room sat 60 s on "WAITING FOR THE HOST TO COME
  // BACK"; deep links also hit a native message-before-close race that
  // loses the worker's explicit no-such-room, leaving only the socket
  // Closed — which must fail here too, not retry.)
  struct InviteAcceptTag {};
  NetLobby(const std::string &invite_code, InviteAcceptTag);
private:
  // The shared connect setup behind the two ctors above: `relay_rejoin`
  // is what the join tells the worker (NetSignal::connect_join) — true
  // for the mid-game reconnect, false for a cold invite, which is a
  // fresh join and must be refused when the host says the room is full.
  NetLobby(const std::string &code, bool relay_rejoin,
           const std::string &rejoin_token = "");
public:
  // A room known to be dead (host said BYE, or the relay reported it
  // closed/gone): the clipboard auto-join refuses it for the rest of this
  // run — typing it manually still works. A room this player then gets
  // into (a host answered the join) comes off the list again.
  static void mark_room_dead(const std::string &code);
  // The room this player was last dropped from, and the relay's newest
  // rejoin token for their seat in it: a join of that code by hand knocks
  // as a rejoin (net_lobby.cpp, s_dropped_code). Kept by the reconnect
  // paths. Forgotten only at an end nobody comes back from: the host's
  // goodbye, a kick, a platform refusal, the relay saying the room is
  // gone, the player leaving on purpose. mark_room_dead does not forget
  // it: a try that only failed (no answer in time, a full count) keeps
  // the seat. An empty or other code forgets nothing.
  static void keep_dropped_seat(const std::string &code,
                                const std::string &token);
  static void forget_dropped_seat(const std::string &code);
  // For a goodbye to a game that has no room code of its own (joined
  // through the LAN door or by hand-carried codes): it can be the very
  // game the seat was kept in, reached by another door, so the goodbye
  // gives up whatever seat is kept.
  static void forget_any_dropped_seat();

  // Kick bans, for the host process's lifetime (FOURPLAYER.md O3). Keyed on
  // the pilot's IDENTITY — name + platform — because a jid is minted per
  // socket and a room code is what they already have; identity is the only
  // thing that survives a reconnect. Static (not per-lobby, not per-game)
  // so a ban set in the waiting room still holds once the game starts and
  // the peer tries the mid-game rejoin door, and vice versa.
  //
  // A NAMELESS peer cannot be banned: there is nothing to key on, and
  // matching on platform alone would lock out every desktop player. The
  // kick still works — they just aren't kept out.
  static void ban_identity(const NetIdentity &id);
  static bool identity_banned(const NetIdentity &id);
  static void clear_bans();  // hosting a NEW room starts with a clean slate
  // Turned away by another player (MSG_MEMBER_REFUSED): someone already in
  // the room can't play with this identity, so the doors refuse it while
  // that player (`by_jid`) is still seated. Keyed like a ban, cleared with
  // them. Never shown on the host: who blocks whom stays private.
  static void refuse_identity(const NetIdentity &id, const std::string &by_jid);

  // The host's admission verdict for a peer answering either door — the ban
  // list and the anonymous-players preference, in ONE place for the waiting
  // room and the mid-game rejoin door, which used to carry a copy each (the
  // lobby's with a grace timer for the async attestation, the door's with
  // none). Installed as the NetSession admit check, so it runs inside the
  // handshake and its refusal reaches the peer as a reason.
  //
  //   claimed        — the peer's own HELLO claim. What a ban keys on; a
  //                    ban is only ever OFFERED against an attested pilot
  //                    (host_row_can_ban), so the claim it stores is one
  //                    the worker had already vouched for.
  //   attested       — what the worker said about the socket that answered,
  //                    looked up fresh on every call: the verdict is async
  //                    and often lands DURING the hold this returns.
  //   worker_session — false for a door with no worker behind it (LAN,
  //                    manual invite), where attestation is structurally
  //                    impossible and the anonymous policy cannot apply.
  //   seated_jids    — the joiners seated now, for refuse_identity's
  //                    "while that player is still here".
  static NetSession::Admit admit_verdict(
      const NetIdentity &claimed, const NetIdentity &attested,
      bool worker_session,
      const std::vector<std::string> &seated_jids = std::vector<std::string>());
  // admit_verdict's decision; admit_verdict tells the platform when it is
  // an admission (net_peer_admitted). Public for the game's rejoin door,
  // which re-asks it while holding a newcomer it has already admitted
  // (an attestation can land after the handshake: GLGame::net_host_door_hold).
  static NetSession::Admit admit_decision(
      const NetIdentity &claimed, const NetIdentity &attested,
      bool worker_session, const std::vector<std::string> &seated_jids);
private:
  static bool identity_refused(const NetIdentity &id,
                               const std::vector<std::string> &seated_jids);

  Screen screen_;
  // A platform invite arrived while this lobby was in a room: the status
  // line said so once (tick).
  bool invite_noted_ = false;
  int selection_;  // Choose: 0 = HOST, 1 = JOIN, 2 = BACK TO MENU band
  // CodeEntry's controller picker layout (grid + compact rows under it)
  // vs the keyboard layout — one flag for the draw and the mouse
  // hit-test, so the two can't disagree about which rows are on screen.
  bool code_entry_grid() const;
  // Nav keys pressed (key-DOWN) while THIS lobby was on screen: a confirm
  // release in keyboard_up acts only if its press is in here — the
  // board_prompt_pressed_ / net_card_pressed_ pattern. The auto-rejoin
  // hand-off arrives mid-fight, so a fire key (space IS a confirm) held
  // through the disconnect releases into this lobby; per-instance, so a
  // key pressed before the lobby existed is stale by construction.
  std::set<unsigned char> nav_pressed_;
  // Lifetime of this lobby (ticked in tick): a rejoin lobby ignores taps
  // on the exit band for its first moments — on touch the fire zone
  // overlaps that strip, and a fire-mash tail arriving with the hand-off
  // must not abandon the rejoin (see touch_tap).
  int age_ms_ = 0;
  static const int kRejoinTapGraceMs = 700;
  bool hosting_;

  NetTransport *transport_;  // owned until handed to session_
  NetSession *session_;      // owned
  NetSignal *signal_;        // owned; null in manual fallback
  std::string room_code_;    // host: assigned code
  std::string room_token_;   // host: reclaim proof (M3-1)
  std::string rejoin_token_; // joiner: seat-bound rejoin proof (W-02)
  std::vector<std::string> ice_servers_;  // TURN triples from the relay
  std::string code_entry_;   // joiner: code being typed
  bool offer_sent_;          // host: offer pushed to the room
  bool answer_sent_;         // joiner: answer pushed to the room
  bool relay_retry_used_ = false;  // this join already retried for a relay
  bool connect_retry_used_ = false;  // ...or for an ICE check that failed
  int signal_wait_ms_;       // time waiting on the signal server
  // Host reclaim (schedule_host_reclaim): >0 counts down to the next
  // reclaim attempt; host_reclaiming_ is true from the drop until the
  // reclaimed Room frame lands, so errors in between read as reclaim
  // errors and a hand-off to the game carries the pending reattach.
  int host_reclaim_ms_ = 0;
  bool host_reclaiming_ = false;
  // e2e hooks (lobby_reclaim.sh A3): 0 = not read yet, -1 = off/spent.
  int test_drop_after_offer_ms_ = 0;
  int test_answer_delay_ms_ = 0;

  bool paste_pending_;
  std::string paste_buffer_;
  bool code_clip_pending_;   // CodeEntry: auto-join poll of the clipboard
  // The pending read is an explicit paste (controller X): user intent,
  // so the own-room auto-join guards don't apply, and an empty/invalid
  // clipboard gets told off instead of silently ignored.
  bool code_clip_explicit_ = false;
  // The in-flight join came from the clipboard AUTO-join, not the
  // player: its relay failure stays silent (dead-marking still stops
  // retries). A typed bad code followed ~800 ms later by the repoll
  // probing a stale clipboard code showed TWO "NO ROOM WITH THAT CODE"
  // errors — reading as the lobby retrying (Glenn, Deck, task #165).
  bool last_join_was_auto_ = false;
  int code_clip_retry_ms_;   // Android 10 focus-gated reads: brief retry
  int code_clip_repoll_ms_ = 0;  // desktop: idle re-poll for late codes/invites
  // M3-1 auto-rejoin retries: a mobile client's own network is often still
  // down when the rejoin fires; retry the relay instead of falling back
  // to the manual screen, within a budget matching the room grace window.
  bool rejoin_mode_;
  int rejoin_retry_ms_;      // >0: next attempt countdown
  int rejoin_budget_ms_;     // total time before giving up
  // Set only by the InviteAcceptTag ctor: a cold deep-link/invite accept
  // rides rejoin_mode_'s connect flow but fails FAST — no 60 s budget, no
  // retry-on-close — since the room is either up now or gone.
  bool cold_invite_;
  // A seated waiting-room joiner lost the host and is joining again
  // (reconnect_to_waiting_room): later losses take the same way back.
  bool seat_reconnect_;
  int host_silent_ms_;      // Connected screen: since the host was last heard
  int seat_offer_wait_ms_;  // joined again, no offer yet (SEAT_OFFER_WAIT_MS)
  bool seat_offer_seen_;    // the host's offer arrived for this knock
  // Joiner: the ICE passwords of the answers this lobby has sent to the
  // room, newest last. A waiting-room reconnect names them in its next
  // answer so the host drops whatever those links still hold before it
  // seats the new one (reconnect_to_waiting_room).
  std::vector<std::string> old_proofs_;
  // Host: drop every pending or seated link, other than `keep`, whose
  // answer carried one of these ICE passwords.
  void replace_old_links(const std::string &proofs, const std::string &keep);
  // Host: SDL ticks when the last seat was filled (the auto-start gate
  // counts only pongs to pings stamped after it).
  uint32_t last_seating_ticks_;
  int connect_wait_ms_;  // time in WaitConnect, for the no-relay timeout
  Net::SnapshotAssembler assembler_;  // joiner: reassembles snapshot #1

  std::string status_;  // transient hint / error line
  int status_ms_;
  // LobbyFailed headline; "SERVER SHUT DOWN" when the host deliberately
  // closed the room (worker err "host-closed").
  std::string fail_headline_ = "SOMETHING WENT WRONG";
  // This LobbyFailed came from the online-play policy gate: the fail
  // screen's confirm leaves to the menu instead of the HOST/JOIN chooser.
  bool policy_blocked_ = false;
  // ...and it came from the HOST/JOIN chooser (not the rejoin/invite ctor,
  // whose room code a chooser would drop), so it can return there.
  bool policy_from_choose_ = false;
  NetOnlineRefusal policy_reason_ = NET_ONLINE_REFUSED_ACCOUNT;
  // Joiner: the newest complete, sane snapshot, held while the platform's
  // per-peer verdict on the host (net_peer_verdict) is still WAIT. Kept
  // rather than dropped because a PAUSED host sends exactly one keyframe to
  // a rejoiner (GLGame::net_host_rejoin_session_update) and nothing after
  // it until someone resumes, so the verdict is polled every tick against
  // the held copy, never only when a snapshot arrives.
  std::vector<uint8_t> held_snapshot_;
  // How long the held snapshot has waited on that verdict; past
  // PEER_VERDICT_WAIT_MS a verdict that never came counts as a refusal.
  int peer_verdict_wait_ms_ = 0;
  // Joiner: the host's MSG_ROOM_MEMBERS has arrived for this session, and
  // we have told it we allow everyone (MSG_ROOM_ALLOWED) — the rejoin
  // door may be holding us for that (GLGame::net_host_door_hold).
  bool members_heard_ = false;
  bool room_allowed_sent_ = false;
  // Joiner: time on the RoomJoining screen. A room can be joined while
  // hostless (reclaim grace) — if no host ever offers, fail instead of
  // showing "JOINING THE ROOM" forever.
  int join_wait_ms_ = 0;
  // The clipboard auto-join is probing a code that matches the persisted
  // last-hosted pref: maybe a live sibling instance on this machine,
  // maybe our own kill-orphaned room — the no-offer timeout is short.
  bool own_room_probe_ = false;

  // Peer attestation from the signaling worker (NETPLAY.md V0). The worker
  // verifies each side's platform credential (Steam Web-API ticket, etc.)
  // and broadcasts an `identity` message; we fold the peer's attested fields
  // in here and hand it to the GLGame at construction. Empty until the
  // `identity` message arrives (or forever, on a legacy/unverified peer).
  NetIdentity attested_peer_;
  // Multi-join worker scoping (B3): the room admits several joiners, so a
  // hosting lobby keys attestations by the announcing jid (the frame's
  // `from` stamp) and only the jid whose ANSWER we adopt becomes
  // attested_peer_ — a third joiner's badge must never overwrite the
  // paired peer's. Legacy frames (no `from` — the pre-multi-join worker,
  // which only ever relays the paired joiner) fold directly as before.
  std::map<std::string, NetIdentity> jid_attested_;
  std::string paired_jid_;  // the jid whose answer created session_
  // Joiner, 3-4 player rooms: who the OTHER joiners are and which of them
  // the host seated with us (net_room_members.h), so the platform's
  // per-peer verdict covers everyone this player will play with, not only
  // the host. Handed to the game at the bootstrap, which keeps checking.
  NetRoomMembers members_;
  // Finds out who a seated member is when no frame has described them
  // (one whose relay socket closed before we were verified); an Xbox
  // player in a worker room only (room_lookups()).
  NetRoomLookup lookup_;
  bool room_lookups() const;
  // Host: tell each seated joiner which other joiners sit with it, when the
  // seats change (members_sent_ is the last list sent, for the change test).
  void host_send_room_members();
  std::string members_sent_;
  // A signaling worker was actually used (room-code flow) — the session is
  // ONLINE-strict for identity display. The manual clipboard fallback clears
  // this (worker-less = OFFLINE, the peer's claimed name renders). Set true
  // on the first Room/Joined event, false in fall_back_to_manual.
  bool used_worker_ = false;
  // The lobby handed its session to a GLGame (request_state_change). The
  // dtor then leaves the warmed verification credential alone — the game
  // needs it for host-reclaim re-attests, and releasing here would cancel
  // a ticket the worker may still be validating. Only a lobby that ends the
  // netplay chain (backed out to the menu) mops the credential up.
  bool handed_off_to_game_ = false;
  // A seated joiner leaving the waiting room: its EV_BYE is queued, and
  // deleting the session at once can take it off the wire with it (the
  // kick's goodbye drain, from the other side). The lobby holds its
  // teardown for this long, then goes to the menu.
  static const int LEAVE_DRAIN_MS = 600;
  // Waiting-room heartbeat (SeatedPeer::ping_ms). The timeout matches the
  // game's own RX watchdog, so a joiner who switches apps for a moment
  // keeps the seat. Each tick counts at most LOBBY_SILENCE_STEP_MS, so a
  // host that was itself suspended doesn't wake up and drop everyone.
  static const int LOBBY_PING_MS = 1000;
  static const int LOBBY_SILENT_MS = 10000;
  static const int LOBBY_SILENCE_STEP_MS = 250;
  int leaving_ms_ = 0;
  void finish_leave_to_menu();
  // Announce our identity to the worker; re-sent on every Room/Joined event
  // (each fresh socket, including a host reclaim), which the worker re-attests.
  // `late` = tick's re-announce, which never re-arms itself.
  void send_local_identity(bool late = false);
  // Set when an announce went out with no credential although this build
  // has a verification backend (the async mint hadn't landed yet); tick
  // re-announces once the credential arrives, so a slow mint costs a beat
  // instead of the whole session's attestation.
  bool identity_reannounce_ = false;
  // Test hook NEWTONIA_NET_TEST_IDENT_DELAY_MS: the first announce goes out
  // that long after its socket came up, so a host sees the join before it
  // can know who joined. 0 = not armed, -1 = already sent.
  int ident_test_delay_ms_ = 0;
  // Consume a worker `identity` broadcast describing the peer.
  void apply_peer_attestation(uint8_t platform, const std::string &name,
                              bool verified, const std::string &key,
                              const std::string &account);

  // Controller state (stick/trigger edges live in State's shared nav
  // translator; only the picker's own bits remain here).
  bool controller_seen_ = false;  // draws the picker + button hints
  // The Deck's floating keyboard is showing: hide the picker under it.
  // Cleared by the Steamworks dismissed callback (instant), or by a
  // controller event reaching us (fallback — the keyboard consumes
  // controller input while up, so an event proves it was dismissed).
  bool floating_kb_up_ = false;
  // This hardware has actually shown the floating keyboard (Deck):
  // enables the Y - KEYBOARD re-summon and its hint. Steam has no
  // keyboard-SHOWN callback, so a Steam+X summon is invisible to the
  // game — Y routes the re-summon through a path it can see.
  bool floating_kb_available_ = false;
  // Programmatic floating-keyboard dismisses awaiting their async
  // Dismissed callback: the tick drain decrements this instead of
  // clearing floating_kb_up_, so only a genuine user dismiss brings the
  // picker/hints back (see code_entry_keyboard).
  int floating_kb_dismiss_pending_ = 0;
  int picker_index_ = 0;

  // LAN state. lan_transport_ is the host's LAN-door peer connection
  // (no STUN, non-trickle) — the relay keeps its own transport_ so an
  // SDP is never answered twice across the two doors.
  NetLan::Announce lan_announce_;
  NetLan::Browse lan_browse_;
  NetTransport *lan_transport_ = nullptr;
  bool lan_offer_set_ = false;   // offer blob handed to the announcer
  int lan_sel_ = -1;             // CodeEntry host row (-1 = code field)
  bool lan_joining_ = false;     // joiner committed to a LAN host
  std::string lan_host_name_;    // the host we committed to (for draw)
  std::string lan_beacon_name_;  // host: the name our beacon advertises
  // Rejoin wait screen showing selectable host rows (nothing committed).
  bool lan_rejoin_browsing() const;
  int lan_browse_ms_ = 0;        // time browsing (blob-pickup hold grace)
  bool lan_blob_held_ = false;   // logged the hold once (repoll re-fires it)
  bool lan_rejoin_ = false;      // round 4: rediscover-and-rejoin mode
  std::string lan_rejoin_name_;  // the host name to auto-select

  int currentTime;
  WrappedPoint viewpoint;
  GLStarfield *starfield;
};

#endif /* NET_LOBBY_H */
