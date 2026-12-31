#include "net_lobby.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "gl_compat.h"
#include "glgame.h"
#include "invites.h"
#include "presence.h"
#include "glstarfield.h"
#include "mat4.h"
#include "pad.h"
#include "menu.h"
#include "menu_select.h"
#include "net_identity.h"
#include "net_policy.h"
#include "net_session.h"
#include "net_signal.h"
#include "net_transport.h"
#include "preferences.h"
#include "steam_build.h"
#include "typer.h"
#include "view/overlay.h"
#include "view/tap_band.h"

#if defined(__ANDROID__)
// Soft-keyboard coverage backend (android_main.cpp). Declared at file scope,
// OUTSIDE the anonymous namespace below: an anonymous-namespace declaration
// gets internal linkage (even with `extern`), so it can never match a
// definition in another TU — the NDK link fails with an undefined
// (anonymous namespace)::android_keyboard_cover_fraction(). Plain C++
// linkage on both sides (a C-vs-C++ linkage mismatch across TUs is the
// other known NDK-link bite). The iOS twin lives inside the namespace
// unharmed: extern "C" names ignore namespaces for linkage.
float android_keyboard_cover_fraction();
#endif

namespace {

const int WORLD_W = 5000, WORLD_H = 5000;  // starfield extent (as in Menu)
const int STATUS_SHOW_MS = 4000;

// STUN-only in Milestone 1: if a paste-complete pair can't connect in this
// window they are almost certainly behind symmetric NATs (no relay yet).
const int CONNECT_TIMEOUT_MS = 25000;
// An AUTO-rejoin attempt whose transport has not connected in this long is
// abandoned and retried. Both ends are machines here (no human ferrying a
// reply code), so a healthy rejoin connects in a few seconds even over a
// relay — measured 0.5-3.5 s (hostsuspend.sh over TURN), about 1.4-3 s on
// the dev kit. A dead one otherwise sits out libjuice's whole ICE check
// timeout (39.5 s) before anyone notices: a relay-only host has exactly
// one candidate path, so a single lost candidate kills the attempt, and a
// rejoin after a 30 s console suspend took 82 s that way (NETPLAY_XBOX.md
// item 12, kit68). The retry's fresh join reaches the host as a PeerJoin
// onto its stale session, which re-offers at once (net_host_rejoin_poll).
// Only the transport is timed: the handshake's AdmitWait runs after it
// connects, so a strict room's attestation wait is never cut short.
const int REJOIN_CONNECT_TIMEOUT_MS = 15000;
// A waiting-room reconnect whose join the relay took and the host never
// answered with an offer knocks again after this long (past the host's
// LOBBY_SILENT_MS, which frees the seat it may still be holding for us).
const int SEAT_OFFER_WAIT_MS = 12000;

// Joiner: how long the platform's per-peer verdict on the host
// (net_peer_verdict) may hold us on the Connected screen. The host holds
// its WELCOME for us up to 4 s for the same reason (net_session.cpp
// ADMIT_WAIT_MS); our hold starts after that, so a little longer.
const int PEER_VERDICT_WAIT_MS = 6000;

// No word from the signal server in this window (room creation / join
// acknowledgement) — treat it as unreachable and use the manual flow.
const int SIGNAL_TIMEOUT_MS = 12000;

// The last room code THIS instance hosted (in-memory only). The host
// auto-copies its code to the clipboard, so after quitting a game the
// JOIN screen would otherwise auto-join the player's own dead room.
static std::string s_last_hosted_code;
// Rooms confirmed dead this run (host BYE / relay says gone). A list, not
// one slot: a typed bad code dead-marks too, and with a single slot it
// EVICTED the stale clipboard code marked moments earlier — freeing the
// repoll to probe it a second time (the engine of task #165's double
// attempt).
static std::vector<std::string> s_dead_codes;
static bool room_is_dead(const std::string &code) {
  for (size_t i = 0; i < s_dead_codes.size(); i++)
    if (s_dead_codes[i] == code) return true;
  return false;
}
static void room_not_dead(const std::string &code) {
  for (size_t i = 0; i < s_dead_codes.size(); i++)
    if (s_dead_codes[i] == code) {
      s_dead_codes.erase(s_dead_codes.begin() + i);
      return;
    }
}
// The room this player was last DROPPED from: the link to its host was
// lost in a game or a waiting room, and nobody said goodbye. The host
// still holds that seat for them, so a join of the same code is a rejoin
// whichever screen it comes from. The automatic reconnect always knocked
// as one; a code typed after it gave up knocked as a newcomer, and while
// the host itself was unreachable the relay answered from the host's last
// seat count, in which this very seat was taken: THAT ROOM IS FULL (field,
// 2026-12-25). The token is the newest one the relay gave this seat (none
// from a relay that predates them); the relay decides what it is worth,
// so a seat the host has since given away is refused as before.
// Forgetting it is its own decision, apart from the clipboard's dead list
// (mark_room_dead): only an end nobody can come back from does it, which
// is the host's goodbye, a kick, a platform refusal, the relay saying the
// room is gone, and this player leaving on purpose. A try that merely
// failed (the host did not answer in time, too many tries, a full count)
// keeps the seat for the next one.
static std::string s_dropped_code;
static std::string s_dropped_token;

// TURN test hook, process-wide: a "0" typed before the room code (0 is
// not in the code alphabet) toggles relay-only joins — the one-phone
// test (TESTING.md), where same-device peers otherwise always pick the
// direct ICE path. Process-wide, not per-lobby, so the mid-game
// AUTO-rejoin after a TURN-credential kick re-relays too (a direct
// reconnect would silently end the test).
static bool s_join_force_relay = false;

// e2e hook (test/e2e/relay_retry.sh): the FIRST attempt of each typed join
// runs relay-only, which on the local test relay (no TURN credentials)
// can never get a relay - the stand-in for a TURN allocation that goes
// unanswered (=1: found out by the 10 s wait, after the answer went out).
// =2 also drops every ICE server, so gathering ends at once with no relay,
// and holds that attempt's answer back: the failure is found before a
// session exists (the pre-session path). The automatic retry then joins
// normally.
static int test_relay_fail_once() {
  static int mode = -1;
  if (mode < 0) {
    const char *v = SDL_getenv("NEWTONIA_NET_TEST_RELAY_FAIL_ONCE");
    mode = v ? std::atoi(v) : 0;
  }
  return mode;
}

// Lobby tap bands — one definition each for the drawn label AND the
// touch hit-test (view/tap_band.h). The bottom EXIT TO MENU strip is
// the shared TapBand::return_to_menu, hung lower in portrait by the same
// spread as the rows above it (0 in landscape): on its landscape anchor its
// zone took a tall phone's whole bottom 40%, and the menu's sub-screens
// already re-anchor theirs exactly this way (menu_band_lift).
static TapBand lobby_exit_band() {
  TapBand band = TapBand::return_to_menu();
  if (!is_touch_mode()) return band;
  return band.lifted(-Typer::original_window_height *
                     (TapBand::touch_spread() - 1.0f));
}
// CodeEntry: the soft keyboard buries the bottom exit strip, so the way
// out lives top-right beside the hoisted header.
const TapBand kBackBand(0.85f, 480, 22, 6.0f, /*to_top=*/true, false, 0.72f);
// RoomHost on touch: three rows spread evenly under the room code, each
// tap zone meeting the next (contains() is asked top row first). Alone:
// TAP TO SHARE / the waiting count (text) / the ALLOW ANONYMOUS PLAYERS
// toggle, the desktop roster's policy row. With pilots seated: TAP TO START
// (the desktop START GAME row) / TAP TO SHARE / the count line as the
// MANAGE band opening the touch roster, where the policy row moves too.
// They used to be five small bands crammed between the code and the exit
// strip. Landscape zones run 175..-305, over the status line's spot at
// -320; portrait multiplies by TapBand::touch_spread like the roster.
static TapBand room_row(int row, int size) {
  float k = TapBand::touch_spread();
  float centre = (175.0f - 160.0f * (row + 0.5f)) * k;
  return TapBand(0.5f, centre + size, size, 80.0f * k - size);
}
static TapBand room_start_band() { return room_row(0, 34); }
static TapBand room_share_band(bool seated) { return room_row(seated ? 1 : 0, 30); }
static TapBand room_manage_band() { return room_row(2, 22); }
static TapBand room_anon_band() { return room_row(2, 20); }
// CodeEntry LAN host bands (touch): above the soft keyboard (max 3).
// Filled BOTTOM-UP — one host uses only the lowest band, sitting in
// the free space just above the keyboard, well clear of the code
// (Glenn's S25 screenshot); a full list grows upward toward the
// compressed slots. These are the BASE positions (lowest band bottoms
// out ~y 49); the real keyboard is measured at runtime and the stack
// lifts clear of it — see lan_band_lift below. Field results that
// killed the fixed layout: the S25's keyboard reaches ~y 48 (the
// "half the screen" assumption undershot it, and even the measured
// position overlapped slightly), and an iPhone landscape keyboard
// covers ~60% of the screen (~y 120), drowning the lowest band
// entirely.
const int kLanBandCount = 3;
const TapBand kLanBand[kLanBandCount] = {TapBand(0.5f, 225, 18, 12.0f),
                                         TapBand(0.5f, 155, 18, 12.0f),
                                         TapBand(0.5f, 85, 18, 12.0f)};
const float kLanBandSpacing = 70.0f;  // anchor-to-anchor in kLanBand

// Measured soft-keyboard coverage (fraction of the window height, 0 =
// hidden/unknown): UIKit keyboard-frame notifications on iOS
// (ios_keyboard.mm), the activity's visible-display-frame listener on
// Android (NewtoniaActivity → android_main.cpp). Fraction 0 reproduces
// the base layout exactly, so platforms without a backend are
// untouched.
#if defined(__IOS__)
extern "C" float ios_keyboard_cover_fraction(void);
static float soft_keyboard_fraction() { return ios_keyboard_cover_fraction(); }
#elif defined(__ANDROID__)
// Backend declared at file scope above this namespace (linkage — see there).
static float soft_keyboard_fraction() {
  return android_keyboard_cover_fraction();
}
#else
static float soft_keyboard_fraction() { return 0.0f; }
#endif

// How far the band stack must rise (Typer units) so the lowest band
// clears the measured keyboard. 0 with no (or a low-enough) keyboard.
// Fractions under 0.15 are ignored — a visible nav/gesture bar shrinks
// the Android visible frame a few percent without any keyboard up.
static float lan_band_lift() {
  float f = soft_keyboard_fraction();
  if (f < 0.15f) return 0.0f;
  const TapBand &low = kLanBand[kLanBandCount - 1];
  float band_bottom = (low.y - low.size) - (low.size + low.pad);
  float kb_top = (2.0f * f - 1.0f) * Typer::scaled_window_height;
  float lift = kb_top + 12.0f - band_bottom;
  return lift > 0.0f ? lift : 0.0f;
}

// How many bands fit between the lifted stack's bottom and the code
// slots. The draw side compresses the heading/slots upward whenever a
// lift is active (slots y 345 size 28 → glyphs reach y 289), so the
// ceiling here matches that squeezed layout.
static int lan_bands_fit(float lift) {
  if (lift <= 0.0f) return kLanBandCount;
  const TapBand &low = kLanBand[kLanBandCount - 1];
  float band_top0 = (low.y - low.size) + (low.size + low.pad) + lift;
  int fit = 1 + (int)((285.0f - band_top0) / kLanBandSpacing);
  if (fit < 1) fit = 1;
  if (fit > kLanBandCount) fit = kLanBandCount;
  return fit;
}

// The band at kLanBand[idx] raised by the active lift — ONE geometry
// feeding both draw and hit-test, preserving the TapBand invariant.
// Desktop LAN-row geometry: the same anchors the draws use, as TapBands,
// so the drawn rows and the MOUSE hit-test share one definition (the
// TapBand rule; the touch layout's bands are kLanBand above). Hit-testing
// the touch bands on desktop put the click zone up beside the code slots
// — clicking the code field joined a LAN host while clicking the drawn
// host name did nothing (Glenn, Windows mouse, 2026-08-08). Sized to the
// SELECTED row's glyphs so the zone doesn't move with the highlight;
// pads keep adjacent zones apart (keyboard rows sit 46 apart with
// 36-unit glyph boxes, grid rows 32 apart with 28).
static TapBand lan_desktop_row_band(int i, bool grid) {
  return grid ? TapBand(0.5f, -288.0f - (float)i * 32.0f, 14, 2.0f)
              : TapBand(0.5f, -160.0f - (float)i * 46.0f, 18, 4.0f);
}

static TapBand lan_band_at(int idx, float lift) {
  const TapBand &b = kLanBand[idx];
  return TapBand(b.nx, b.y + lift, b.size, b.pad);
}

// CodeEntry controller picker: the code alphabet as a grid under the
// code slots (desktop layout — touch uses the soft keyboard instead).
// Non-Deck pads only — where the floating keyboard has actually shown,
// the keyboard replaces the grid entirely (Glenn). Two rows sit between
// the button-hint line at -48 (glyphs reach ~-84) and the LAN rows
// below (selected cells grow to size 22 → 44 tall, so the second row
// bottoms out around -248).
const int PICKER_COLS = 15;
const float PICKER_TOP_Y = -152.0f;
const float PICKER_ROW_H = 52.0f;
const float PICKER_CELL_W = 45.0f;

// Pull a room code out of clipboard text. The host auto-copies the universal
// join link (https://…/join?code=XXXXX) so a friend can paste a clickable
// link, but the same clipboard feeds this JOIN-screen auto-join — so accept
// either a link (take the valid code chars right after "code=") or a bare
// code (strip whitespace, uppercase, the legacy behaviour). Returns the
// uppercased code; the caller still validates length + alphabet.
static std::string room_code_from_clip(const std::string &text) {
  size_t p = text.find("code=");
  if (p != std::string::npos) {
    std::string code;
    for (size_t i = p + 5; i < text.size() && code.size() < (size_t)NET_ROOM_CODE_LEN; i++) {
      char c = text[i];
      if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
      if (!net_room_code_char_ok(c)) break;  // stop at '&', '#', whitespace, end
      code += c;
    }
    return code;
  }
  std::string code;
  for (size_t i = 0; i < text.size(); i++) {
    char c = text[i];
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    code += c;
  }
  return code;
}

}  // namespace

void NetLobby::mark_room_dead(const std::string &code) {
  if (!code.empty() && !room_is_dead(code)) s_dead_codes.push_back(code);
}

void NetLobby::keep_dropped_seat(const std::string &code,
                                 const std::string &token) {
  if (code.empty()) return;
  s_dropped_code = code;
  s_dropped_token = token;
}

void NetLobby::forget_dropped_seat(const std::string &code) {
  if (code.empty() || code != s_dropped_code) return;
  s_dropped_code.clear();
  s_dropped_token.clear();
}

void NetLobby::forget_any_dropped_seat() {
  s_dropped_code.clear();
  s_dropped_token.clear();
}

// Kick bans (see the header). One process-wide list so the lobby and the
// game agree — a peer kicked in the waiting room must not walk back in
// through the mid-game rejoin door.
//
// Two keys per entry, matched independently. The TOKEN is the worker's
// room-scoped digest of the attested ACCOUNT (NetIdentity::ban_token) —
// the key a display-name change can't shake, and the only one an iOS
// pilot (account attested, alias never) has. The case-folded NAME +
// platform is the legacy key, kept beside it: it still covers a peer the
// worker never tokened (an old worker, a LAN claim) and the banned
// player rejoining from an old build. Case-folded because a name arrives
// from the peer's own claim and "Glenn" must not slip past a ban on
// "glenn"; platform included so two players sharing a display name on
// different platforms aren't one ban.
struct BanEntry {
  std::string name;  // case-folded; "" = token-only (a nameless account)
  uint8_t platform;
  std::string token;  // "" = name-only (no attested account to key on)
};
static std::vector<BanEntry> s_bans;
// refuse_identity's records: the key, and who refused (a seated joiner's jid).
static std::vector<std::pair<BanEntry, std::string> > s_refusals;

static bool ban_key_matches(const BanEntry &e, const std::string &folded,
                            const NetIdentity &id) {
  if (!e.token.empty() && e.token == id.ban_token) return true;
  return !e.name.empty() && e.name == folded && e.platform == id.platform;
}

static std::string fold_name(const std::string &name) {
  std::string n;
  for (size_t i = 0; i < name.size(); i++) {
    char c = name[i];
    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    n += c;
  }
  return n;
}

void NetLobby::ban_identity(const NetIdentity &id) {
  BanEntry e;
  e.name = fold_name(id.name);
  e.platform = id.platform;
  e.token = id.ban_token;
  if (e.name.empty() && e.token.empty()) {
    NET_LOG("[ban] keyless peer - kicked but not banned\n");
    return;
  }
  for (size_t i = 0; i < s_bans.size(); i++)
    if (s_bans[i].name == e.name && s_bans[i].platform == e.platform &&
        s_bans[i].token == e.token)
      return;
  s_bans.push_back(e);
  NET_LOG("[ban] '%s' (platform %d, token %s) barred from this room\n",
          e.name.c_str(), (int)e.platform, e.token.empty() ? "no" : "yes");
}

void NetLobby::refuse_identity(const NetIdentity &id,
                               const std::string &by_jid) {
  BanEntry e;
  e.name = fold_name(id.name);
  e.platform = id.platform;
  e.token = id.ban_token;
  if ((e.name.empty() && e.token.empty()) || by_jid.empty()) return;
  for (size_t i = 0; i < s_refusals.size(); i++)
    if (s_refusals[i].second == by_jid && s_refusals[i].first.name == e.name &&
        s_refusals[i].first.platform == e.platform &&
        s_refusals[i].first.token == e.token)
      return;
  s_refusals.push_back(std::make_pair(e, by_jid));
}

bool NetLobby::identity_refused(const NetIdentity &id,
                                const std::vector<std::string> &seated_jids) {
  std::string folded = fold_name(id.name);
  for (size_t i = 0; i < s_refusals.size(); i++) {
    if (!ban_key_matches(s_refusals[i].first, folded, id)) continue;
    for (size_t k = 0; k < seated_jids.size(); k++)
      if (seated_jids[k] == s_refusals[i].second) return true;
  }
  return false;
}

NetSession::Admit NetLobby::admit_verdict(
    const NetIdentity &claimed, const NetIdentity &attested,
    bool worker_session, const std::vector<std::string> &seated_jids) {
  NetSession::Admit a =
      admit_decision(claimed, attested, worker_session, seated_jids);
  // An allow is final: NetSession sends the WELCOME on it and never asks
  // again (resolve_admission), so this is the admission, at every door.
  if (a == NetSession::AdmitAllow) net_peer_admitted(attested);
  return a;
}

NetSession::Admit NetLobby::admit_decision(
    const NetIdentity &claimed, const NetIdentity &attested,
    bool worker_session, const std::vector<std::string> &seated_jids) {
  // Both identities are consulted: the claim carries the name a casual
  // rejoiner reuses, the attestation carries the TOKEN (and the attested
  // name) a rename can't shake. An attestation that lands mid-hold is seen
  // — the admit check re-reads it on every call.
  if (identity_banned(claimed) || identity_banned(attested))
    return NetSession::AdmitBanned;
  // Someone already seated can't play with them (refuse_identity): the
  // platform-policy refusal, since that is what it is — just not ours.
  if (identity_refused(claimed, seated_jids) ||
      identity_refused(attested, seated_jids)) {
    NET_LOG("net: refusing a player someone in the room can't play with\n");
    return NetSession::AdmitNotAllowed;
  }
  // The platform's say on this particular peer (net_policy.h), ahead of the
  // room's anonymous-players setting: it applies whatever that is set to.
  switch (net_peer_verdict(claimed, attested)) {
    case NET_PEER_REFUSE: return NetSession::AdmitNotAllowed;
    case NET_PEER_WAIT:   return NetSession::AdmitWaitPolicy;
    case NET_PEER_ALLOW:  break;
  }
  if (g_prefs.allow_anonymous) return NetSession::AdmitAllow;
  // Policy NO with no worker behind the door: nobody on this path can
  // EVER be attested, so no wait could resolve — refuse now, with the
  // honest reason. This used to be an allow ("a LAN peer was invited"),
  // and a banned pilot renamed and walked back in through the LAN door
  // (field, 2026-08-30); the door itself is CLOSED under NO now
  // (lan_door_start / net_host_lan_rejoin_poll), so this is the backstop
  // for an exchange racing the toggle, not the primary gate.
  if (!worker_session) return NetSession::AdmitAnonymous;
  // Deliberately NOT the peer's own claim: an unattested name is a
  // self-report, which is exactly what this policy exists to refuse.
  // BANNABLE, not merely named (decided 2026-11-04, kit72): a verified
  // account with no name — Xbox (PlayFab) and Game Center prove the
  // account but return no alias — carries the worker's ban token, so a
  // ban on that pilot holds through any rename, which is what NO exists
  // to guarantee. It used to ask for an attested NAME
  // (net_identity_anonymous) and refused every verified Xbox and iOS
  // player as anonymous. "No verdict yet" and "verdict said nothing" are
  // the same stored state here — both are Wait, and the session's hold
  // turns a Wait that never resolves into the refusal.
  if (!net_identity_bannable(attested)) return NetSession::AdmitWait;
  return NetSession::AdmitAllow;
}

bool NetLobby::identity_banned(const NetIdentity &id) {
  std::string folded = fold_name(id.name);
  for (size_t i = 0; i < s_bans.size(); i++)
    if (ban_key_matches(s_bans[i], folded, id)) return true;
  return false;
}

void NetLobby::clear_bans() {
  s_bans.clear();
  s_refusals.clear();
}

NetLobby::NetLobby()
    : screen_(Choose),
      selection_(0),
      hosting_(false),
      transport_(nullptr),
      session_(nullptr),
      signal_(nullptr),
      offer_sent_(false),
      answer_sent_(false),
      signal_wait_ms_(0),
      paste_pending_(false),
      code_clip_pending_(false),
      code_clip_retry_ms_(0),
      rejoin_mode_(false),
      rejoin_retry_ms_(0),
      rejoin_budget_ms_(0),
      cold_invite_(false),
      seat_reconnect_(false),
      host_silent_ms_(0),
      seat_offer_wait_ms_(0),
      seat_offer_seen_(false),
      last_seating_ticks_(0),
      connect_wait_ms_(0),
      status_ms_(0),
      currentTime(0),
      viewpoint(Point(0, WORLD_H / 2)),
      // camera_z 0: same menu-style origin camera as Menu::draw().
      starfield(new GLStarfield(Point(WORLD_W, WORLD_H), star_density_scale(),
                                0.0f, g_prefs.parallax)) {
  // A controller plugged in before the lobby opened (Steam Deck: always)
  // gets the picker/hints immediately, not only after the first press.
  // Not on web: browsers report phantom gamepad slots (Chrome's
  // getGamepads() is four nulls with nothing connected), so SDL
  // over-counts there — a real pad reveals the picker on its first input.
#ifndef __EMSCRIPTEN__
  controller_seen_ = pad_count() > 0;
#endif
  // Warm the platform verification credential (NETPLAY.md V1): minting a
  // Steam Web-API ticket is async, so kick it off the moment the lobby opens
  // — by the time a room is created/joined (socket + relay round-trip later)
  // the ticket has completed and rides the first identity announce. A no-op
  // on builds without a verification backend (returns "").
  (void)net_local_verify_credential();
}

void NetLobby::fail_online_not_allowed(bool from_choose) {
  policy_blocked_ = true;
  policy_from_choose_ = from_choose;
  screen_ = LobbyFailed;
  set_policy_fail_text();
  NET_LOG("[lobby] online play refused (reason %d)\n", (int)policy_reason_);
  // The platform's own dialog, if it has one (net_policy.h): the reason
  // and, where the player can fix it, the way to — for a player who isn't
  // signed in, the platform's sign-in.
  net_online_play_explain();
}

void NetLobby::set_policy_fail_text() {
  policy_reason_ = net_online_play_refusal();
  switch (policy_reason_) {
    case NET_ONLINE_REFUSED_SIGN_IN:
      // Said plainly: "not allowed" read as a ban when the only thing
      // missing was a signed-in player (Xbox kit, 2026-11-08).
      fail_headline_ = "SIGN IN TO PLAY ONLINE";
      set_status("NO PLAYER IS SIGNED IN", 2 * STATUS_SHOW_MS);
      break;
    case NET_ONLINE_REFUSED_OTHER_PLAYER:
      fail_headline_ = "RESTART TO PLAY AS THIS PLAYER";
      set_status("A DIFFERENT PLAYER SIGNED IN", 2 * STATUS_SHOW_MS);
      break;
    case NET_ONLINE_REFUSED_ACCOUNT:
    default:
      fail_headline_ = "ONLINE PLAY NOT ALLOWED";
      set_status("THIS ACCOUNT CANNOT PLAY ONLINE", 2 * STATUS_SHOW_MS);
      break;
  }
}

void NetLobby::tick_policy_block() {
  if (!policy_blocked_ || screen_ != LobbyFailed) return;
  if (net_online_play_allowed()) {
    if (!policy_from_choose_) return;  // TRY AGAIN goes back to the menu
    NET_LOG("[lobby] online play allowed again - back to the chooser\n");
    policy_blocked_ = false;
    policy_from_choose_ = false;
    reset_to_choose();
    set_status("READY TO PLAY ONLINE");
    return;
  }
  if (net_online_play_refusal() != policy_reason_) set_policy_fail_text();
}

NetLobby::NetLobby(const std::string &rejoin_code,
                   const std::string &rejoin_token)
    : NetLobby(rejoin_code, /*relay_rejoin=*/true, rejoin_token) {}

NetLobby::NetLobby(const std::string &rejoin_code, bool relay_rejoin,
                   const std::string &rejoin_token)
    : NetLobby() {
  hosting_ = false;
  // An auto-rejoin arrives from gameplay with the fire trigger plausibly
  // still down, and a fresh state's RT edge would read its next sample as
  // a confirm. Pre-arm the edge BEFORE the early exits below — a policy
  // fail or netless build lands on LobbyFailed, where that phantom
  // confirm would dismiss the fail screen unread. Invite accepts share
  // this ctor and inherit the pre-arm: arriving from the menu it just
  // costs one swallowed first pull, the safe default.
  nav_assume_rt_held();
  // The game lost its host and sent us to get back in: from here on this
  // room's code is a rejoin, also when this lobby gives up and the player
  // enters it again by hand (keep_dropped_seat). Before the early exits
  // below: the game has already let go of its copy of the code and the
  // token, and a sign-in that flaps at this moment must not cost the seat.
  // A cold invite is no such thing, and is told apart by relay_rejoin.
  if (relay_rejoin) keep_dropped_seat(rejoin_code, rejoin_token);
  // Same policy gate as the interactive JOIN commit (confirm()): this ctor
  // is a join commit too — auto-rejoin and platform invite accepts.
  if (!net_online_play_allowed()) {
    fail_online_not_allowed();
    return;
  }
  Presence::set_joining();  // auto-rejoin / invite-accept: joining a game
  Net::set_net_log_role(false);  // rejoin is always the client side
  transport_ = NetTransport::create();
  signal_ = NetSignal::create();
  if (!transport_ || !signal_) {
    set_status("NETPLAY NOT AVAILABLE ON THIS BUILD");
    screen_ = LobbyFailed;
    return;
  }
  code_entry_ = rejoin_code;
  rejoin_token_ = rejoin_token;
  rejoin_mode_ = true;
  // An invite into the room we were dropped from is the same return by
  // another door: it knocks as the rejoin too, and stays a cold invite in
  // everything else (fast failure, no reconnect wait).
  const bool dropped = !relay_rejoin && code_entry_ == s_dropped_code;
  if (dropped) {
    rejoin_token_ = s_dropped_token;
    NET_LOG("[lobby] invite to room %s (dropped from it - as a rejoin)\n",
            code_entry_.c_str());
  }
  // A backgrounded host that hasn't resumed within a minute usually isn't
  // coming back soon (the room's reclaim grace is 2 min, but waiting it
  // out reads as a hang — the joiner can TRY AGAIN from the fail screen).
  rejoin_budget_ms_ = 60000;
  transport_->set_trickle(true);  // room flow: live relay carries candidates
  transport_->set_force_relay(s_join_force_relay);  // keep a TURN test relayed
  signal_->connect_join(net_signal_url(), code_entry_, relay_rejoin || dropped,
                        rejoin_token_);
  signal_wait_ms_ = 0;
  screen_ = RoomJoining;
  set_status("RECONNECTING");
}

// Cold invite / deep-link accept: the room-code ctor's connect setup, but
// flagged so any failure fails fast (see the header and the cold_invite_
// gates below). "JOINING THE ROOM" (drawn by the RoomJoining else) reads
// truer than the rejoin ctor's "RECONNECTING" — nothing was connected to
// lose. The delegated ctor lands on LobbyFailed if the transport/signal
// could not even be created, so only relabel a live join attempt.
NetLobby::NetLobby(const std::string &invite_code, InviteAcceptTag)
    : NetLobby(invite_code, /*relay_rejoin=*/false) {
  cold_invite_ = true;
  NET_LOG("[lobby] invite accepted - joining room %s\n", invite_code.c_str());
  if (screen_ == RoomJoining) set_status("JOINING THE ROOM");
  // e2e hook (relay_retry.sh mode 4): the invite's first attempt is
  // relay-only and so fails with no relay before the 15 s connect timer,
  // the path that must reach retry_join_after_connect_failure.
  if (transport_ && test_relay_fail_once() == 1) transport_->set_force_relay(true);
}

// CodeEntry character picker for controllers: the code alphabet drawn as
// a grid under the code slots, current cell enlarged. Doubles as visible
// documentation of which characters codes can contain. Each row centres
// itself (the last row is short).
void NetLobby::draw_picker() {
  const int n = (int)strlen(NET_ROOM_CODE_ALPHABET);
  for (int i = 0; i < n; i++) {
    int row = i / PICKER_COLS, col = i % PICKER_COLS;
    int row_start = row * PICKER_COLS;
    int cols_in_row = (n - row_start < PICKER_COLS) ? n - row_start
                                                    : PICKER_COLS;
    float x = (col - (cols_in_row - 1) * 0.5f) * PICKER_CELL_W;
    float y = PICKER_TOP_Y - row * PICKER_ROW_H;
    char s[2] = {NET_ROOM_CODE_ALPHABET[i], '\0'};
    Typer::draw_centered(x, y, s, i == picker_index_ ? 22 : 13);
  }
}

// The soft keyboard drives CodeEntry on touch platforms; the existing
// keyboard() path receives its characters via SDL_TEXTINPUT. On Steam
// Deck the Steamworks floating keyboard plays the same role — it types
// plain key events into the game, summoned/dismissed on the same edges.
// Where neither exists this is a no-op and the controller picker or a
// physical keyboard carries code entry. Returns true when the floating
// keyboard actually came up (Deck) — the caller hides the picker under
// it (floating_kb_up_).
bool NetLobby::code_entry_keyboard(bool open) {
  if (is_touch_mode()) {
    if (open) SDL_StartTextInput();
    else SDL_StopTextInput();
    return false;
  }
  if (open) {
    // The code slots (virtual y 120 down to 24, size-48 glyphs, centre
    // half-width) as a window-pixel rect, so the keyboard docks clear
    // of what the player is typing into.
    float H = Typer::scaled_window_height;
    int top = (int)((1.0f - 120.0f / H) * Typer::window_height * 0.5f);
    int height = (int)((96.0f / H) * Typer::window_height * 0.5f);
    return steam_show_floating_keyboard(Typer::window_width / 4, top,
                                        Typer::window_width / 2, height);
  }
  // Count the dismiss only when the keyboard is believed up: it then
  // fires exactly one Dismissed callback, which the tick drain credits
  // to us rather than reading as a user dismiss (see the member doc).
  // The dismiss call itself is always issued — harmless if already down.
  if (floating_kb_up_) floating_kb_dismiss_pending_++;
  steam_dismiss_floating_keyboard();
  return false;
}

// LAN rejoin (round 4): the lost session came through the LAN door, so
// there is no room code — browse for the remembered host name and
// auto-pair when its beacon reappears (the host's game re-beacons on
// loss; a restarted host beacons the same name from its lobby). Shares
// the relay rejoin's honest-wait display and 60 s budget.
NetLobby::NetLobby(const std::string &lan_host_name, LanRejoinTag)
    : NetLobby() {
  hosting_ = false;
  // Before the early exit, like the relay twin — the fire trigger may
  // still be down from the game this rejoin left.
  nav_assume_rt_held();
  Presence::set_joining();
  Net::set_net_log_role(false);
  transport_ = NetTransport::create();
  if (!transport_ || !NetLan::available() || !lan_browse_.start()) {
    set_status("NETPLAY NOT AVAILABLE ON THIS BUILD");
    screen_ = LobbyFailed;
    return;
  }
  lan_rejoin_ = true;
  lan_rejoin_name_ = lan_host_name;
  lan_browse_ms_ = 0;
  rejoin_mode_ = true;
  rejoin_budget_ms_ = 60000;
  screen_ = RoomJoining;
  set_status("RECONNECTING");
  NET_LOG("[lobby] lan rejoin: browsing for %s\n", lan_rejoin_name_.c_str());
}

// A rejoin attempt failed in a retryable way (network still down, relay
// briefly unreachable): stay on the joining screen and try again.
void NetLobby::schedule_rejoin_retry(const char *why, int delay_ms) {
  NET_LOG("[lobby] rejoin retry in %d ms (%s)\n", delay_ms, why);
  set_status("RECONNECTING");
  screen_ = RoomJoining;
  signal_wait_ms_ = 0;
  if (rejoin_retry_ms_ <= 0) rejoin_retry_ms_ = delay_ms;
}

// e2e hooks (test/e2e/lobby_reclaim.sh), read once:
//  NEWTONIA_NET_TEST_LOBBY_DROP_SIGNAL_MS=N  the waiting-room host closes
//    its relay socket N ms after its Room frame, once (the worker sees an
//    ordinary drop and holds the room in grace, as for the kit's 35 min);
//  NEWTONIA_NET_TEST_LOBBY_RECLAIM_MS=N      first reclaim waits N ms
//    instead of 3 s, so a driver can knock on the room in the gap;
//  NEWTONIA_NET_TEST_LOBBY_DROP_ON_JOIN=1    the same drop, the moment the
//    first joiner's PeerJoin arrives (before its offer is gathered);
//  NEWTONIA_NET_TEST_LOBBY_DROP_AFTER_OFFER_MS=N  the same drop, N ms
//    after the first addressed offer went out (the joiner holds the
//    offer; its answer is what the gap loses);
//  NEWTONIA_NET_TEST_LOBBY_RECLAIM_BAD_TOKEN=1  the reclaim sends a wrong
//    token, which the worker refuses as no-such-room: the lost-room path;
//  NEWTONIA_NET_TEST_LOBBY_JOINER_STALL_MS=N  a seated JOINER goes deaf
//    N ms in and then loses its link (lobby_joiner_reconnect.sh, with
//    ..._JOINER_ABANDON, ..._LOBBY_NO_AUTOSTART,
//    NEWTONIA_NET_TEST_SEAT_RECONNECT_DEAD_PATH,
//    NEWTONIA_NET_TEST_SEAT_RECONNECT_KEEP_SOCKET_MS,
//    NEWTONIA_NET_TEST_NO_SEAT_REPLACES and
//    NEWTONIA_NET_TEST_LOBBY_OLD_HOST, described where read);
//  NEWTONIA_NET_TEST_JOIN_ANSWER_DELAY_MS=N  a JOINER holds its first
//    answer N ms after it is ready, so it lands inside the host's gap.
// A line a waiting-room joiner adds to the answer of a reconnect: the ICE
// passwords (space separated) of the answers it sent this room before.
// The host takes it off the answer and drops the links they belong to.
static const char kReplacesAttr[] = "a=x-newtonia-replaces:";
static std::string sdp_take_replaces(std::string &sdp) {
  size_t at = sdp.find(kReplacesAttr);
  if (at == std::string::npos || (at > 0 && sdp[at - 1] != '\n'))
    return std::string();
  size_t end = sdp.find('\n', at);
  end = end == std::string::npos ? sdp.size() : end + 1;
  std::string v = sdp.substr(at + sizeof(kReplacesAttr) - 1,
                             end - at - (sizeof(kReplacesAttr) - 1));
  while (!v.empty() && (v[v.size() - 1] == '\r' || v[v.size() - 1] == '\n'))
    v.resize(v.size() - 1);
  sdp.erase(at, end - at);
  if (v.size() > 1024) v.resize(1024);
  return v;
}

// The a=ice-pwd value of an SDP ("" when there is none): a secret the two
// ends of one link share, which is what makes it proof of who answers.
static std::string sdp_ice_pwd(const std::string &sdp) {
  size_t at = sdp.find("a=ice-pwd:");
  if (at == std::string::npos) return std::string();
  at += 10;
  size_t end = sdp.find_first_of("\r\n", at);
  std::string pwd = sdp.substr(at, end == std::string::npos ? end : end - at);
  if (pwd.size() > 128) pwd.resize(128);
  return pwd;
}

// e2e (lobby_joiner_reconnect.sh): the session ..._JOINER_ABANDON leaked,
// and with =2 a countdown to answering its OLDEST queued ping late.
static NetSession *test_abandoned_session = nullptr;
static int test_late_pong_ms = 0;
// The relay socket ..._SEAT_RECONNECT_KEEP_SOCKET_MS holds open, and how
// much longer.
static NetSignal *test_kept_signal = nullptr;
static int test_kept_signal_ms = 0;

static int test_env_int(const char *name, int dflt) {
  const char *v = SDL_getenv(name);
  return v ? std::atoi(v) : dflt;
}
static int host_reclaim_first_ms() {
  static int ms = test_env_int("NEWTONIA_NET_TEST_LOBBY_RECLAIM_MS", 3000);
  return ms;
}

void NetLobby::schedule_host_reclaim(const char *why, int delay_ms) {
  NET_LOG("[lobby] relay socket lost for room %s (%s), reclaim in %d ms\n",
          room_code_.c_str(), why, delay_ms);
  // A failed attempt (none still counting down) is worth a line on screen.
  // The first drop is silent: its reclaim normally lands in a few seconds,
  // before anyone could have used the dead code.
  if (host_reclaiming_ && host_reclaim_ms_ <= 0)
    set_status("RECONNECTING TO THE ROOM SERVER", 20000);
  // Warm a fresh verification credential now, as the in-game host does:
  // the mint is async and the reclaimed Room frame's re-announce reads it.
  if (!host_reclaiming_) (void)net_local_verify_credential();
  host_reclaiming_ = true;
  if (host_reclaim_ms_ <= 0) host_reclaim_ms_ = delay_ms;
}

void NetLobby::host_reclaim_tick(int delta) {
  if (host_reclaim_ms_ <= 0 || !signal_) return;
  host_reclaim_ms_ -= delta;
  if (host_reclaim_ms_ > 0) return;
  host_reclaim_ms_ = 0;
  static bool bad_token =
      test_env_int("NEWTONIA_NET_TEST_LOBBY_RECLAIM_BAD_TOKEN", 0) != 0;
  NET_LOG("[lobby] reclaiming room %s\n", room_code_.c_str());
  // Fresh TURN credentials ride the reclaim reply, and the Ice handler only
  // appends: keep the old set and a transport minted after the reclaim
  // would get the stale credentials first (libjuice keeps the first entry
  // per server address), failing relay joins once they expire. The
  // in-game host clears the same way (net_host_signal_reclaim_tick).
  ice_servers_.clear();
  signal_->connect_host_reclaim(net_signal_url(), room_code_,
                                bad_token ? std::string("bad") : room_token_);
}

// The room is gone for good (the reclaim came too late, or was refused).
// Seated players are still connected peer to peer, so a room with anyone
// in it carries on — only the code is dead. An empty room has nothing
// left: say so instead of showing a code nobody can use.
void NetLobby::host_room_lost(const std::string &reason) {
  NET_LOG("[lobby] room %s lost (%s)\n", room_code_.c_str(), reason.c_str());
  host_reclaiming_ = false;
  host_reclaim_ms_ = 0;
  if (signal_) {
    signal_->close();
    delete signal_;
    signal_ = nullptr;
  }
  room_token_.clear();
  mark_room_dead(room_code_);
  Invites::clear_joinable();
  joinable_advertised_ = false;
  if (!seated_.empty() || session_) {
    set_status("THE ROOM CODE EXPIRED - NO ONE NEW CAN JOIN", 30000);
    return;
  }
  teardown_waiting_room();
  if (transport_) {
    transport_->close();
    delete transport_;
    transport_ = nullptr;
  }
  // Nothing is hosted any more, so the LAN door shuts too. Left open, its
  // beacon went on advertising this host from the failure screen, and a
  // LAN joiner's answer pulled the host off it into a connection (the
  // room branch of lan_host_update is gated on the waiting room's screen,
  // so the answer took the pairwise path).
  lan_teardown();
  fail_headline_ = "THE ROOM WAS LOST";
  set_status("HOST A NEW ROOM", 2 * STATUS_SHOW_MS);
  screen_ = LobbyFailed;
}

// The handshake completed on a rejoin (WaitConnect Ready / Connected), then
// the fresh transport failed — a WebRTC path routinely flaps once in the
// first seconds after wifi/cell returns. Giving up here stranded the joiner
// on "CONNECTION LOST" with 20 s of budget and the host's 2 min reclaim grace
// still on the table (Glenn: wifi off 40 s, lost on re-enable). Drop the dead
// session and re-enter the retry loop (which is gated on !session_) so the
// next attempt reclaims the room within the remaining budget.
bool NetLobby::rejoin_retry_after_session_loss(const char *why) {
  if (!rejoin_mode_ || rejoin_budget_ms_ <= 0) return false;
  // A cold invite rides the rejoin ctor (rejoin_mode_, a budget) but the
  // retry loop in tick() never runs for it, so a retry scheduled here would
  // never fire and the invite would sit on JOINING THE ROOM for good. Its
  // one retry is retry_join_after_connect_failure (PR #641 review).
  if (cold_invite_) return false;
  // LAN rejoin: the retry is a fresh browse, not a relay reconnect.
  if (lan_rejoin_) {
    connect_wait_ms_ = 0;
    lan_rejoin_restart(why);
    return true;
  }
  delete session_;
  session_ = nullptr;
  if (transport_) {
    transport_->close();
    delete transport_;
    transport_ = nullptr;
  }
  answer_sent_ = false;
  connect_wait_ms_ = 0;
  schedule_rejoin_retry(why, 1000);
  return true;
}

// A joiner seated in the waiting room (the Connected screen, before the
// host starts) lost its link to the host. A first join had no way back:
// it read "SOMETHING WENT WRONG / CONNECTION LOST" while the host, whose
// network had only blinked, sat in its room with the code still good
// (field, Xbox dev kit host with its cable out for 10 s, PC joiner,
// 2026-12-10; the same by typed code and by a friends-list join). The
// host's waiting room frees a silent joiner's seat after 10 s and takes
// its relay socket back 3 s after a drop, so joining again works: enter
// the mid-game rejoin's retry loop (fresh transport and relay socket per
// attempt, the 60 s countdown the player can back out of). A relay that
// answers no-such-room or host-closed still ends it at once, and a kick
// or a platform refusal never gets here (they fail the screen first).
// Relay rooms only: a LAN or pasted pairing has no room to knock on.
bool NetLobby::reconnect_to_waiting_room(const char *why) {
  if (hosting_ || !used_worker_ || lan_joining_ || lan_rejoin_ ||
      code_entry_.empty())
    return false;
  // A true mid-game rejoin that got this far keeps its own budget.
  if (rejoin_mode_ && !cold_invite_ && !seat_reconnect_) return false;
  NetSignal *fresh = NetSignal::create();
  if (!fresh) return false;
  NET_LOG("[lobby] lost the host in the waiting room (%s) - joining room %s"
          " again\n", why, code_entry_.c_str());
  // Dropped from this room as of now, with the token the seat was given
  // when it was joined. The retries below renew it at each "joined", but
  // the player can back out before the first one, or the relay can stay
  // out of reach for the whole budget, and the code entered by hand after
  // that must still knock as this seat (keep_dropped_seat).
  keep_dropped_seat(code_entry_, rejoin_token_);
  delete session_;  // closes + deletes the transport it owns
  session_ = nullptr;
  if (transport_) {
    transport_->close();
    delete transport_;
    transport_ = nullptr;
  }
  // The old relay socket goes too: its close is the leave that frees
  // whatever the host still holds for us, and the retry loop joins on
  // this fresh one (flagged as a rejoin, so a seat the host has not
  // freed yet cannot refuse it at the relay).
  // e2e hook (lobby_joiner_reconnect.sh G): the old relay socket stays
  // open N ms longer, as the relay sees it when the network went away
  // under it: with three joiners in the room the relay counts it and
  // answers the reconnect "room-full" until it closes.
  int keep_ms = test_env_int("NEWTONIA_NET_TEST_SEAT_RECONNECT_KEEP_SOCKET_MS", 0);
  if (signal_ && keep_ms > 0 && !test_kept_signal) {
    NET_LOG("[lobby] TEST keeping the old relay socket open %d ms\n", keep_ms);
    test_kept_signal = signal_;
    test_kept_signal_ms = keep_ms;
    signal_ = nullptr;
  }
  if (signal_) {
    signal_->close();
    delete signal_;
  }
  signal_ = fresh;
  ice_servers_.clear();
  lookup_.stop();
  members_.clear();
  members_heard_ = false;
  held_snapshot_.clear();
  room_code_.clear();
  answer_sent_ = false;
  connect_wait_ms_ = 0;
  join_wait_ms_ = 0;
  rejoin_mode_ = true;
  cold_invite_ = false;  // it is a reconnect now: the retry loop serves it
  seat_reconnect_ = true;
  rejoin_budget_ms_ = 60000;
  rejoin_retry_ms_ = 0;
  seat_offer_wait_ms_ = 0;
  // Knock only once the host has let go of our old seat. A knock that
  // beats that is given a SECOND seat, and a room that our ghost then
  // fills starts its game by itself. The close above frees the seat at
  // once when it can reach the host; when it cannot, the host has heard
  // nothing from us since we last heard from it (we only answer its
  // pings) and frees the seat LOBBY_SILENT_MS after that.
  int wait = LOBBY_SILENT_MS + 1500 - host_silent_ms_;
  if (wait < 1000) wait = 1000;
  host_silent_ms_ = 0;
  schedule_rejoin_retry(why, wait);
  return true;
}

// Relay-only join, and the transport's TURN allocation came to nothing
// (RtcTransport::relay_unavailable). Field, Xbox dev kit 2026-11-02: the
// Allocates went unanswered for libjuice's whole 23.5 s ladder, the join
// failed at 63 s as "COULD NOT CONNECT / A FIREWALL MAY BE BLOCKING THE
// GAME", and the player's manual retry a minute later allocated at once.
// So do that retry here, once, straight away: a new transport (new socket,
// fresh DNS lookup) and a new signalling connection, which the relay
// answers with fresh TURN credentials and the host with a fresh offer.
// First joins only; an auto-rejoin already has its own retry loop
// (rejoin_retry_after_session_loss).
bool NetLobby::retry_join_after_relay_failure() {
  if (hosting_ || rejoin_mode_ || relay_retry_used_ || code_entry_.empty())
    return false;
  NetTransport *t = session_ ? session_->transport() : transport_;
  if (!t || !t->relay_unavailable()) return false;
  NetSignal *fresh = NetSignal::create();
  if (!fresh) return false;
  relay_retry_used_ = true;
  NET_LOG("[lobby] no TURN relay - joining room %s again with a fresh"
          " transport\n", code_entry_.c_str());
  restart_join(fresh);
  return true;
}

// A first room join whose transport has not connected: the host's offer
// and our answer crossed, so a healthy pairing connects within seconds
// (0.5-3.5 s measured, relay to relay included). Field, Xbox dev kit host
// 2026-11-08: the kit's TURN Allocate for our pairing got no answer at
// all, so after 10 s the host found it had no relay and dropped the
// pairing (RtcTransport::relay_unavailable, "dropping joiner"), and
// nothing told us: we sat on FOUND THE HOST / CONNECTING until libjuice's
// 39.5 s check timeout and read "COULD NOT CONNECT / A FIREWALL MAY BE
// BLOCKING THE GAME". The next join, a minute later, allocated at once.
// The same wait covers a relay-only host's single candidate path losing a
// candidate (the cause #635 found for the auto-rejoin, which got
// REJOIN_CONNECT_TIMEOUT_MS and a retry loop then; a first join got
// neither). So retry once, straight away, on a fresh transport and
// signalling socket: the old socket's leave frees whatever the host still
// holds and the fresh join gets a fresh offer and a fresh host transport,
// the same path a player backing out and typing the code again takes. The
// retry itself runs to the transport's own verdict, so a slow but live
// path is never cut short twice. Only the transport is timed (the
// handshake's admission waits run after it connects). Room joins only:
// the manual paste flow's wait includes humans ferrying codes, and a LAN
// join has its own door.
bool NetLobby::retry_join_after_connect_failure(const char *why) {
  if (hosting_ || !signal_ || lan_joining_ || connect_retry_used_ ||
      code_entry_.empty())
    return false;
  // A true mid-game rejoin has its own retry loop; a cold invite rides the
  // rejoin ctor but is a first join, with none (rejoin_after_host_back).
  if (rejoin_mode_ && !cold_invite_) return false;
  NetTransport *t = session_ ? session_->transport() : transport_;
  if (t && t->connected()) return false;
  NetSignal *fresh = NetSignal::create();
  if (!fresh) return false;
  connect_retry_used_ = true;
  NET_LOG("[lobby] %s after %d ms - joining room %s again with a fresh"
          " transport\n", why, connect_wait_ms_, code_entry_.c_str());
  restart_join(fresh);
  return true;
}

// The room's host lost its relay socket and reclaimed the room
// ({t:"peer", ev:"host-back"}). Whatever we were negotiating may have
// crossed the gap: an answer or candidates sent while the host was away
// went nowhere (the worker has no host to relay them to), so a pairing not
// yet connected would wait out its timeout. Join again on a fresh socket
// instead: the old jid's leave frees the host's half-made pairing and the
// new jid's join gets a fresh offer — the same path a player backing out
// and retyping the code takes. A connected link needs no relay; leave it.
//
// A cold invite / deep-link accept rides the rejoin ctor (rejoin_mode_ is
// set) but is a first join, with no retry loop of its own to fall back on,
// so it takes this recovery too. A true mid-game rejoin keeps its own
// retry loop (schedule_rejoin_retry) and is left to it.
bool NetLobby::rejoin_after_host_back() {
  if (hosting_ || (rejoin_mode_ && !cold_invite_) || code_entry_.empty())
    return false;
  if (screen_ != RoomJoining && screen_ != WaitConnect) return false;
  NetTransport *t = session_ ? session_->transport() : transport_;
  if (t && t->connected()) return false;
  NetSignal *fresh = NetSignal::create();
  if (!fresh) return false;
  NET_LOG("[lobby] host reclaimed room %s - joining again\n",
          code_entry_.c_str());
  restart_join(fresh);
  return true;
}

// A fresh transport and signalling socket for the same room code; the old
// socket's close tells the host to drop the half-made pairing.
void NetLobby::restart_join(NetSignal *fresh) {
  delete session_;  // closes + deletes the transport it owns
  session_ = nullptr;
  if (transport_) {
    transport_->close();
    delete transport_;
  }
  transport_ = NetTransport::create();
  if (transport_) {
    transport_->set_trickle(true);
    transport_->set_force_relay(s_join_force_relay);
  }
  // Closing the old socket is what tells the host to drop the half-made
  // pairing (the worker reports the joiner gone), exactly as if the player
  // had backed out and typed the code again.
  if (signal_) {
    signal_->close();
    delete signal_;
  }
  signal_ = fresh;
  ice_servers_.clear();
  members_.clear();
  room_code_.clear();
  answer_sent_ = false;
  connect_wait_ms_ = 0;
  signal_wait_ms_ = 0;
  join_wait_ms_ = 0;
  set_status(cold_invite_ ? "JOINING THE ROOM" : "CONNECTING");
  screen_ = RoomJoining;
  // Flagged as a rejoin: the relay admitted this pilot a moment ago, and
  // the host may still count the seat it gave the abandoned attempt, so
  // an unflagged knock was refused "room-full" by a room holding a seat
  // for nobody but us (field, 2026-12-11). The relay's own cap on joiner
  // sockets still applies.
  signal_->connect_join(net_signal_url(), code_entry_, true, rejoin_token_);
}

NetLobby::~NetLobby() {
  // Leaving the lobby (into the game once the peer connected, or back to the
  // menu): no longer joinable — the co-op slot is full or gone. A no-op if we
  // never advertised (joiner, or non-Steam build).
  Invites::clear_joinable();
  lan_teardown();  // beacon/browse sockets + the LAN door's transport
  teardown_waiting_room();  // pending + seated peers not handed to a game
  delete session_;  // closes + deletes the transport it owns
  if (!session_ && transport_) {
    transport_->close();
    delete transport_;
  }
  if (signal_) {
    signal_->close();
    delete signal_;
  }
  // Cancel any verification ticket still outstanding (the one warmed on open
  // if we never joined, or a spent one) — but ONLY when this lobby ends the
  // netplay chain (backed out / failed to the menu). On a hand-off the GLGame
  // owns the credential lifetime: a host-reclaim re-attest needs the warmed
  // ticket (releasing here shipped every reclaim announce credential-less),
  // and on a fast ICE connect the hand-off can beat the worker's validation
  // round-trip, so cancelling here could invalidate a ticket still in
  // flight. ~GLGame mops up at the true end of the chain.
  if (!handed_off_to_game_) net_release_verify_credentials();
  delete starfield;  // owned; heap + GPU buffers leak per lobby visit otherwise
}

void NetLobby::set_status(const char *text, int show_ms) {
  status_ = text;
  status_ms_ = show_ms > 0 ? show_ms : STATUS_SHOW_MS;
}

void NetLobby::reset_to_choose() {
  fail_headline_ = "SOMETHING WENT WRONG";
  teardown_waiting_room();
  delete session_;
  session_ = nullptr;
  if (transport_) {
    transport_->close();
    delete transport_;
    transport_ = nullptr;
  }
  if (signal_) {
    signal_->close();
    delete signal_;
    signal_ = nullptr;
  }
  room_code_.clear();
  rejoin_token_.clear();
  seats_reported_ = -1;
  seated_jids_reported_.clear();
  code_entry_.clear();
  members_.clear();
  // A fresh join gets fresh TURN credentials from the relay; without this a
  // second join from the same lobby appended them after the first join's,
  // and the ICE agent took the first (stale) pair (kit log 2026-11-02:
  // "joining with 8 turn servers", "Duplicate TURN server, ignoring").
  ice_servers_.clear();
  lookup_.stop();
  offer_sent_ = false;
  answer_sent_ = false;
  signal_wait_ms_ = 0;
  paste_pending_ = false;
  connect_wait_ms_ = 0;
  // A manual retry is a fresh join, not a rejoin: it fails fast and on the
  // typed join's screens. What it tells the relay is another matter, and
  // the code of the room we were dropped from still knocks as a rejoin
  // (keep_dropped_seat).
  rejoin_mode_ = false;
  seat_reconnect_ = false;
  old_proofs_.clear();
  rejoin_retry_ms_ = 0;
  lan_teardown();  // re-picking HOST/JOIN re-opens the LAN door fresh
  lan_host_name_.clear();
  screen_ = Choose;
}

void NetLobby::leave_to_menu() {
  // The hand-off to GLGame is committed once handed_off_to_game_ is set:
  // an input landing in the one-frame window before the StateManager
  // swap would overwrite next_state (request_state_change reassigns
  // without deleting), leaking the constructed game with its live
  // session — and, for a host, send_close would kill the room the game
  // is about to own. Ignore the exit; the swap happens next tick.
  if (handed_off_to_game_ || leaving_ms_ > 0) return;
  // A seated joiner tells the host it is going, so the host frees the seat
  // and its count now, not when the link finally times out (field,
  // 2026-10-27: the host's roster kept a player who had left). Old hosts
  // ignore an event they don't expect pre-start, so this needs no PROTO
  // bump.
  if (!hosting_ && screen_ == Connected && session_ &&
      session_->phase() == NetSession::Ready && session_->transport()) {
    std::vector<uint8_t> msg;
    Net::put_header(msg, Net::MSG_EVENT, (uint8_t)session_->player_id());
    Net::put_u8(msg, Net::EV_BYE);
    Net::put_u32(msg, 0);
    session_->transport()->send_reliable(&msg[0], msg.size());
    NET_LOG("[lobby] leaving the waiting room - told the host\n");
    forget_dropped_seat(room_code_);  // left on purpose: the seat is given up
    leaving_ms_ = LEAVE_DRAIN_MS;
    return;
  }
  finish_leave_to_menu();
}

void NetLobby::finish_leave_to_menu() {
  code_entry_keyboard(false);
  floating_kb_up_ = false;
  // Host abandoning the room: kill it at the relay now, or its code stays
  // claimable-but-hostless for the whole reclaim grace window.
  if (hosting_ && signal_) signal_->send_close();
  request_state_change(new Menu());
}

// The manual clipboard flow asks the two players to carry a long offer and
// a long answer to each other by hand. A build whose players cannot do that
// (no clipboard to copy them through and no keyboard to type them on)
// defines NEWTONIA_NO_MANUAL_CODES, and a host that cannot get a room then
// gets a plain failure screen with a way back, as a joiner always has
// (join_unreachable). NEWTONIA_NET_TEST_NO_MANUAL_CODES=1 is the same
// switch at run time, for test/e2e/no_manual_codes.sh.
static bool manual_codes_offered() {
#ifdef NEWTONIA_NO_MANUAL_CODES
  return false;
#else
  static const bool off = [] {
    const char *e = getenv("NEWTONIA_NET_TEST_NO_MANUAL_CODES");
    return e && e[0] && e[0] != '0';
  }();
  return !off;
#endif
}

void NetLobby::confirm() {
  if (screen_ == Choose) {
    if (selection_ == 2) {  // the BACK TO MENU band
      leave_to_menu();
      return;
    }
    // Platform policy gate (net_policy.h; the default backend always
    // allows). The menu already hides ONLINE when disallowed — this covers
    // a mid-session privilege change and any path straight into the lobby.
    if (!net_online_play_allowed()) {
      fail_online_not_allowed(/*from_choose=*/true);
      return;
    }
    hosting_ = (selection_ == 0);
    // A NEW room starts with nobody barred: bans belong to the room you
    // kicked them out of, not to the player forever. (Rejoining/resuming
    // an existing room does NOT come through here, so its bans survive.)
    if (hosting_) clear_bans();
    // Every NET_LOG from here on says which side it came from —
    // side-by-side host+client captures otherwise read as one soup.
    Net::set_net_log_role(hosting_);
    transport_ = NetTransport::create();
    if (!transport_) {  // menu hides ONLINE when unavailable; belt & braces
      set_status("NETPLAY NOT AVAILABLE ON THIS BUILD");
      screen_ = LobbyFailed;
      return;
    }
    signal_ = NetSignal::create();
    // Room flow trickles ICE (M3-2b): the relay carries candidates, so the
    // SDP goes out the moment it exists instead of after gathering. The
    // manual clipboard flow keeps the full non-trickle blob (and
    // fall_back_to_manual() flips this off again before any start_*).
    if (signal_) transport_->set_trickle(true);
    if (hosting_) {
      Presence::set_hosting();  // "Hosting a Co-Op Game" in the friends list
      lan_door_start();
      if (signal_) {
        // start_host() waits for the Room frame: the relay sends the TURN
        // credentials first, and ICE servers bind at pc creation.
        signal_->connect_host(net_signal_url());
        signal_wait_ms_ = 0;
        screen_ = RoomHost;
      } else if (!manual_codes_offered()) {
        host_unreachable("no room server client");
      } else {
        transport_->start_host();
        screen_ = HostGathering;
      }
    } else {
      Presence::set_joining();  // "Joining a Co-Op Game"
      if (NetLan::available()) {
        lan_browse_.start();
        lan_browse_ms_ = 0;
        lan_blob_held_ = false;
      }
      if (signal_) {
        screen_ = CodeEntry;
        floating_kb_up_ = code_entry_keyboard(true);
        if (floating_kb_up_) floating_kb_available_ = true;
        // If the clipboard already holds the friend's code (the host side
        // auto-copies it), prefill and join without any typing. Started
        // here so the web backend's read stays inside the user gesture.
        code_clip_pending_ = true;
        net_clipboard_read_start();
      } else if (!manual_codes_offered()) {
        join_unreachable("no room server client");
      } else {
        screen_ = JoinWaitOffer;
      }
    }
  } else if (screen_ == CodeEntry) {
    if (code_entry_.size() == (size_t)NET_ROOM_CODE_LEN) {
      code_entry_keyboard(false);
      floating_kb_up_ = false;
      // Every join through here is player-driven; the clipboard AUTO-join
      // site re-flags it right after this call (its failure stays silent —
      // task #165). The join itself is sent synchronously below, the
      // relay's verdict only ever arrives later via pump_signal.
      last_join_was_auto_ = false;
      // Applied here, not at transport creation: the "0" arming happens
      // while typing, after the transport already exists. The pc (and its
      // ICE policy) is only built at start_join, so this is in time.
      if (transport_) {
        int fail = test_relay_fail_once();
        transport_->set_force_relay(s_join_force_relay || fail > 0);
        if (fail == 2) transport_->set_lan_only(true);
      }
      relay_retry_used_ = false;  // each typed join gets its one retry
      connect_retry_used_ = false;
      rejoin_token_.clear();
      // The room we were dropped from: knock as the rejoin it is, with the
      // seat's token, so the relay does not count our own seat against us
      // (keep_dropped_seat). Everything else about the join stays a typed
      // one: its wait, its retry and its failure screens.
      const bool dropped = code_entry_ == s_dropped_code;
      if (dropped) rejoin_token_ = s_dropped_token;
      NET_LOG("[lobby] joining room %s%s\n", code_entry_.c_str(),
              dropped ? " (dropped from it - as a rejoin)" : "");
      signal_->connect_join(net_signal_url(), code_entry_, dropped,
                            rejoin_token_);
      signal_wait_ms_ = 0;
      screen_ = RoomJoining;
    } else {
      set_status("THE CODE IS 5 LETTERS");
    }
  } else if (screen_ == RoomHost && waiting_room()) {
    // Not gated on seated_ any more: the policy row is up before anyone
    // arrives, which is exactly when a host would set it. START itself
    // no-ops on an empty room (waiting_room_start).
    if (host_row_kind(host_row_selected()) == HostRowExit) {
      leave_to_menu();  // the band is a real row here, so confirm answers it
      return;
    }
    if (host_row_kind(host_row_selected()) == HostRowInvite) {
      NET_LOG("[lobby] opening the platform's invite picker\n");
      Invites::show_send();
    } else if (host_row_kind(host_row_selected()) == HostRowAnon) {
      // Two-state row: confirm toggles it, same as left/right (the in-game
      // roster's twin answers all three too).
      toggle_allow_anonymous();
    } else if (host_sel_ >= 0 && host_sel_ < (int)seated_.size()) {
      // A peer row is picked: first confirm arms, second performs whichever
      // removal left/right settled on. START is still on this same key with
      // no row picked, which is why arming exists at all.
      // The profile action has nothing to arm: one confirm shows the card.
      if (host_row_profile_picked(host_sel_)) {
        NET_LOG("[lobby] waiting room: showing seat %d's profile\n",
                seated_[host_sel_].seat);
        net_peer_show_profile(host_row_profile_identity(host_sel_));
      } else if (host_kick_armed_ == host_sel_) {
        host_kick_selected(host_ban_);
      } else {
        host_kick_armed_ = host_sel_;
      }
    } else {
      // PB-D6: the room screen's first-ever confirm — START GAME with
      // whoever is seated (the room also auto-starts when it fills).
      waiting_room_start();
    }
  } else if (joiner_profile_offered()) {
    // The joiner's waiting screen: the host's profile, or the exit band
    // under it, whichever holds the cursor.
    if (joiner_sel_ == 1) {
      leave_to_menu();
      return;
    }
    NET_LOG("[lobby] showing the host's profile\n");
    net_peer_show_profile(joiner_host_identity());
  } else if (lan_rejoin_browsing() && lan_sel_ >= 0) {
    // Enter/A on a highlighted row of the rejoin wait screen (see draw's
    // RoomJoining case): join it instead of waiting out the budget.
    lan_join_selected();
  } else if (rejoin_mode_ && screen_ == RoomJoining) {
    // The rejoin wait's BACK TO MENU is a real menu row — it draws the
    // shared cursor (see the band draw), so confirm must answer it: give
    // up the rejoin and leave. It used to be a dead label that only Esc
    // or a tap could activate (Glenn: "couldn't select return to menu as
    // a menu item", 2026-08-07). A highlighted LAN host row was already
    // taken by the branch above, so confirm here always means the exit.
    leave_to_menu();
  } else if (screen_ == LobbyFailed) {
    // A policy-blocked account gets no chooser: HOST and JOIN would both
    // refuse with the same headline, an infinite dead-end — back to the
    // menu, whose ONLINE row tries afresh (the platform's explain dialog
    // may have fixed the account meanwhile).
    if (policy_blocked_) {
      // Nobody signed in: confirm asks for the platform's sign-in again
      // (the first one may have been cancelled), and a sign-in brings the
      // chooser back by itself (tick_policy_block).
      if (policy_reason_ == NET_ONLINE_REFUSED_SIGN_IN) {
        net_online_play_explain();
        return;
      }
      leave_to_menu();
      return;
    }
    // Back to the HOST/JOIN chooser for everyone (Glenn). A failed JOIN
    // used to rebuild an empty join screen via retry_join(), but that
    // screen deliberately skips the clipboard auto-read — re-entering
    // JOIN from the chooser is one press and arms everything fresh.
    reset_to_choose();
  }
}

// A host with no room and no manual codes to fall back on: say why, and
// leave TRY AGAIN (back to the chooser) and BACK TO MENU as the ways on.
void NetLobby::host_unreachable(const char *why) {
  NET_LOG("[lobby] host failed: %s (no manual codes on this build)\n", why);
  teardown_waiting_room();
  if (signal_) {
    signal_->close();
    delete signal_;
    signal_ = nullptr;
  }
  // The door opened at the commit: a LAN joiner would land on the manual
  // screens this build does not have. HOST from the chooser reopens it.
  lan_teardown();
  if (!strcmp(why, "rate-limited")) {
    // The room server's limit on new rooms from one address.
    fail_headline_ = "TOO MANY ROOMS OPENED";
    set_status("WAIT A FEW MINUTES AND TRY AGAIN", 2 * STATUS_SHOW_MS);
  } else {
    fail_headline_ = "COULD NOT REACH THE ROOM SERVER";
    set_status("CHECK YOUR INTERNET CONNECTION", 2 * STATUS_SHOW_MS);
  }
  screen_ = LobbyFailed;
}

// The signal server never answered (or refused the room): keep the pair
// playable through the Milestone 1 clipboard flow.
void NetLobby::fall_back_to_manual(const char *why) {
  if (!manual_codes_offered()) {
    host_unreachable(why);
    return;
  }
  NET_LOG("[lobby] manual fallback: %s\n", why);
  // The manual clipboard flow is structurally pairwise (PB-D6): a waiting
  // room losing its relay tears its un-started peers down and falls back
  // to the 2P rescue path like any host.
  teardown_waiting_room();
  if (signal_) {
    signal_->close();
    delete signal_;
    signal_ = nullptr;
  }
  // No worker: this is a worker-less (OFFLINE) session — the peer's claimed
  // name/platform render as-is (net_identity.h), and nothing is attested.
  used_worker_ = false;
  attested_peer_ = NetIdentity();
  set_status("NO ROOM SERVER - USING MANUAL CODES");
  // The clipboard blob must carry every candidate: back to non-trickle
  // (always before start_* — the host deferred its start to the Room
  // frame that never came, the joiner starts at paste time).
  // A waiting-room host deleted its probe transport at the Room frame
  // (offers were per-jid) — mint a fresh one for the manual blob.
  if (hosting_ && !transport_) transport_ = NetTransport::create();
  if (transport_) transport_->set_trickle(false);
  if (hosting_ && transport_) transport_->start_host();  // was deferred
  screen_ = hosting_ ? HostGathering : JoinWaitOffer;
}

// Close the LAN door: the co-op slot is spoken for (either door's joiner
// completed, or the lobby is being torn down/reset).
// The LAN door's opener (NETPLAY.md "LAN is not a mode"): beacon + serve
// the manual INVITE blob over TCP from its own no-STUN transport, beside
// the relay flow. Offline this is what still works; online it's the couch
// shortcut. Two gates: lan_visible (the INI-only broadcast opt-out) and
// the ANONYMOUS POLICY — a LAN peer can never be attested (there is no
// worker on that path, and the host can't verify a platform credential
// itself), so ALLOW ANONYMOUS NO closes this door entirely. It used to
// stay open under NO on the "a LAN peer was invited" premise, and a
// BANNED pilot renamed and walked straight back in through it (field,
// two Steam accounts, 2026-08-30). One opener for both its callers —
// the HOST commit and the policy toggle flipping back to YES.
void NetLobby::lan_door_start() {
  if (!hosting_ || lan_announce_.running()) return;
  if (!g_prefs.lan_visible || !g_prefs.allow_anonymous) return;
  if (!NetLan::available()) return;
  lan_beacon_name_ = NetLan::local_host_name();
  if (!lan_announce_.start(lan_beacon_name_)) return;
  lan_transport_ = NetTransport::create();
  if (lan_transport_) {
    lan_transport_->set_lan_only(true);
    lan_transport_->set_trickle(false);
    lan_transport_->start_host();
  }
}

void NetLobby::lan_teardown() {
  lan_announce_.stop();
  lan_browse_.stop();
  if (lan_transport_) {
    lan_transport_->close();
    delete lan_transport_;
    lan_transport_ = nullptr;
  }
  lan_offer_set_ = false;
  lan_joining_ = false;
  lan_sel_ = -1;
  lan_browse_ms_ = 0;
  lan_blob_held_ = false;
}

// Host side of the LAN door, every tick while hosting: feed the announcer
// the offer blob once gathering mints it, and adopt a completed joiner —
// the LAN transport becomes THE session transport and the relay door
// closes (its room is killed so the code dies with it).
void NetLobby::lan_host_update(int delta) {
  if (!lan_announce_.running()) return;
  // The policy gate, per tick like GLGame's door (net_host_lan_rejoin_poll):
  // structural, so an open door closes on the next pump however the pref
  // flipped — the invariant can't depend on every toggle path being wired.
  // A LAN peer can never be attested, which is why NO means the door.
  if (!g_prefs.allow_anonymous) {
    lan_teardown();
    NET_LOG("[lobby] lan door closed (anonymous players disabled)\n");
    return;
  }
  // A live session_ means the PAIRWISE path won while beaconing — the
  // classic relay pair, or the degraded flows (manual fallback, a
  // pre-multi-join worker's un-jid'd answer). Close the door regardless
  // of waiting_room(): post-B7 that predicate is true for every shipping
  // host, so the old `!waiting_room() &&` guard went dead and a LAN
  // joiner completing its exchange mid-ICE could reach the classic
  // adoption below and overwrite the live session_ (leak + a stranded
  // joiner). Waiting-room LAN adoptions never set session_ (they seat
  // through pending_), so this cannot fire on the multi-join path.
  if (session_) {
    lan_teardown();
    return;
  }
  // Follow a name change while nobody is engaged (the iOS Game Center
  // alias resolves after the door opened when hosting starts fast, or
  // seconds into a restarted app whose dropped client is browsing for
  // the alias): fresh joiners see the current name instead of a stale
  // generic one, and the rejoin-by-name window converges. From pairing
  // on the name is frozen for the session — the hand-off below copies
  // lan_beacon_name_ to the game, whose loss re-beacon repeats it
  // verbatim, so the name a client tapped and remembered can't drift.
  if (!lan_announce_.peer_engaged()) {
    std::string name = NetLan::local_host_name();
    if (name != lan_beacon_name_) {
      lan_beacon_name_ = name;
      lan_announce_.set_host_name(name);
    }
  }
  if (!lan_offer_set_ && lan_transport_ &&
      lan_transport_->local_description_ready()) {
    lan_announce_.set_offer_blob(
        Net::encode_signal(true, lan_transport_->local_description()));
    lan_offer_set_ = true;
  }
  std::string answer_blob;
  if (!lan_announce_.update(delta, answer_blob)) return;

  std::string sdp;
  if (Net::decode_signal(answer_blob, sdp) != 'A' || !lan_transport_) {
    NET_LOG("[lobby] lan answer blob invalid - ignoring\n");
    return;
  }
  NET_LOG("[lobby] lan joiner completed - adopting the lan transport\n");
  if (waiting_room() && screen_ == RoomHost) {
    // Screen-gated on purpose: after fall_back_to_manual the waiting-room
    // pump (also RoomHost-gated) never runs, so an adoption here would
    // mint a session nobody updates — a joiner wedged mid-handshake. The
    // manual fallback is structurally pairwise (PB-D6); off RoomHost the
    // classic single-pair adoption below takes the exchange instead.
    // B4b (PB-D6): the LAN door mints a FRESH offer per accepted exchange
    // (an SDP is single-use) instead of pairing once and closing. The
    // adopted transport becomes a pending waiting-room session on the
    // next free seat; the door re-arms below for the next couch joiner.
    // The relay door stays open beside it — a mixed LAN+relay roster is
    // fine, though with a worker in the session the display context
    // stays ONLINE-strict, so a LAN peer's claimed name renders as its
    // role label until B5 revisits per-peer display contexts.
    int seat = next_free_seat();
    if (seat == 0) {
      NET_LOG("[lobby] lan joiner ignored - room full\n");
      return;
    }
    lan_transport_->set_remote_answer(sdp);
    PendingJoiner pj;
    pj.session = new NetSession(lan_transport_, NetSession::HostRole, seat);
    // LAN door: no worker jid. The claimed-name ban list applies through
    // this same gate, and under ALLOW ANONYMOUS NO the verdict refuses
    // outright (nobody on this path can ever be attested) — though the
    // door itself is closed then (lan_door_start), so that arm is the
    // backstop for an exchange racing the toggle.
    install_admit_check(pj.session, std::string());
    pj.seat = seat;
    pj.lan = true;
    pj.offer_sent = true;  // its blob went over TCP, nothing to relay
    char key[24];
    snprintf(key, sizeof(key), "lan#%d", lan_door_serial_++);
    pending_[key] = pj;
    lan_transport_ = nullptr;  // owned by the session now
    // Re-arm the door: Announce is a single-exchange object, so restart
    // it and mint a fresh no-STUN transport whose blob the tick above
    // hands over once gathering completes. The blob must be CLEARED
    // explicitly — stop()/start() keep the stored offer, and the old
    // one is spent: a joiner served it answers a dead transport and
    // grinds to ICE failure holding a seat.
    lan_announce_.stop();
    lan_offer_set_ = false;
    lan_announce_.set_offer_blob(std::string());
    if (lan_announce_.start(lan_beacon_name_)) {
      lan_transport_ = NetTransport::create();
      if (lan_transport_) {
        lan_transport_->set_lan_only(true);
        lan_transport_->set_trickle(false);
        lan_transport_->start_host();
      }
    }
    return;
  }
  // The room stays OPEN (it used to be killed here): the WaitConnect
  // handoff gives it to GLGame via net_adopt_signal exactly like a
  // relay pairing, so a LAN session keeps the relay session's whole
  // loss toolkit — rejoin by code from anywhere, the Steam invite
  // re-advertise, and the fresh relay re-offer beside the LAN
  // re-beacon. Costs one idle socket; the code stays on the host's
  // screen for anyone who needs it. (The stored lobby offer goes stale
  // with the transport below — the rejoin poll re-offers fresh.)
  if (signal_)
    NET_LOG("[lobby] lan door won - keeping room %s open\n",
            room_code_.c_str());
  if (transport_) {
    transport_->close();
    delete transport_;
    transport_ = nullptr;
  }
  lan_announce_.stop();
  lan_transport_->set_remote_answer(sdp);
  session_ = new NetSession(lan_transport_, NetSession::HostRole);
  // The one adoption that had NO admission gate (review catch, 2026-08-30):
  // a pilot banned in the waiting room could complete a LAN blob exchange
  // after fall_back_to_manual — which deliberately leaves the beacon up —
  // and be seated with the ban never consulted. Same gate as the waiting
  // room's LAN seats: empty jid = worker-less, so claimed-name bans bite
  // and ALLOW ANONYMOUS NO refuses outright (belt — the door doesn't open
  // under NO in the first place).
  install_admit_check(session_, std::string());
  lan_transport_ = nullptr;  // owned by the session now
  // Identity display context follows HOW THE PEER WAS PAIRED — through
  // the local beacon door, i.e. net_identity.h's offline carve-out (the
  // claimed name/platform render as-is, like the manual-clipboard flow).
  // The relay room kept open above is a rejoin door, not what paired
  // this peer, and used_worker_ may be stale-true from it; a worker
  // attestation that arrives later still upgrades the fields. Field-hit
  // 2026-07-24: the Android host suppressed the iOS peer's claim to
  // role labels because the open room left the session ONLINE-strict.
  used_worker_ = false;
  attested_peer_ = NetIdentity();
  screen_ = WaitConnect;
  connect_wait_ms_ = 0;
}

// Joiner side: pump discovery (and a committed exchange). The offer blob
// arriving runs the exact manual-join machinery with the socket as the
// clipboard; the answer goes back in tick's JoinGathering case.
void NetLobby::lan_join_update(int delta) {
  if (lan_browse_.running()) lan_browse_ms_ += delta;
  lan_browse_.update(delta);

  // Never let a vanished row silently shift the highlight onto a
  // different host (the mis-tap class of bug) — drop to the code field.
  if (lan_sel_ >= lan_rows_shown()) lan_sel_ = -1;

  // LAN rejoin auto-select: the moment the remembered host's beacon is
  // back (and speaks our protocol), run the join as if its row was
  // picked. A connect refusal just waits for the next beacon; the
  // shared rejoin budget bounds the whole wait.
  if (lan_rejoin_ && !lan_joining_ && !session_ && screen_ == RoomJoining) {
    const std::vector<NetLan::HostInfo> &hosts = lan_browse_.hosts();
    for (size_t i = 0; i < hosts.size(); i++) {
      if (hosts[i].name == lan_rejoin_name_ &&
          hosts[i].proto == Net::PROTO_VERSION) {
        NET_LOG("[lobby] lan rejoin: %s reappeared\n",
                lan_rejoin_name_.c_str());
        lan_sel_ = (int)i;
        lan_join_selected();
        break;
      }
    }
  }

  if (!lan_joining_) return;

  std::string offer_blob;
  if (lan_browse_.offer_ready(offer_blob)) {
    std::string sdp;
    if (Net::decode_signal(offer_blob, sdp) == 'O' && transport_) {
      // The relay is out of the picture from here: LAN pairing is the
      // manual flow (non-trickle, and no STUN — host candidates only).
      if (signal_) {
        signal_->close();
        delete signal_;
        signal_ = nullptr;
      }
      // Worker-less pairing → offline identity context (net_identity.h):
      // the host's claimed name/platform render as-is. used_worker_ may
      // be stale-true from an earlier relay attempt in this SAME lobby
      // visit — field-hit 2026-07-24 (iOS): the own-old-room clipboard
      // probe joined the worker, failed, and its leftover flag made the
      // following LAN join render the Android host as a bare role label.
      used_worker_ = false;
      attested_peer_ = NetIdentity();
      transport_->set_trickle(false);
      transport_->set_lan_only(true);
      transport_->start_join(Net::strip_ice_candidates(sdp));
      screen_ = JoinGathering;
    } else {
      NET_LOG("[lobby] lan offer blob invalid\n");
      lan_joining_ = false;
      if (lan_rejoin_) {
        lan_rejoin_restart("invalid blob");
      } else {
        fail_headline_ = "COULD NOT JOIN THE LAN GAME";
        screen_ = LobbyFailed;
      }
    }
  }

  if (lan_browse_.failed() && screen_ != LobbyFailed) {
    lan_joining_ = false;
    // Rejoin mode keeps trying — the host may still be reopening its
    // door — bounded by the shared budget. A first join fails honestly.
    if (lan_rejoin_) {
      lan_rejoin_restart("exchange failed");
    } else {
      fail_headline_ = "COULD NOT JOIN THE LAN GAME";
      set_status("THE HOST DID NOT RESPOND");
      screen_ = LobbyFailed;
    }
  }
}

// One failed LAN rejoin attempt: back to browsing with fresh sockets
// (and a fresh transport if the old one was consumed by a start_join).
// The shared rejoin budget keeps ticking, so this can't loop forever.
void NetLobby::lan_rejoin_restart(const char *why) {
  NET_LOG("[lobby] lan rejoin retry (%s)\n", why);
  delete session_;
  session_ = nullptr;
  if (transport_) {
    transport_->close();
    delete transport_;
  }
  transport_ = NetTransport::create();
  lan_joining_ = false;
  lan_sel_ = -1;
  lan_browse_.start();
  lan_browse_ms_ = 0;
  screen_ = RoomJoining;
  set_status("RECONNECTING");
}

// The LAN rejoin wait screen is showing its live host rows (see draw's
// RoomJoining case) and nothing is committed yet — rows are selectable.
bool NetLobby::lan_rejoin_browsing() const {
  return screen_ == RoomJoining && lan_rejoin_ && !lan_joining_ && !session_;
}

// A host row on CodeEntry was chosen (Enter on the highlight).
void NetLobby::lan_join_selected() {
  const std::vector<NetLan::HostInfo> &hosts = lan_browse_.hosts();
  if (lan_sel_ < 0 || lan_sel_ >= (int)hosts.size()) return;
  if (hosts[lan_sel_].proto != Net::PROTO_VERSION) {
    set_status("DIFFERENT GAME VERSION - UPDATE BOTH GAMES");
    return;
  }
  if (!lan_browse_.connect_host(lan_sel_)) {
    set_status("COULD NOT REACH THAT HOST");
    return;
  }
  lan_host_name_ = hosts[lan_sel_].name;
  lan_joining_ = true;
  code_entry_keyboard(false);
  floating_kb_up_ = false;
  screen_ = RoomJoining;
  join_wait_ms_ = 0;
}

// The JOINER's signal path died before the room answered. The host in
// this spot falls back to minting a manual invite — useful, visibly a
// different mode. A joiner has nothing it can do by itself: the old
// behavior (silently landing on the manual paste screen) read as a
// normal join step that never finishes (Glenn, wifi off: "the client
// still sits on a normal join screen"). Fail honestly instead — TRY
// AGAIN gives a fresh join screen, and a manual invite from the host
// can be pasted right there (see the CodeEntry clipboard handler).
void NetLobby::join_unreachable(const char *why) {
  NET_LOG("[lobby] join failed: %s\n", why);
  if (signal_) {
    signal_->close();
    delete signal_;
    signal_ = nullptr;
  }
  fail_headline_ = "COULD NOT REACH THE ROOM SERVER";
  set_status("CHECK YOUR INTERNET CONNECTION", 2 * STATUS_SHOW_MS);
  screen_ = LobbyFailed;
}

void NetLobby::cold_invite_failed(const char *headline) {
  NET_LOG("[lobby] cold invite failed: %s\n", headline);
  if (signal_) {
    signal_->close();
    delete signal_;
    signal_ = nullptr;
  }
  // The invite code is spent: keep the clipboard auto-join from walking
  // back into the same dead room on the next visit (mirrors the relay
  // error path). TRY AGAIN goes to the chooser, where a fresh code works.
  mark_room_dead(code_entry_);
  fail_headline_ = headline;
  set_status("TRY AGAIN OR HOST A NEW ROOM", 2 * STATUS_SHOW_MS);
  screen_ = LobbyFailed;
}

void NetLobby::start_paste() {
  if (screen_ != HostWaitAnswer && screen_ != JoinWaitOffer) return;
  if (paste_pending_) return;
  net_clipboard_read_start();  // inside the key gesture (web requirement)
  paste_pending_ = true;
}

void NetLobby::handle_paste(const std::string &blob) {
  std::string sdp;
  char kind = Net::decode_signal(blob, sdp);
  NET_LOG("[lobby] pasted %d chars, kind=%c, screen=%d\n",
         (int)blob.size(), kind ? kind : '?', (int)screen_);
  if (screen_ == JoinWaitOffer) {
    if (kind == 'O') {
      // Candidate-free offer: keeps the joiner's ICE idle (nothing to time
      // out on) until the host pastes the reply and starts the checks —
      // see Net::strip_ice_candidates.
      transport_->start_join(Net::strip_ice_candidates(sdp));
      screen_ = JoinGathering;
    } else if (kind == 'A') {
      set_status("THAT IS AN ANSWER - PASTE THE HOST'S OFFER");
    } else {
      set_status("CLIPBOARD HAS NO NEWTONIA CODE");
    }
  } else if (screen_ == HostWaitAnswer) {
    if (kind == 'A') {
      transport_->set_remote_answer(sdp);
      screen_ = WaitConnect;
      connect_wait_ms_ = 0;
      session_ = new NetSession(transport_, NetSession::HostRole);
      transport_ = nullptr;  // owned by the session now
    } else if (kind == 'O') {
      set_status("THAT IS AN OFFER - PASTE YOUR FRIEND'S ANSWER");
    } else {
      set_status("CLIPBOARD HAS NO NEWTONIA CODE");
    }
  }
}

void NetLobby::copy_local_description() {
  std::string sdp;
  if (session_ && session_->transport())
    sdp = session_->transport()->local_description();
  else if (transport_)
    sdp = transport_->local_description();
  if (sdp.empty()) return;
  std::string blob = Net::encode_signal(hosting_, sdp);
  net_clipboard_write(blob);
  NET_LOG("[lobby] copied %s code to clipboard (%d chars)\n",
         hosting_ ? "invite" : "reply", (int)blob.size());
  set_status("COPIED TO CLIPBOARD");
}

// Announce our identity to the signaling worker (NETPLAY.md V0/V1): the
// claimed platform + display name, plus the platform verification credential
// (Steam Web-API ticket, "" otherwise) for the worker to attest. Sent when a
// socket comes up (Room/Joined) — the worker verifies and broadcasts the
// result to the peer.
// Only a verified Xbox player is told who the other joiners are (the
// worker's rule, signal/src/worker.js answer_lookup), and only an Xbox
// console checks them, so nobody else looks anyone up.
bool NetLobby::room_lookups() const {
  return used_worker_ && net_local_identity().platform == NET_PLATFORM_XBOX;
}

void NetLobby::send_local_identity(bool late) {
  if (!signal_) return;
  if (!late && ident_test_delay_ms_ == 0) {
    const char *e = getenv("NEWTONIA_NET_TEST_IDENT_DELAY_MS");
    int ms = e ? atoi(e) : 0;
    if (ms > 0) {
      NET_LOG("[lobby] TEST_IDENT_DELAY: announcing in %d ms\n", ms);
      ident_test_delay_ms_ = ms;
      return;
    }
  }
  const NetIdentity &me = net_local_identity();
  std::string cred = net_local_verify_credential();
  // Arms tick's one late re-announce (each fresh socket re-arms it).
  identity_reannounce_ = !late && cred.empty() && net_has_verify_backend();
  signal_->send_identity(me.platform, me.name, cred);
}

// Consume the worker's `identity` broadcast describing the peer. Only a
// verified attestation is stored (promoted to ATTESTED and folded into the
// game at hand-off); an unverified broadcast leaves the peer role-labelled
// online. The name is re-sanitized locally, as every name-bearing path is.
void NetLobby::apply_peer_attestation(uint8_t platform, const std::string &name,
                                      bool verified, const std::string &key,
                                      const std::string &account) {
  if (!verified) return;
  attested_peer_.platform = platform;
  attested_peer_.platform_trust = NET_TRUST_ATTESTED;
  std::string clean = net_sanitize_name(name);
  attested_peer_.name = clean;
  attested_peer_.name_trust =
      clean.empty() ? NET_TRUST_ABSENT : NET_TRUST_ATTESTED;
  attested_peer_.ban_token = key;
  attested_peer_.platform_account = account;
  NET_LOG("net: identity attested name='%s' platform=%s(%u)\n",
          clean.c_str(), net_platform_label(platform), (unsigned)platform);
}

// Host: each seated relay joiner hears which OTHER relay joiners sit with
// it (MSG_ROOM_MEMBERS), re-sent whenever the seated jids change. LAN-door
// seats have no jid and no worker attestation, so there is nothing to name.
void NetLobby::host_send_room_members() {
  std::vector<std::string> jids;
  std::string sig;
  for (size_t i = 0; i < seated_.size(); i++) {
    if (seated_[i].jid.empty()) continue;
    jids.push_back(seated_[i].jid);
    sig += seated_[i].jid + ",";
  }
  if (sig == members_sent_) return;
  members_sent_ = sig;
  for (size_t i = 0; i < seated_.size(); i++) {
    const SeatedPeer &sp = seated_[i];
    if (sp.jid.empty() || !sp.session || !sp.session->transport()) continue;
    // seated_ is in seating order, so everyone after i joined after them.
    std::vector<std::string> others, newer;
    for (size_t k = 0; k < seated_.size(); k++) {
      if (k == i || seated_[k].jid.empty()) continue;
      others.push_back(seated_[k].jid);
      if (k > i) newer.push_back(seated_[k].jid);
    }
    std::vector<uint8_t> msg;
    Net::put_header(msg, Net::MSG_ROOM_MEMBERS, 1);  // from the host, seat 1
    Net::put_room_members(msg, others, newer);
    sp.session->transport()->send_reliable(&msg[0], msg.size());
  }
  NET_LOG("[lobby] room members sent: %u relay joiner(s) seated\n",
          (unsigned)jids.size());
}

// Drives the room-code flow: pushes our SDP into the room when ready and
// reacts to relay events. No-op in the manual fallback (signal_ == null).
// ---- B4b waiting room (PB-D6) --------------------------------------------

bool NetLobby::waiting_room() const {
  return hosting_ && net_seat_cap() > 2;
}

int NetLobby::next_free_seat() const {
  for (int s = 2; s <= net_seat_cap(); s++) {
    bool used = false;
    for (const SeatedPeer &sp : seated_)
      if (sp.seat == s) used = true;
    for (std::map<std::string, PendingJoiner>::const_iterator it =
             pending_.begin();
         it != pending_.end(); ++it)
      if (it->second.session && it->second.seat == s) used = true;
    if (!used) return s;
  }
  return 0;
}

// The waiting room's capacity, as the relay should enforce it: the seats
// next_free_seat() would still hand out. Pending joiners hold no seat
// until their handshake lands (they wait, as before), so the count only
// moves on seat/unseat — and the relay's own open-socket cap still bounds
// the crowd at the door. Re-sent after every Room frame: a reclaimed room
// forgets it (worker.js reclaim_host).
void NetLobby::host_report_seats() {
  if (!hosting_ || !signal_ || room_code_.empty() || !waiting_room() ||
      host_reclaiming_)
    return;  // a socket mid-reclaim would drop the report
  int free = 0;
  for (int s = 2; s <= net_seat_cap(); s++) {
    bool used = false;
    for (const SeatedPeer &sp : seated_)
      if (sp.seat == s) used = true;
    for (std::map<std::string, PendingJoiner>::const_iterator it =
             pending_.begin();
         it != pending_.end(); ++it)
      if (it->second.session && it->second.seat == s) used = true;
    if (!used) free++;
  }
  std::vector<std::string> jid_list;
  auto add_jid = [&](const std::string &j) {
    if (j.empty()) return;
    for (size_t i = 0; i < jid_list.size(); i++)
      if (jid_list[i] == j) return;
    jid_list.push_back(j);
  };
  for (const SeatedPeer &sp : seated_) add_jid(sp.jid);
  for (std::map<std::string, PendingJoiner>::const_iterator it =
           pending_.begin();
       it != pending_.end(); ++it)
    if (!it->second.lan && it->second.session && it->second.seat > 0)
      add_jid(it->first);
  std::string jids;
  for (size_t i = 0; i < jid_list.size(); i++) {
    if (i) jids += ",";
    jids += jid_list[i];
  }
  if (free == seats_reported_ && jids == seated_jids_reported_ &&
      seats_reported_ >= 0)
    return;
  seats_reported_ = free;
  seated_jids_reported_ = jids;
  NET_LOG("[lobby] seats free %d reported (jids '%s')\n", free, jids.c_str());
  signal_->send_seats(free, jids);
}

// The platform's Join (a console profile, Steam's Join Game) must not offer
// a room that would answer ROOM FULL: withdraw the advertisement while no
// seat is free — next_free_seat(), the answer host_report_seats gives the
// relay, counting handshakes that hold a seat — and put it back when one
// opens again (a pending handshake dropped, a seated pilot left or was
// kicked). Only the waiting room: a two-seat room hands off to the game
// the moment it fills, and the destructor clears it there.
void NetLobby::host_sync_joinable() {
  if (!hosting_ || !signal_ || room_code_.empty() || !waiting_room() ||
      host_reclaiming_ || handed_off_to_game_)
    return;  // no socket: the room is lost or mid-reclaim
  bool want = next_free_seat() != 0;
  if (want == joinable_advertised_) return;
  joinable_advertised_ = want;
  if (want) {
    Invites::set_joinable(room_code_);
    NET_LOG("[lobby] invite - room joinable again (a seat opened)\n");
  } else {
    Invites::clear_joinable();
    NET_LOG("[lobby] invite - room not joinable (no seat free)\n");
  }
}

void NetLobby::install_admit_check(NetSession *s, const std::string &jid) {
  if (!s) return;
  s->set_admit_check([this, jid](const NetIdentity &claimed) {
    NetIdentity att;
    if (!jid.empty()) {
      std::map<std::string, NetIdentity>::const_iterator at =
          jid_attested_.find(jid);
      if (at != jid_attested_.end()) att = at->second;
    }
    std::vector<std::string> seated_jids;
    for (size_t i = 0; i < seated_.size(); i++)
      if (!seated_[i].jid.empty()) seated_jids.push_back(seated_[i].jid);
    return NetLobby::admit_verdict(claimed, att, !jid.empty(), seated_jids);
  });
}

void NetLobby::drop_pending(const std::string &key, const char *why) {
  std::map<std::string, PendingJoiner>::iterator it = pending_.find(key);
  if (it == pending_.end()) return;
  NET_LOG("[lobby] waiting room: dropping joiner %s (%s)\n", key.c_str(), why);
  if (it->second.session) {
    delete it->second.session;  // closes + deletes the transport it owns
  } else if (it->second.transport) {
    it->second.transport->close();
    delete it->second.transport;
  }
  pending_.erase(it);
}

void NetLobby::replace_old_links(const std::string &proofs,
                                 const std::string &keep) {
  size_t at = 0;
  while (at < proofs.size()) {
    size_t end = proofs.find(' ', at);
    if (end == std::string::npos) end = proofs.size();
    const std::string proof = proofs.substr(at, end - at);
    at = end + 1;
    if (proof.empty()) continue;
    for (std::map<std::string, PendingJoiner>::iterator it = pending_.begin();
         it != pending_.end();) {
      if (it->first == keep || it->second.proof != proof) { ++it; continue; }
      std::string key = it->first;
      ++it;
      drop_pending(key, "replaced by its player's reconnect");
    }
    for (size_t i = 0; i < seated_.size();) {
      if (seated_[i].proof != proof) { i++; continue; }
      NET_LOG("[lobby] waiting room: seat %d is replaced by its player's"
              " reconnect (%s)\n", seated_[i].seat,
              seated_[i].answered ? "it had answered a ping"
                                  : "it never answered a ping");
      delete seated_[i].session;
      seated_.erase(seated_.begin() + i);
      host_sel_ = -1;  // the roster shifted under the highlight
      host_kick_armed_ = -1;
    }
  }
}

void NetLobby::teardown_waiting_room() {
  members_sent_.clear();
  while (!pending_.empty())
    drop_pending(pending_.begin()->first, "lobby teardown");
  for (SeatedPeer &sp : seated_) delete sp.session;
  seated_.clear();
  // Kicked sessions still draining their goodbye: the room is going away, so
  // their timer will never be serviced again (waiting_room_update stops at the
  // hand-off, and the destructor/reset paths don't tick at all). Close them
  // here rather than leaking the session and its PeerConnection — a kick
  // followed within the drain window by START GAME or a back-out is exactly
  // the case that reaches this.
  for (size_t ci = 0; ci < closing_.size(); ci++) delete closing_[ci].first;
  closing_.clear();
}

// Pump every mid-handshake joiner and watch the seated links: Ready seats
// a session (auto-starting once the room fills), a failure frees its seat
// for the next joiner. Runs from tick() beside the LAN door, not from
// pump_signal — a signal-less (LAN-only) waiting room still advances.
void NetLobby::waiting_room_update(int delta) {
  if (!waiting_room() || screen_ != RoomHost || handed_off_to_game_) return;
  // Touch manage view bookkeeping: an armed removal dies with the session
  // it named (the pilot left, or the kick just went through — never let
  // it transfer to whoever fills the seat next), and the view itself
  // closes when the last pilot is gone — a roster of nobody is just the
  // waiting screen with extra steps.
  if (manage_armed_session_) {
    bool still_seated = false;
    for (const SeatedPeer &sp : seated_)
      if (sp.session == manage_armed_session_) still_seated = true;
    if (!still_seated) manage_disarm();
  }
  if (host_manage_ && seated_.empty()) host_manage_ = false;
  // Kicked sessions draining: give the goodbye time on the wire, then
  // close. Serviced here because this runs every tick while the waiting
  // room is up, which is exactly when a lobby kick can happen.
  for (size_t ci = 0; ci < closing_.size();) {
    closing_[ci].second -= delta;
    if (closing_[ci].second <= 0) {
      delete closing_[ci].first;  // closes + deletes the transport
      closing_.erase(closing_.begin() + ci);
    } else {
      ci++;
    }
  }
  for (std::map<std::string, PendingJoiner>::iterator it = pending_.begin();
       it != pending_.end();) {
    PendingJoiner &pj = it->second;
    if (!pj.session) { ++it; continue; }
    pj.session->update(delta);
    NetSession::Phase p = pj.session->phase();
    if (p == NetSession::Ready) {
      // Ready now means ADMITTED: the ban list and the anonymous-players
      // policy are enforced inside the handshake (admit_verdict, installed
      // when the session forms), which is the only place that can tell a
      // refused pilot WHY — a closed transport reads as "could not connect"
      // — and the only place that can hold the WELCOME while the worker's
      // async attestation catches up. A refusal arrives below as Rejected.
      std::string cand_jid = pj.lan ? std::string() : it->first;
      SeatedPeer sp;
      sp.session = pj.session;
      sp.jid = cand_jid;
      sp.seat = pj.seat;
      sp.proof = pj.proof;
      if (!sp.jid.empty()) {
        std::map<std::string, NetIdentity>::const_iterator at =
            jid_attested_.find(sp.jid);
        if (at != jid_attested_.end()) sp.attested = at->second;
      }
      // The admit closure captured this lobby, and the session outlives it
      // (START GAME hands the seated sessions to GLGame). It is never
      // consulted past Handshaking, but don't leave a stale `this` on it.
      sp.session->set_admit_check(nullptr);
      // Everyone answers the heartbeat again before a full room may start
      // by itself (see the auto-start below).
      for (SeatedPeer &other : seated_) other.fresh = false;
      last_seating_ticks_ = SDL_GetTicks();
      seated_.push_back(sp);
      host_kick_armed_ = -1;  // a roster change disarms (see the drop path)
      NET_LOG("[lobby] waiting room: seat %d filled (%s)\n", sp.seat,
              it->first.c_str());
      char buf[48];
      snprintf(buf, sizeof(buf), "PLAYER %d JOINED", sp.seat);
      set_status(buf);
      pending_.erase(it++);
      continue;
    }
    if (p == NetSession::Rejected) {
      // Refused inside the handshake — the room's own policy (admit_verdict)
      // or a version mismatch. The REJECT carrying the reason is queued but
      // not flushed, and deleting the session here would take it with it,
      // leaving the peer to read the close as "could not connect" — the
      // misdiagnosis this gate exists to end. Hand it the same short drain a
      // kick gets (see host_kick_selected).
      uint8_t why = pj.session->reject_reason();
      if (why == NetSession::RejectBanned)
        set_status("REMOVED PLAYER TRIED TO REJOIN");
      else if (why == NetSession::RejectAnonymous)
        set_status("ANONYMOUS PLAYERS ARE BLOCKED");
      else if (why == NetSession::RejectNotAllowed)
        set_status("A PLAYER COULD NOT JOIN");
      NET_LOG("[lobby] waiting room: refused joiner %s for seat %d (reason %u)\n",
              it->first.c_str(), pj.seat, (unsigned)why);
      closing_.push_back(std::make_pair(pj.session, 600));
      pending_.erase(it++);
      continue;
    }
    if (p == NetSession::Failed ||
        (pj.session->transport() && pj.session->transport()->failed())) {
      std::string key = it->first;
      ++it;
      drop_pending(key, "handshake failed");
      continue;
    }
    ++it;
  }
  // A seated link dying before START frees the seat. No grace machinery
  // here — pre-start there is nothing to park; the joiner just re-joins.
  host_poll_seated(delta);
  for (size_t i = 0; i < seated_.size();) {
    NetTransport *t = seated_[i].session->transport();
    const bool silent = seated_[i].answered &&
                        seated_[i].silent_ms >= LOBBY_SILENT_MS;
    if ((t && t->failed()) || seated_[i].said_bye || silent) {
      char buf[48];
      snprintf(buf, sizeof(buf), "PLAYER %d LEFT", seated_[i].seat);
      set_status(buf);
      if (seated_[i].said_bye)
        NET_LOG("[lobby] waiting room: seat %d left pre-start\n",
                seated_[i].seat);
      else if (silent && !(t && t->failed()))
        NET_LOG("[lobby] waiting room: seat %d stopped answering pre-start"
                " (%d ms)\n", seated_[i].seat, seated_[i].silent_ms);
      else
        NET_LOG("[lobby] waiting room: seat %d link died pre-start\n",
                seated_[i].seat);
      delete seated_[i].session;
      seated_.erase(seated_.begin() + i);
      // The roster just shifted under the highlight: a selection (and
      // especially an ARMED kick) that stayed put would now point at a
      // different player. Drop back to the resting state.
      host_sel_ = -1;
      host_kick_armed_ = -1;
    } else {
      i++;
    }
  }
  host_send_room_members();
  // Full house: nothing left to wait for.
  // e2e hook (lobby_joiner_reconnect.sh B): a full room that stays a
  // waiting room, which play can only reach for a moment.
  static bool no_auto_start =
      test_env_int("NEWTONIA_NET_TEST_LOBBY_NO_AUTOSTART", 0) != 0;
  // Only once every seated joiner has answered the heartbeat SINCE the
  // last seat was filled. A joiner that lost us and joined again gets a
  // new seat while its old one may still look live here (it never
  // answered a ping, so its silence is not being counted, or we were
  // suspended and have not counted far enough yet), and a room that
  // ghost fills must not start a game by itself (PR #661 review). A dead
  // seat never answers, so the room waits until that seat is freed. The
  // start is a second or so later than it was, and a joiner too old to
  // answer pings leaves it to the host's START GAME.
  bool all_fresh = true;
  for (const SeatedPeer &sp : seated_)
    if (!sp.fresh) all_fresh = false;
  if ((int)seated_.size() + 1 >= net_seat_cap() && all_fresh && !no_auto_start)
    waiting_room_start();
}

// The waiting-room twin of the WaitConnect hand-off: every seated session
// moves into ONE GLGame, each peer's jid + attestation riding in its
// NetSeated entry instead of the front-peer setters. Joiners still
// mid-handshake are dropped — the room stays open, and until B5's
// per-seat rejoin lands their side fails on its own timeout.
// Remove the highlighted seated peer (FOURPLAYER.md O3, lobby half). Tell
// them first — a peer that only saw its transport close would come back
// through the ordinary join path — then drop the session and free the
// seat, which next_free_seat() re-offers to the next arrival.
//
// KICK and BAN are two actions (left/right on the row): a kick clears a
// wedged or unwanted peer out and lets them join again with the room code,
// a ban also refuses their next handshake. See GLGame::net_kick_peer, the
// mid-game twin.
// Can the seated peer on this row be BANNED, or only kicked? Only a
// worker-attested name makes a ban durable (net_identity_bannable) — the
// waiting room's twin of GLGame::roster_row_can_ban. The attestation is
// whatever was captured for this seat, falling back to the live session's
// folded identity for a peer attested after it sat down.
// ---- waiting-room row geometry (see net_lobby.h) ----
// Peers, then START (only with someone seated), then the policy row. One
// definition feeds the draw, the ladder and the tap hit-test.
bool NetLobby::host_invite_offered() const {
  // The platform's picker invites into the room it was told about
  // (set_joinable on the room code), so only once the room exists, and only
  // while a seat is free to fill: next_free_seat(), the same answer the
  // relay hears (host_report_seats), counting handshakes that hold a seat
  // and the room's effective cap, so an invite never lands on ROOM FULL.
  return !is_touch_mode() && !room_code_.empty() && next_free_seat() != 0 &&
         Invites::send_available();
}
int NetLobby::host_invite_row() const {
  if (!host_invite_offered()) return -1;
  return (int)seated_.size() + (seated_.empty() ? 0 : 1);
}
int NetLobby::host_row_count() const {
  return (int)seated_.size() + (seated_.empty() ? 0 : 1) +
         (host_invite_offered() ? 1 : 0) + 2;
}
int NetLobby::host_start_row() const {
  return seated_.empty() ? -1 : (int)seated_.size();
}
int NetLobby::host_anon_row() const { return host_row_count() - 2; }
int NetLobby::host_exit_row() const { return host_row_count() - 1; }

NetLobby::HostRow NetLobby::host_row_kind(int row) const {
  if (row < (int)seated_.size()) return HostRowPeer;
  if (row == host_start_row()) return HostRowStart;
  if (row == host_invite_row()) return HostRowInvite;
  if (row == host_anon_row()) return HostRowAnon;
  return HostRowExit;
}

// The selection in drawn order. host_sel_ is the peer index (-1 off the
// peers), and host_anon_sel_ picks between the two trailing rows.
int NetLobby::host_row_selected() const {
  if (host_sel_ >= 0 && host_sel_ < (int)seated_.size()) return host_sel_;
  if (host_tail_sel_ == 3 && host_invite_row() >= 0) return host_invite_row();
  if (host_tail_sel_ == 1 || host_tail_sel_ == 2) {
    int row = host_anon_row() + host_tail_sel_ - 1;
    return row < host_row_count() ? row : host_row_count() - 1;
  }
  // The resting row: START with someone seated, else INVITE FRIENDS where
  // offered (an empty room is exactly when to invite), else the policy row.
  if (host_start_row() >= 0) return host_start_row();
  return host_invite_row() >= 0 ? host_invite_row() : host_anon_row();
}

void NetLobby::host_row_select(int row) {
  if (row < 0) row = 0;
  if (row >= host_row_count()) row = host_row_count() - 1;
  HostRow kind = host_row_kind(row);
  host_sel_ = kind == HostRowPeer ? row : -1;
  // 0 = START (the resting row), 1 = the policy row, 2 = the exit band,
  // 3 = INVITE FRIENDS.
  host_tail_sel_ = kind == HostRowAnon ? 1
                 : kind == HostRowExit ? 2
                 : kind == HostRowInvite ? 3 : 0;
  host_kick_armed_ = -1;  // moving off a row disarms it
  host_ban_ = false;      // ...and the next row opens on the softer action
  // ...which is the profile where the row has one: a confirm there shows a
  // card instead of arming a removal.
  host_profile_ = kind == HostRowPeer && host_row_can_profile(row);
}

NetIdentity NetLobby::host_row_profile_identity(int row) const {
  if (row < 0 || row >= (int)seated_.size()) return NetIdentity();
  const SeatedPeer &sp = seated_[row];
  if (sp.attested.attested() || sp.jid.empty()) return sp.attested;
  std::map<std::string, NetIdentity>::const_iterator it =
      jid_attested_.find(sp.jid);
  return it != jid_attested_.end() ? it->second : sp.attested;
}

bool NetLobby::host_row_can_profile(int row) const {
  if (row < 0 || row >= (int)seated_.size() || is_touch_mode()) return false;
  return net_peer_profile_available(host_row_profile_identity(row));
}

NetIdentity NetLobby::joiner_host_identity() const {
  NetIdentity host_id;
  if (session_) host_id = session_->peer_identity();  // claimed (WELCOME)
  net_apply_attested(host_id, attested_peer_);        // worker overlay
  return host_id;
}

bool NetLobby::joiner_profile_offered() const {
  return !hosting_ && screen_ == Connected && session_ && !is_touch_mode() &&
         net_peer_profile_available(joiner_host_identity());
}

bool NetLobby::host_row_can_ban(int row) const {
  if (row < 0 || row >= (int)seated_.size()) return false;
  const SeatedPeer &sp = seated_[row];
  if (net_identity_bannable(sp.attested)) return true;
  // Late attestation, same fallback the row's NAME uses: sp.attested is the
  // seating-time capture, and the worker's verdict often lands after the
  // handshake. Deliberately NOT the session's peer_identity() — that is the
  // peer's own HELLO claim, which is exactly what a ban must not key on.
  if (sp.jid.empty()) return false;
  std::map<std::string, NetIdentity>::const_iterator it =
      jid_attested_.find(sp.jid);
  return it != jid_attested_.end() && net_identity_bannable(it->second);
}

// The name a seated peer's row may render: the attested capture, else the
// live jid_attested_ entry (the worker's verdict often lands after the
// seating), else — LAN door only, the per-peer offline carve-out — the
// HELLO claim. Empty = the role label stands alone. One definition for
// the desktop rows and the touch manage view.
std::string NetLobby::seated_display_name(const SeatedPeer &sp) const {
  // The platform's own name for the account the worker verified comes
  // first, where this device's platform has one (net_policy.h
  // net_peer_platform_name): net_identity_name_or asks it, for the capture
  // and then for the live entry.
  std::string name = net_identity_name_or(sp.attested, "", NET_ID_ONLINE);
  if (name.empty() && !sp.jid.empty()) {
    std::map<std::string, NetIdentity>::const_iterator it =
        jid_attested_.find(sp.jid);
    if (it != jid_attested_.end())
      name = net_identity_name_or(it->second, "", NET_ID_ONLINE);
  }
  if (name.empty() && sp.jid.empty() && sp.session) {
    name = net_identity_name_or(sp.session->peer_identity(), "",
                                NET_ID_OFFLINE);
  }
  return name;
}

// Two-state policy: flip, log (nseat_anon.sh greps the line), persist —
// a hosting policy should outlive the session. Every input path lands
// here so the sites can't drift on the bookkeeping.
void NetLobby::toggle_allow_anonymous() {
  g_prefs.allow_anonymous = !g_prefs.allow_anonymous;
  NET_LOG("[lobby] allow anonymous players: %s\n",
          g_prefs.allow_anonymous ? "YES" : "NO");
  save_preferences();
  // The LAN door tracks the policy live: the flip to NO is closed by
  // lan_host_update's per-tick gate (structural — see there), and the
  // flip back to YES re-opens it here for the next couch joiner.
  if (g_prefs.allow_anonymous) lan_door_start();
}

void NetLobby::host_kick_selected(bool ban) {
  if (host_sel_ < 0 || host_sel_ >= (int)seated_.size()) return;
  NET_LOG("[lobby] waiting room: %s seat %d\n", ban ? "banning" : "kicking",
          seated_[host_sel_].seat);
  remove_seated(host_sel_, ban, Net::EV_KICKED);
  host_kick_armed_ = -1;
  host_ban_ = false;
  host_profile_ = false;
  host_sel_ = -1;  // back to the resting state: confirm means START again
  set_status(ban ? "PLAYER BANNED" : "PLAYER REMOVED");
}

// How long a turn-away ask waits for its sender's attestation: well past
// the asker's own wait, which is what bounds it.
static const int TURN_AWAY_HOLD_MS = 10000;

// Seated players' messages before the game starts: only the ask to turn a
// newer player away (MSG_MEMBER_REFUSED) means anything here — a client
// sends nothing else until it has the game's first snapshot.
void NetLobby::host_poll_seated(int delta) {
  for (size_t i = 0; i < seated_.size(); i++) {
    NetTransport *t = seated_[i].session ? seated_[i].session->transport()
                                         : nullptr;
    if (!t) continue;
    SeatedPeer &by = seated_[i];
    std::vector<unsigned char> msg;
    int polled = 0;
    while (polled++ < 16 && t->poll(msg)) {
      Net::Reader r(msg.empty() ? nullptr : &msg[0], msg.size());
      Net::Header h;
      if (!Net::read_header(r, h)) continue;
      if (h.msg_type == Net::MSG_EVENT) {
        if (r.u8() == Net::EV_BYE) by.said_bye = true;
        continue;
      }
      if (h.msg_type == Net::MSG_PONG) {
        by.answered = true;
        // Fresh only for a ping sent AFTER the last seat was filled: a
        // reply still on its way to an older ping says nothing about
        // who is here now (the pong echoes the ping's SDL-ticks stamp).
        uint32_t stamp = r.u32();
        if (r.ok && (int32_t)(stamp - last_seating_ticks_) > 0)
          by.fresh = true;
        by.silent_ms = 0;
        continue;
      }
      if (h.msg_type != Net::MSG_MEMBER_REFUSED) continue;
      std::string jid;
      if (!Net::read_member_refused(r, jid)) continue;
      bool dup = false;
      for (size_t k = 0; k < by.held_refusals.size(); k++)
        if (by.held_refusals[k] == jid) dup = true;
      if (dup || by.held_refusals.size() >= 4) continue;
      if (by.held_refusals.empty()) by.held_refusals_ms = 0;
      by.held_refusals.push_back(jid);
    }
    // Heartbeat: ping on the unreliable channel (a stalled reliable queue
    // must not read as silence), and count the quiet since the last PONG.
    by.ping_ms += delta;
    if (by.ping_ms >= LOBBY_PING_MS) {
      by.ping_ms = 0;
      std::vector<uint8_t> p;
      Net::put_header(p, Net::MSG_PING, 1);  // from the host, seat 1
      Net::put_u32(p, (uint32_t)SDL_GetTicks());
      t->send_unreliable(&p[0], p.size());
    }
    if (by.answered)
      by.silent_ms += delta < LOBBY_SILENCE_STEP_MS
                          ? (delta > 0 ? delta : 0)
                          : LOBBY_SILENCE_STEP_MS;
    if (by.held_refusals.empty()) continue;
    // Only from an accountable player, and only about someone seated after
    // them: whoever was here first stays. The worker's attestation travels
    // the signalling socket and can land after the ask, which the asker
    // sends once, so an ask from a player not yet attested is held.
    NetIdentity by_att = by.attested;
    if (by_att.platform_trust != NET_TRUST_ATTESTED && !by.jid.empty()) {
      std::map<std::string, NetIdentity>::const_iterator at =
          jid_attested_.find(by.jid);
      if (at != jid_attested_.end()) by_att = at->second;
    }
    if (by_att.platform_trust != NET_TRUST_ATTESTED) {
      by.held_refusals_ms += delta;
      if (by.held_refusals_ms > TURN_AWAY_HOLD_MS) {
        NET_LOG("[lobby] waiting room: dropping a turn-away from a player"
                " who never verified\n");
        by.held_refusals.clear();
      }
      continue;
    }
    std::vector<std::string> held;
    held.swap(by.held_refusals);
    const std::string by_jid = by.jid;
    for (size_t h = 0; h < held.size(); h++) {
      for (size_t k = i + 1; k < seated_.size(); k++) {
        if (seated_[k].jid != held[h]) continue;
        NET_LOG("[lobby] waiting room: turning away seat %d (someone here"
                " can't play with them)\n", seated_[k].seat);
        remove_seated(k, false, Net::EV_ROOM_REFUSED, by_jid);
        host_sel_ = -1;
        host_kick_armed_ = -1;
        host_ban_ = false;
        host_profile_ = false;
        set_status("A PLAYER COULD NOT JOIN");
        break;
      }
    }
  }
}

void NetLobby::remove_seated(size_t idx, bool ban, uint8_t event,
                             const std::string &refused_by) {
  SeatedPeer &sp = seated_[idx];
  // Read the identity BEFORE the session is deleted below — the ban needs
  // it, and peer_identity() through a freed session is a use-after-free.
  NetIdentity who = sp.session ? sp.session->peer_identity() : NetIdentity();
  if (who.name.empty() && !sp.attested.name.empty()) who = sp.attested;
  // The ATTESTED identity carries the account token the ban must key on
  // (the claim never does): the seat's capture, else the live jid entry —
  // the worker's verdict often lands after the seating, and it must be
  // read BEFORE the erase below drops it.
  NetIdentity att = sp.attested;
  if (att.ban_token.empty() && !sp.jid.empty()) {
    std::map<std::string, NetIdentity>::const_iterator it =
        jid_attested_.find(sp.jid);
    if (it != jid_attested_.end()) att = it->second;
  }
  if (sp.session) {
    std::vector<uint8_t> msg;
    Net::put_header(msg, Net::MSG_EVENT, 1);  // from the host, seat 1
    Net::put_u8(msg, event);
    Net::put_u32(msg, 0);
    sp.session->transport()->send_reliable(&msg[0], msg.size());
    // Do NOT delete it here: NetSession::update() is a no-op once Ready,
    // so there is no way to pump, and destroying the transport on the
    // next statement can take the queued goodbye with it. Hand it to the
    // drain, which closes it a few hundred ms later.
    closing_.push_back(std::make_pair(sp.session, 600));
    sp.session = nullptr;
  }
  // The jid keeps no reservation once the peer is gone: drop its
  // attestation too, or a DIFFERENT arrival on a recycled row could
  // inherit the kicked player's verified name.
  if (!sp.jid.empty()) jid_attested_.erase(sp.jid);
  // Ban only: bar them for the rest of this room's life — the room code is
  // the only thing stopping them otherwise, and they already have it. Both
  // identities are recorded (ban_identity no-ops on a keyless one): the
  // claim-merged `who` keeps the legacy name key, the attested `att`
  // carries the account token a rename can't shake (GLGame::net_kick_peer
  // records the same spread).
  if (ban) {
    ban_identity(who);
    ban_identity(att);
  }
  // Turned away by another player: refused at the door while they stay.
  if (!refused_by.empty()) {
    refuse_identity(who, refused_by);
    refuse_identity(att, refused_by);
  }
  seated_.erase(seated_.begin() + idx);
}

void NetLobby::waiting_room_start() {
  if (seated_.empty() || handed_off_to_game_) return;
  while (!pending_.empty())
    drop_pending(pending_.begin()->first, "game starting");
  std::vector<GLGame::NetSeated> peers;
  for (SeatedPeer &sp : seated_) {
    GLGame::NetSeated ns;
    ns.session = sp.session;
    ns.jid = sp.jid;
    // Turn-away asks still waiting on this peer's attestation carry over:
    // the asker sends each once.
    ns.held_refusals = sp.held_refusals;
    ns.held_refusals_ms = sp.held_refusals_ms;
    // Late attestation upgrades the seating-time capture; the capture
    // covers a peer whose signal socket dropped after seating.
    ns.attested = sp.attested;
    if (!sp.jid.empty()) {
      std::map<std::string, NetIdentity>::const_iterator it =
          jid_attested_.find(sp.jid);
      if (it != jid_attested_.end()) ns.attested = it->second;
    }
    peers.push_back(ns);
  }
  seated_.clear();  // the sessions are the game's now
  NET_LOG("[lobby] waiting room: starting with %d peer(s)\n",
          (int)peers.size());
  GLGame *game = new GLGame(peers, PAD_NONE);
  game->net_set_worker_session(used_worker_);
  game->net_lan_beacon_name_ = lan_beacon_name_;
  if (signal_) {
    game->net_adopt_signal(signal_, room_code_, ice_servers_, room_token_,
                           host_reclaim_ms_ > 0);
    signal_ = nullptr;
  }
  handed_off_to_game_ = true;  // credential lifetime moves to the game
  request_state_change(game);
}

void NetLobby::pump_signal(int delta) {
  if (!signal_) return;
  host_reclaim_tick(delta);

  // Host: the offer goes to the room the moment gathering yields it; the
  // worker replays it to a joiner arriving later.
  // Nothing goes out while a reclaim is under way: the socket is dead, and
  // a send would mark the offer/candidates delivered when they were lost.
  // They go out on the reclaimed socket instead.
  if (hosting_ && !offer_sent_ && !room_code_.empty() && transport_ &&
      !host_reclaiming_ && transport_->local_description_ready()) {
    signal_->send_offer(transport_->local_description());
    offer_sent_ = true;
    NET_LOG("[lobby] offer sent to room %s\n", room_code_.c_str());
  }

  // Waiting room (B4b): each pending joiner's offer goes out ADDRESSED the
  // moment its own gathering yields it (PB-D5 {t:"offer", to}) — the
  // worker stores it per-jid and never routes it to anyone else.
  if (waiting_room() && !room_code_.empty() && !host_reclaiming_) {
    for (std::map<std::string, PendingJoiner>::iterator it = pending_.begin();
         it != pending_.end(); ++it) {
      PendingJoiner &pj = it->second;
      if (!pj.lan && !pj.offer_sent && pj.transport &&
          pj.transport->local_description_ready()) {
        signal_->send_offer(pj.transport->local_description(), it->first);
        pj.offer_sent = true;
        NET_LOG("[lobby] offer sent to joiner %s\n", it->first.c_str());
        if (test_drop_after_offer_ms_ == 0)
          test_drop_after_offer_ms_ = test_env_int(
              "NEWTONIA_NET_TEST_LOBBY_DROP_AFTER_OFFER_MS", -1);
      }
    }
  }
  // e2e hook (lobby_reclaim.sh A3): the socket dies after an offer went
  // out, so the joiner's answer is sent into the gap and lost.
  if (test_drop_after_offer_ms_ > 0 && !host_reclaiming_) {
    test_drop_after_offer_ms_ -= delta;
    if (test_drop_after_offer_ms_ <= 0) {
      test_drop_after_offer_ms_ = -1;
      NET_LOG("[lobby] TEST dropping the relay socket after the offer\n");
      signal_->close();
      schedule_host_reclaim("test drop after offer", host_reclaim_first_ms());
      return;
    }
  }

  // Joiner: answer ready -> push it and start waiting on the transport.
  // (The relay_retry e2e's mode 2 holds the first attempt's answer back,
  // so its no-relay failure is found before any session exists.)
  bool hold_answer = test_relay_fail_once() == 2 && !relay_retry_used_;
  // e2e hook (lobby_reclaim.sh A3): hold the FIRST answer back so it lands
  // inside the host's reclaim gap; the join again after host-back answers
  // at once.
  if (!hosting_ && !answer_sent_ && transport_ &&
      transport_->local_description_ready() && test_answer_delay_ms_ != -1) {
    if (test_answer_delay_ms_ == 0)
      test_answer_delay_ms_ =
          test_env_int("NEWTONIA_NET_TEST_JOIN_ANSWER_DELAY_MS", -1);
    if (test_answer_delay_ms_ > 0) {
      test_answer_delay_ms_ -= delta;
      if (test_answer_delay_ms_ <= 0) test_answer_delay_ms_ = -1;
      else hold_answer = true;
    }
  }
  if (!hosting_ && !answer_sent_ && screen_ == RoomJoining && transport_ &&
      !hold_answer && transport_->local_description_ready()) {
    // A waiting-room reconnect names the links it had to this room, so
    // the host drops what they still hold BEFORE it seats this one: the
    // old seat may never be freed otherwise (it never answered a ping),
    // and a full room would have no seat to offer.
    std::string answer = transport_->local_description();
    // e2e hook: say nothing, as a build older than the line does.
    static bool no_replaces =
        test_env_int("NEWTONIA_NET_TEST_NO_SEAT_REPLACES", 0) != 0;
    if (seat_reconnect_ && !old_proofs_.empty() && !no_replaces) {
      if (!answer.empty() && answer[answer.size() - 1] != '\n')
        answer += "\r\n";
      answer += kReplacesAttr;
      for (size_t k = 0; k < old_proofs_.size(); k++)
        answer += (k ? " " : "") + old_proofs_[k];
      answer += "\r\n";
      NET_LOG("[lobby] answer names %u earlier link(s) to replace\n",
              (unsigned)old_proofs_.size());
    }
    signal_->send_answer(answer);
    std::string proof = sdp_ice_pwd(transport_->local_description());
    if (!proof.empty()) {
      old_proofs_.push_back(proof);
      if (old_proofs_.size() > 6) old_proofs_.erase(old_proofs_.begin());
    }
    answer_sent_ = true;
    NET_LOG("[lobby] answer sent to room %s\n", room_code_.c_str());
    // E2e hook (FOURPLAYER.md O4): die HERE, with the answer on the wire
    // and ICE going nowhere, which is the exact shape of a rejoin that
    // half-establishes and flaps. The host builds its adoption session
    // from the answer and is then left holding a corpse. `_Exit` and not
    // exit(): running the destructors would send a courteous BYE, and a
    // peer that says goodbye is not the case under test. Set by
    // test/e2e/nseat_rejoin_flap.sh on one instance; no shipped build
    // sets it.
    if (SDL_getenv("NEWTONIA_NET_TEST_FLAP")) {
      NET_LOG("[lobby] TEST_FLAP: dying with the answer sent\n");
      std::fflush(nullptr);
      std::_Exit(0);
    }
    session_ = new NetSession(transport_, NetSession::ClientRole);
    transport_ = nullptr;
    connect_wait_ms_ = 0;
    screen_ = WaitConnect;
  }

  NetSignal::Event ev;
  while (signal_->poll(ev)) {
    switch (ev.kind) {
      case NetSignal::Event::Ice:
        ice_servers_.push_back(ev.text);
        break;
      case NetSignal::Event::LookReady:  // lookup sockets only (lookup_)
      case NetSignal::Event::Looked:
        break;
      case NetSignal::Event::Cand: {
        // Trickle ICE: feed the peer's candidate into whichever transport
        // is live (the lobby's own, or the session's after hand-off).
        // Waiting room: the frame's `from` stamp picks the joiner's own
        // pending transport/session (a seated one still trickles too).
        NetTransport *t = nullptr;
        if (waiting_room() && !ev.peer.empty()) {
          std::map<std::string, PendingJoiner>::iterator pit =
              pending_.find(ev.peer);
          if (pit != pending_.end())
            t = pit->second.transport
                    ? pit->second.transport
                    : (pit->second.session ? pit->second.session->transport()
                                           : nullptr);
          if (!t)
            for (SeatedPeer &sp : seated_)
              if (sp.jid == ev.peer) t = sp.session->transport();
        }
        if (!t)
          t = transport_ ? transport_
                         : (session_ ? session_->transport() : nullptr);
        NET_LOG("[lobby] cand in (%s): %s\n", t ? "applied" : "DROPPED",
               ev.text.substr(0, 40).c_str());
        if (t) t->add_remote_candidate(ev.text2, ev.text);
        break;
      }
      case NetSignal::Event::Room:
        if (host_reclaiming_ && hosting_ && ev.text == room_code_) {
          // Our own room, reclaimed on a fresh socket. The code, clipboard
          // link, invite and transports all still stand; what the worker
          // forgot is ours to resend: identity (re-attest), the seat count,
          // and a classic pair's still-unanswered offer (reclaim_host drops
          // the stored one with the old socket). A waiting room's per-jid
          // offers went out live and aren't stored, and the joiners who
          // knocked while we were gone arrive as PeerWaiting next.
          host_reclaiming_ = false;
          host_reclaim_ms_ = 0;
          if (!ev.text2.empty()) room_token_ = ev.text2;
          seats_reported_ = -1;
          seated_jids_reported_.clear();
          send_local_identity();
          if (!waiting_room() && transport_ && !session_) offer_sent_ = false;
          status_ms_ = 0;  // drop any RECONNECTING line
          NET_LOG("[lobby] room %s reclaimed (%d turn servers)\n",
                  room_code_.c_str(), (int)ice_servers_.size());
          // The platform may have dropped the room's listing while we were
          // offline (seen on a console: the friend picker then had nothing
          // to invite to). Name the room again so the backend re-lists it.
          if (joinable_advertised_) {
            Invites::set_joinable(room_code_);
            NET_LOG("[lobby] invite - room re-advertised after the reclaim\n");
          }
          break;
        }
        room_code_ = ev.text;
        seats_reported_ = -1;    // a (re)claimed room has no seat count yet
        seated_jids_reported_.clear();
        room_token_ = ev.text2;  // reclaim proof, handed to the game
        used_worker_ = true;     // a worker is in the session (ONLINE-strict)
        send_local_identity();   // announce ourselves for the worker to attest
        s_last_hosted_code = room_code_;  // never auto-join our own room
        // Persist it too: a killed-and-relaunched app loses the static, and
        // its own code is still on the clipboard — the auto-join would walk
        // the ex-host straight into its own dead room.
        g_prefs.last_hosted_code = room_code_;
        save_preferences();
        // Copy the universal join link, not the bare code: on desktop/Steam
        // there is no OS share sheet, so the clipboard IS the host's only
        // way to hand a friend something clickable. The joiner's clipboard
        // auto-join (room_code_from_clip) still extracts the code from it,
        // and the zombie-room guards below compare that extracted code.
        net_clipboard_write(net_join_url(room_code_));
        // Advertise the room to the platform invite system (Steam "Join
        // Game" etc.). Cleared in the destructor once the slot fills or the
        // host leaves. The platform only ferries this code — the connection
        // still runs over signaling + WebRTC.
        Invites::set_joinable(room_code_);
        joinable_advertised_ = true;
        NET_LOG("[lobby] room %s (%d turn servers)\n", room_code_.c_str(),
               (int)ice_servers_.size());
        if (waiting_room()) {
          // Per-jid offers only (PB-D5): a legacy unaddressed offer would
          // pair whichever joiner the worker considers oldest, so the
          // waiting room mints one transport per PeerJoin instead. The
          // availability-probe transport from confirm() is surplus here.
          if (transport_) {
            transport_->close();
            delete transport_;
            transport_ = nullptr;
          }
        } else if (transport_) {
          transport_->set_ice_servers(ice_servers_);
          transport_->start_host();  // deferred from confirm()
        }
        break;
      case NetSignal::Event::Joined:
        room_code_ = code_entry_;  // acked — also disarms the timeout below
        NET_LOG("[lobby] the relay took the join (room %s)\n",
                room_code_.c_str());
        if (!ev.text2.empty()) rejoin_token_ = ev.text2;
        // Each knock is answered with a new token for the seat: the kept
        // one follows, for a reconnect under way (the automatic one, or
        // the waiting room's) and for a typed return to the same room.
        if ((rejoin_mode_ && !cold_invite_ && !lan_rejoin_) ||
            code_entry_ == s_dropped_code)
          keep_dropped_seat(code_entry_, rejoin_token_);
        used_worker_ = true;       // a worker is in the session (ONLINE-strict)
        members_.clear();          // the worker re-describes this room's joiners
        send_local_identity();     // announce ourselves for the worker to attest
        set_status("ROOM FOUND - WAITING FOR THE HOST");
        break;
      case NetSignal::Event::Identity:
        // Worker peer attestation (NETPLAY.md V0), scoped for the
        // multi-join worker (B3): a JOINER consumes only the host's
        // attestation (its own — replayed on a rejoin — or another
        // joiner's must not overwrite the host's badge); a HOST keys
        // stamped joiner attestations by jid and folds only the paired
        // one (selected when its answer is adopted below). Legacy frames
        // (no role/from — the pre-multi-join worker, which only ever
        // relays the paired peer's) fold directly.
        if (!hosting_) {
          if (ev.text2 == "host" || ev.text2.empty())
            apply_peer_attestation(ev.platform, ev.text, ev.verified, ev.key,
                                   ev.account);
          else if (ev.text2 == "joiner" && !ev.peer.empty())
            members_.note_identity(ev.peer, ev.platform, ev.text,
                                   ev.verified, ev.key, ev.account);
        } else if (ev.peer.empty()) {
          apply_peer_attestation(ev.platform, ev.text, ev.verified, ev.key,
                                 ev.account);
        } else if (ev.verified) {
          NetIdentity att;
          att.platform = ev.platform;
          att.platform_trust = NET_TRUST_ATTESTED;
          att.name = net_sanitize_name(ev.text);
          att.name_trust =
              att.name.empty() ? NET_TRUST_ABSENT : NET_TRUST_ATTESTED;
          att.ban_token = ev.key;
          att.platform_account = ev.account;
          jid_attested_[ev.peer] = att;
          // Greppable, and not just for tests: attestation now decides
          // whether the roster offers BAN at all, so "why is there no BAN
          // on that row" has to be answerable from a log.
          NET_LOG("net: identity attested (joiner %s) name='%s' platform=%s(%u)\n",
                  ev.peer.c_str(), att.name.c_str(),
                  net_platform_label(att.platform), (unsigned)att.platform);
          if (ev.peer == paired_jid_)
            apply_peer_attestation(ev.platform, ev.text, ev.verified, ev.key,
                                   ev.account);
          // The verdict can outrun the ban: with ALLOW ANONYMOUS on, a
          // banned account that reconnects fast is SEATED before its
          // attestation (and the token bans key on) lands. The late
          // attestation is where the room first knows who answered, so
          // sweep it: a seated pilot whose fresh attestation matches the
          // ban list is removed through the ordinary kick path (already
          // banned — the removal is enforcement, not a second sentence).
          for (size_t i = 0; i < seated_.size(); i++) {
            if (seated_[i].jid != ev.peer) continue;
            seated_[i].attested = att;  // keep the seat's copy current
            if (identity_banned(att) && !handed_off_to_game_) {
              NET_LOG("[lobby] banned pilot attested after seating - "
                      "removing seat %d\n", seated_[i].seat);
              // The manage view's own kick spelling; the cursor rests
              // afterwards (indices shifted under it — a roster change
              // resets the selection anyway).
              host_sel_ = (int)i;
              host_kick_selected(true);
              host_sel_ = -1;
            }
            break;
          }
        }
        break;
      case NetSignal::Event::HostBack:
        // rejoin_after_host_back deletes signal_ when it acts: stop polling.
        if (rejoin_after_host_back()) return;
        break;
      case NetSignal::Event::PeerWaiting:
        // A joiner who knocked while our socket was down (worker.js
        // reclaim_host replays them). Only the waiting room mints per-jid
        // offers; a classic pair's re-sent offer reaches them anyway.
        if (!waiting_room() || ev.peer.empty()) break;
        NET_LOG("[lobby] waiting room: %s was waiting during the reclaim\n",
                ev.peer.c_str());
        // fall through: the same as a fresh arrival (known jids are skipped)
      case NetSignal::Event::PeerJoin:
        if (waiting_room() && !ev.peer.empty()) {
          // One transport per joiner, offer addressed to its jid (an SDP
          // is single-use). No free seat = no offer: the worker admits
          // them and they wait for one to open (worker.js PB-D5 note).
          bool known = pending_.count(ev.peer) > 0;
          for (SeatedPeer &sp : seated_)
            if (sp.jid == ev.peer) known = true;
          // A FULL room that is still a waiting room gets an offer too:
          // the knock may be a seated player's reconnect, whose answer
          // names the seat it replaces (replace_old_links). Its old seat
          // may never be freed otherwise, and nobody else would be told
          // a seat opened. An answer that frees nothing is dropped.
          // e2e hook: a host from before that, which offers only a free
          // seat and does not read the line.
          static bool old_host =
              test_env_int("NEWTONIA_NET_TEST_LOBBY_OLD_HOST", 0) != 0;
          if (!known && (next_free_seat() != 0 ||
                         (!old_host && !seated_.empty()))) {
            PendingJoiner pj;
            pj.transport = NetTransport::create();
            if (pj.transport) {
              pj.transport->set_trickle(true);
              pj.transport->set_ice_servers(ice_servers_);
              // e2e hook (relay_retry.sh mode 3): this host's FIRST joiner
              // transport is relay-only and so never gets a relay here (the
              // local relay mints no TURN credentials) - the kit host's
              // unanswered Allocate of 2026-11-08, which the joiner has to
              // recover from by joining again.
              static bool test_host_relay_fail =
                  test_env_int("NEWTONIA_NET_TEST_HOST_RELAY_FAIL_ONCE", 0) != 0;
              if (test_host_relay_fail) {
                test_host_relay_fail = false;
                pj.transport->set_force_relay(true);
              }
              pj.transport->start_host();
              pending_[ev.peer] = pj;
              NET_LOG("[lobby] waiting room: gathering an offer for %s\n",
                      ev.peer.c_str());
              // e2e hook (lobby_reclaim.sh): the socket dies right here,
              // after the join and before its offer can go out — the
              // negotiation the reclaim has to recover.
              static bool drop_on_join =
                  test_env_int("NEWTONIA_NET_TEST_LOBBY_DROP_ON_JOIN", 0) != 0;
              if (drop_on_join && ev.kind == NetSignal::Event::PeerJoin) {
                drop_on_join = false;
                NET_LOG("[lobby] TEST dropping the relay socket on join\n");
                signal_->close();
                schedule_host_reclaim("test drop on join",
                                      host_reclaim_first_ms());
                return;
              }
            }
          } else if (!known) {
            NET_LOG("[lobby] waiting room: joiner %s waits (room full)\n",
                    ev.peer.c_str());
          }
          set_status("A PLAYER IS CONNECTING");
          break;
        }
        if (waiting_room()) {
          // Pre-multi-join worker: frames carry no jid to key on, so the
          // waiting room can't fan out — run the classic single pair
          // (the Answer case's legacy branch adopts it, capping at 2P).
          if (!transport_ && !offer_sent_) {
            transport_ = NetTransport::create();
            if (transport_) {
              transport_->set_trickle(true);
              transport_->set_ice_servers(ice_servers_);
              transport_->start_host();
            }
          }
        }
        set_status("PLAYER 2 IS CONNECTING");
        break;
      case NetSignal::Event::PeerLeave:
        if (!ev.peer.empty())
          NET_LOG("[lobby] relay: %s left the room\n", ev.peer.c_str());
        // Status is branch-scoped (B7): in the live waiting room only a
        // joiner actually mid-pairing warrants a flash — a SEATED peer's
        // signal socket dropping is not a departure (its p2p link
        // governs; the roster still shows them seated), and
        // waiting_room_update owns the seat-accurate "PLAYER %d LEFT"
        // for real link loss. The classic pairwise flash stays for the
        // no-jid degraded pair and for a pinned/classic 2P room.
        if (ev.peer.empty() || !waiting_room())
          set_status("PLAYER 2 LEFT THE ROOM");
        else if (pending_.count(ev.peer))
          set_status("A PLAYER LEFT THE ROOM");
        // The departed joiner's attestation leaves with them: a DIFFERENT
        // player can take the slot, and if their own verify fails or their
        // platform has no verifier, a kept attested_peer_ would be folded
        // onto them at hand-off — the replacement would wear the previous
        // joiner's attested name and badge for the whole game. The new
        // joiner's announce re-attests through the worker as usual.
        // Stamped (multi-join worker): scope the clear to the departed jid
        // — a THIRD joiner leaving must not strip the paired peer's badge.
        if (ev.peer.empty()) {
          attested_peer_ = NetIdentity();
        } else {
          jid_attested_.erase(ev.peer);
          if (ev.peer == paired_jid_) attested_peer_ = NetIdentity();
          // Waiting room: a leaver mid-pairing frees its transport/seat.
          // A SEATED leaver is governed by its p2p link, not the signal
          // socket (waiting_room_update watches transport liveness).
          drop_pending(ev.peer, "joiner left the room");
        }
        // The room drops its stored offer with the joiner; put ours back
        // so the next joiner gets it replayed.
        if (hosting_ && transport_ && transport_->local_description_ready())
          signal_->send_offer(transport_->local_description());
        break;
      case NetSignal::Event::Offer:
        // Live relay: both ends are online, so the full offer applies and
        // ICE starts on both sides at once (no strip_ice_candidates — that
        // trick belongs to the clipboard flow's human-latency gap).
        if (!hosting_ && screen_ == RoomJoining && transport_) {
          // Version gate BEFORE ICE: an old build's connection recipe
          // may differ (pre-trickle SDP, no TURN), so the transports
          // would never connect and the session-level HELLO check could
          // never run — the player would just see an ICE timeout. The
          // offer carries the host's PROTO_VERSION (empty = old build).
          if (ev.text2 != std::to_string((int)Net::PROTO_VERSION)) {
            NET_LOG("[lobby] offer pv '%s' != ours %d - version mismatch\n",
                   ev.text2.c_str(), (int)Net::PROTO_VERSION);
            fail_headline_ = "VERSION MISMATCH";
            set_status("UPDATE BOTH GAMES", 2 * STATUS_SHOW_MS);
            screen_ = LobbyFailed;
            break;
          }
          NET_LOG("[lobby] joining with %d turn servers\n",
                 (int)ice_servers_.size());
          transport_->set_ice_servers(ice_servers_);
          transport_->start_join(ev.text);
          // The host answered this knock: the no-offer timer is done
          // with it, however long the answer takes to gather.
          seat_offer_seen_ = true;
        }
        break;
      case NetSignal::Event::Answer:
        if (waiting_room() && !ev.peer.empty()) {
          std::map<std::string, PendingJoiner>::iterator pit =
              pending_.find(ev.peer);
          if (pit == pending_.end() || !pit->second.transport ||
              pit->second.session)
            break;  // no offer out to them, or already answered
          // Version gate (see the Offer case): their answer is unusable
          // and their next join attempt re-mints a fresh pending entry.
          if (ev.text2 != std::to_string((int)Net::PROTO_VERSION)) {
            NET_LOG("[lobby] answer pv '%s' != ours %d - joiner %s dropped\n",
                    ev.text2.c_str(), (int)Net::PROTO_VERSION,
                    ev.peer.c_str());
            set_status("A PLAYER HAS A DIFFERENT VERSION");
            drop_pending(ev.peer, "version mismatch");
            break;
          }
          // A reconnect's answer names the links its player had before:
          // drop what they hold first, so the player never has two seats
          // and a full room has one to give back.
          std::string answer = ev.text;
          static bool old_host =
              test_env_int("NEWTONIA_NET_TEST_LOBBY_OLD_HOST", 0) != 0;
          if (!old_host) {
            std::string proofs = sdp_take_replaces(answer);
            if (!proofs.empty()) replace_old_links(proofs, ev.peer);
            pit = pending_.find(ev.peer);
            if (pit == pending_.end()) break;
          }
          int seat = next_free_seat();
          if (seat == 0) {  // full, and this answer freed nothing
            drop_pending(ev.peer, "room full");
            break;
          }
          pit->second.transport->set_remote_answer(answer);
          pit->second.proof = sdp_ice_pwd(answer);
          pit->second.session = new NetSession(
              pit->second.transport, NetSession::HostRole, seat);
          install_admit_check(pit->second.session, ev.peer);
          pit->second.transport = nullptr;  // owned by the session now
          pit->second.seat = seat;
          NET_LOG("[lobby] waiting room: joiner %s handshaking for seat %d\n",
                  ev.peer.c_str(), seat);
          break;
        }
        if (hosting_ && transport_) {
          // Version gate (see the Offer case): discard a mismatched
          // answer and keep the room open — the outdated joiner fails
          // on its own side (its 45 s timeout, or its own pv check).
          if (ev.text2 != std::to_string((int)Net::PROTO_VERSION)) {
            NET_LOG("[lobby] answer pv '%s' != ours %d - ignored\n",
                   ev.text2.c_str(), (int)Net::PROTO_VERSION);
            set_status("PLAYER 2 HAS A DIFFERENT VERSION");
            break;
          }
          transport_->set_remote_answer(ev.text);
          session_ = new NetSession(transport_, NetSession::HostRole);
          transport_ = nullptr;
          connect_wait_ms_ = 0;
          screen_ = WaitConnect;
          // The answering joiner is the peer this session binds to (B3
          // `from` stamp; empty on a pre-multi-join worker): select its
          // stored attestation — its announce usually precedes its answer
          // — and scope later Identity events to it.
          paired_jid_ = ev.peer;
          if (!ev.peer.empty()) {
            std::map<std::string, NetIdentity>::iterator it =
                jid_attested_.find(ev.peer);
            if (it != jid_attested_.end()) {
              attested_peer_ = it->second;
              // The same greppable line apply_peer_attestation logs — the
              // attestation is only now known to be OUR peer's.
              NET_LOG("net: identity attested name='%s' platform=%s(%u)\n",
                      attested_peer_.name.c_str(),
                      net_platform_label(attested_peer_.platform),
                      (unsigned)attested_peer_.platform);
            } else {
              attested_peer_ = NetIdentity();
            }
          }
          // The classic pair was the other adoption with NO admission gate
          // (review catch, 2026-08-30): a banned name walked straight back
          // in, and under ALLOW ANONYMOUS NO an unattested stranger with
          // the room code was seated — while the SAME peer's mid-game
          // rejoin, which installs the check, was refused. This IS a
          // worker session (the answer arrived through the relay, and even
          // the pre-multi-join worker attests its un-jid'd pair into
          // attested_peer_), so the policy can hold for and honour a
          // verdict like every other relay door. Read per call — the
          // attestation routinely lands after the handshake it describes.
          session_->set_admit_check([this](const NetIdentity &claimed) {
            NetIdentity att = attested_peer_;
            if (!paired_jid_.empty()) {
              std::map<std::string, NetIdentity>::const_iterator it =
                  jid_attested_.find(paired_jid_);
              if (it != jid_attested_.end()) att = it->second;
            }
            return NetLobby::admit_verdict(claimed, att, true);
          });
        }
        break;
      case NetSignal::Event::Error:
        if (hosting_ && host_reclaiming_) {
          // The reclaim's verdict, mirroring the in-game host
          // (GLGame::net_host_signal_common_event): a throttle or our own
          // not-yet-evicted ghost socket means try again; anything else
          // (no-such-room, expired, host-closed) means the room is gone.
          NET_LOG("[lobby] room %s reclaim refused: %s\n", room_code_.c_str(),
                  ev.text.c_str());
          if (ev.text == "rate-limited") {
            schedule_host_reclaim("rate-limited", 15000);
          } else if (ev.text == "room-in-use") {
            schedule_host_reclaim("room-in-use", 3000);
          } else {
            host_room_lost(ev.text);  // deletes signal_
            return;
          }
          break;
        }
        if (rejoin_mode_ && (screen_ == RoomJoining || screen_ == CodeEntry)) {
          if (cold_invite_) {
            // A fresh invite: every relay error is terminal — no reconnect
            // wait. cold_invite_failed deletes signal_, so return (we are
            // inside the while(signal_->poll) loop). A seat kept in this
            // room outlives a full count and a rate limit, not a room
            // that is gone.
            if (ev.text != "room-full" && ev.text != "rate-limited")
              forget_dropped_seat(code_entry_);
            cold_invite_failed(ev.text == "room-full"  ? "THAT ROOM IS FULL"
                             : ev.text == "host-closed" ? "THE HOST ENDED THE GAME"
                             : ev.text == "rate-limited" ? "TOO MANY TRIES"
                             : "THE ROOM IS GONE");
            return;
          }
          if (ev.text == "rate-limited") {
            schedule_rejoin_retry("rate-limited", 15000);
          } else if (ev.text == "room-full") {
            // After a network break our old socket (or another joiner's, or a
            // stalled door handshake) can temporarily fill the room when this
            // knock arrives. Both waiting-room reconnects and mid-game
            // auto-rejoins retry inside their 60 s budget instead of marking
            // the room permanently dead (W-02; cold_invite_ already exited).
            room_code_.clear();
            schedule_rejoin_retry("room-full", 3000);
          } else if (ev.text == "host-closed") {
            // The host deliberately shut the room down — say so.
            mark_room_dead(code_entry_);
            forget_dropped_seat(code_entry_);
            fail_headline_ = "SERVER SHUT DOWN";
            set_status("THE HOST ENDED THE GAME");
            screen_ = LobbyFailed;
          } else {
            // no-such-room / expired / room-full: the room is genuinely
            // gone (host quit or grace elapsed) — retrying cannot help.
            mark_room_dead(code_entry_);
            forget_dropped_seat(code_entry_);
            set_status("THE ROOM IS GONE - HOST A NEW ONE");
            screen_ = LobbyFailed;
          }
          break;
        }
        if (screen_ == RoomJoining || screen_ == CodeEntry) {
          NET_LOG("[lobby] relay err '%s' (screen %d)\n", ev.text.c_str(),
                  (int)screen_);
          // A failed clipboard AUTO-join stays silent: the player never
          // asked for it, so its error reads as the lobby retrying — a
          // typed bad code was followed ~800 ms later by the repoll
          // probing a stale clipboard code, showing "NO ROOM WITH THAT
          // CODE" twice (Glenn, Deck, task #165). Dead-marking below
          // still stops further probes of that code.
          if (!last_join_was_auto_) {
            if (ev.text == "no-such-room") set_status("NO ROOM WITH THAT CODE");
            else if (ev.text == "room-full") set_status("THAT ROOM IS FULL");
            // The worker's fixed window is 10 min from the FIRST try, so
            // "a minute" oversold it (Glenn hit it while field-testing).
            else if (ev.text == "rate-limited") set_status("TOO MANY TRIES - WAIT A FEW MINUTES");
            else if (ev.text == "host-closed") set_status("THAT SERVER WAS SHUT DOWN");
            else set_status("THE ROOM HAS EXPIRED");
          }
          last_join_was_auto_ = false;
          // Any of these except rate-limited means the code is dead — stop
          // the clipboard auto-join from walking back into it.
          if (ev.text != "rate-limited") mark_room_dead(code_entry_);
          // A seat kept in this room goes only with the room: a full
          // count can be our own old socket still counted, and the next
          // try must still knock as the seat.
          if (ev.text != "rate-limited" && ev.text != "room-full")
            forget_dropped_seat(code_entry_);
          room_code_.clear();
          rejoin_token_.clear();
          code_entry_.clear();
          answer_sent_ = false;
          screen_ = CodeEntry;
          floating_kb_up_ = code_entry_keyboard(true);
          if (floating_kb_up_) floating_kb_available_ = true;
        } else if (screen_ == RoomHost) {
          // An error on a room that already exists (the relay ending it at
          // its age limit) is the room going away, not a relay that never
          // answered: seated players stay connected, the code is dead and
          // the platform's Join is withdrawn. Without this the waiting
          // room was torn down into the manual screens, or on a build
          // without them into COULD NOT REACH THE ROOM SERVER with the
          // room still advertised.
          if (!room_code_.empty()) {
            host_room_lost(ev.text);  // deletes signal_
            return;
          }
          // fall_back_to_manual deletes signal_ — the poll loop must stop.
          fall_back_to_manual(ev.text.c_str());
          return;
        }
        break;
      case NetSignal::Event::Closed:
        if (screen_ == RoomHost && room_code_.empty()) {
          fall_back_to_manual("socket closed before room");
          return;
        } else if (screen_ == RoomJoining && room_code_.empty()) {
          if (rejoin_mode_ && !cold_invite_) {
            schedule_rejoin_retry("socket closed", 5000);
            break;
          }
          // A cold invite that closes before any offer is a dead room —
          // usually the deep-link message-before-close race swallowing the
          // worker's no-such-room, leaving only this Closed. Fail fast, do
          // not retry. Both this and join_unreachable delete signal_, so
          // the poll loop must stop (return, not break).
          if (cold_invite_) {
            cold_invite_failed("THE ROOM IS GONE");
            return;
          }
          join_unreachable("socket closed while joining");
          return;
        } else if (hosting_ && !room_code_.empty() && !room_token_.empty()) {
          // The room exists and we hold its token: reattach. Seen on the
          // kit (2026-10-27): the relay closed an idle waiting-room host's
          // socket ~35 min in, and the worker deletes a hostless room after
          // 2 min (HOST_GRACE_MS), so the code on screen went dead. A
          // reclaim costs one connection, only when a drop actually
          // happens — no keepalive traffic on a healthy idle socket.
          schedule_host_reclaim("socket closed", host_reclaiming_
                                                     ? 3000
                                                     : host_reclaim_first_ms());
          break;
        }
        // Later screens no longer need the relay; ignore.
        break;
    }
  }

  // Server never answered at all: don't strand the player.
  if ((screen_ == RoomHost || screen_ == RoomJoining) && room_code_.empty() &&
      rejoin_retry_ms_ <= 0) {
    signal_wait_ms_ += delta;
    if (signal_wait_ms_ > SIGNAL_TIMEOUT_MS) {
      if (rejoin_mode_ && !cold_invite_) schedule_rejoin_retry("signal timeout", 1000);
      else if (cold_invite_) cold_invite_failed("THE ROOM IS NOT RESPONDING");
      else if (hosting_) fall_back_to_manual("signal server timeout");
      else join_unreachable("signal server timeout");
    }
  }
}

// Logs which players this screen offers a platform profile for, whenever
// that changes (net_policy.h; the seam's "cheap enough for every tick"
// rule is what lets this ask per tick).
void NetLobby::profile_offer_log() {
  unsigned mask = 0;
  if (hosting_) {
    for (int i = 0; i < (int)seated_.size(); i++)
      if (host_row_can_profile(i) && seated_[i].seat > 0 && seated_[i].seat < 32)
        mask |= 1u << seated_[i].seat;
  } else if (joiner_profile_offered()) {
    mask = 1u << 1;
  }
  if (mask == profile_offer_mask_) return;
  profile_offer_mask_ = mask;
  std::string seats;
  for (int s = 1; s < 32; s++)
    if (mask & (1u << s)) seats += " " + std::to_string(s);
  NET_LOG("[lobby] profile offered for seats:%s\n",
          seats.empty() ? " none" : seats.c_str());
}

// The same for names: one line whenever the names this screen draws from
// the platform's own lookup change (net_policy.h net_peer_platform_name),
// "seat=name" for each: the host's rows for seated players, the joiner's
// HOSTED BY line for the host.
void NetLobby::platform_names_log() {
  std::string shown;
  if (hosting_) {
    for (int i = 0; i < (int)seated_.size(); i++) {
      const NetIdentity id = host_row_profile_identity(i);
      if (id.platform_account.empty() || net_peer_platform_name(id).empty())
        continue;
      shown += " " + std::to_string(seated_[i].seat) + "=" +
               seated_display_name(seated_[i]);
    }
  } else if (screen_ == Connected && session_ && used_worker_) {
    const NetIdentity id = joiner_host_identity();
    if (!id.platform_account.empty() && !net_peer_platform_name(id).empty())
      shown += " 1=" + net_identity_name_or(id, "", NET_ID_ONLINE);
  }
  if (shown == platform_names_logged_) return;
  platform_names_logged_ = shown;
  NET_LOG("[lobby] platform names shown for seats:%s\n",
          shown.empty() ? " none" : shown.c_str());
}

void NetLobby::tick(int delta) {
  if (test_kept_signal && (test_kept_signal_ms -= delta) <= 0) {
    NET_LOG("[lobby] TEST closing the old relay socket\n");
    test_kept_signal->close();
    delete test_kept_signal;
    test_kept_signal = nullptr;
  }
  currentTime += delta;
  age_ms_ += delta;
  viewpoint += Point(1, 0) * (0.025 * delta);
  if (viewpoint.x() > WORLD_W) viewpoint += Point(-WORLD_W, 0);
  if (status_ms_ > 0) status_ms_ -= delta;
  tick_policy_block();
  profile_offer_log();
  platform_names_log();
  // Leaving the waiting room: the goodbye is on its way, so nothing else
  // runs (a snapshot landing now must not start the game we just left).
  if (leaving_ms_ > 0) {
    leaving_ms_ -= delta;
    if (leaving_ms_ <= 0) finish_leave_to_menu();
    return;
  }

  // e2e hook (see host_reclaim_first_ms): drop the host's relay socket
  // once, N ms after the room exists. A local close emits no Closed event,
  // so arm the reclaim the way that event would.
  {
    static int drop_ms =
        test_env_int("NEWTONIA_NET_TEST_LOBBY_DROP_SIGNAL_MS", -1);
    if (drop_ms > 0 && hosting_ && signal_ && !room_code_.empty() &&
        !host_reclaiming_) {
      drop_ms -= delta;
      if (drop_ms <= 0) {
        drop_ms = -1;
        NET_LOG("[lobby] TEST dropping the relay socket\n");
        signal_->close();
        schedule_host_reclaim("test drop", host_reclaim_first_ms());
      }
    }
  }

  // A platform invite accepted while the lobby is up (Invites::note_accepted,
  // e.g. from a console's shell). Nothing is lost by leaving before a room
  // exists, so the lobby steps back to the menu, whose poll joins the
  // invite. In a room it stays put and says so: leaving is the player's
  // call, and the menu joins the invite once they do.
  if (Invites::has_pending() && !handed_off_to_game_) {
    if (screen_ == Choose || screen_ == CodeEntry || screen_ == LobbyFailed) {
      NET_LOG("[lobby] invite accepted - back to the menu to join it\n");
      leave_to_menu();
      return;
    }
    if (!invite_noted_) {
      invite_noted_ = true;
      NET_LOG("[lobby] invite accepted - joins once this room is left\n");
    }
  }

  pump_signal(delta);
  host_report_seats();
  host_sync_joinable();
  if (ident_test_delay_ms_ > 0 && signal_) {
    ident_test_delay_ms_ -= delta;
    if (ident_test_delay_ms_ <= 0) {
      ident_test_delay_ms_ = -1;
      send_local_identity(/*late=*/true);
    }
  }
  // The credential was still minting when we announced: announce again the
  // moment it lands (peek starts no new mint while we wait).
  if (identity_reannounce_ && signal_ &&
      !net_local_verify_credential_peek().empty()) {
    NET_LOG("[lobby] credential arrived - re-announcing identity\n");
    send_local_identity(/*late=*/true);
  }

  // Deck: bring the picker (and LAN rows) back the MOMENT the floating
  // keyboard is dismissed. The old proof — the next controller event
  // reaching us — left the keyboard-up layout on screen until the
  // player pressed something else (Glenn, Deck beta test). A dismiss we
  // issued ourselves (backing out, LAN join, and above all the
  // dismiss-then-reshow of a rate-limit bounce) latches the same
  // callback, so credit those to floating_kb_dismiss_pending_ first;
  // only an UNcounted dismiss is the user closing the keyboard, which
  // brings the picker/hints back. Without this the stale callback from a
  // same-frame dismiss+reshow hid the keyboard's layer and drew the hint
  // under the still-visible keyboard (Glenn: "TOO MANY RETRIES").
  if (steam_floating_keyboard_dismissed()) {
    if (floating_kb_dismiss_pending_ > 0) floating_kb_dismiss_pending_--;
    else if (floating_kb_up_) floating_kb_up_ = false;
  }

  // The LAN door (no-ops where NetLan isn't available or nothing runs).
  if (hosting_) lan_host_update(delta);
  else lan_join_update(delta);

  // B4b waiting room: pump pending handshakes + seated liveness. Beside
  // the LAN door, not in pump_signal — a LAN-only room has no signal_.
  waiting_room_update(delta);
  if (handed_off_to_game_) return;  // started this frame; swap next tick

  // Trickle ICE (M3-2b): relay candidates our transport gathers to the
  // peer as they appear ("mid\ncand" strings from the backend). Only after
  // our SDP has gone out: a candidate sent BEFORE its offer is buffered by
  // the relay and then wiped when the offer arrives (fresh-offer rule) —
  // and candidates can be gathered before the description is ready.
  if (signal_ && !host_reclaiming_ && (hosting_ ? offer_sent_ : answer_sent_)) {
    NetTransport *t =
        transport_ ? transport_ : (session_ ? session_->transport() : nullptr);
    std::string c;
    while (t && t->poll_local_candidate(c)) {
      size_t nl = c.find('\n');
      if (nl != std::string::npos) {
        NET_LOG("[lobby] cand out: %s\n", c.substr(nl + 1, 40).c_str());
        signal_->send_cand(c.substr(0, nl), c.substr(nl + 1));
      }
    }
  }
  // Waiting room: each pending joiner's candidates go out ADDRESSED, and
  // only after ITS offer (same fresh-offer wipe rule as above). Seated
  // peers are connected; their gathering is done.
  if (signal_ && waiting_room() && !host_reclaiming_) {
    for (std::map<std::string, PendingJoiner>::iterator it = pending_.begin();
         it != pending_.end(); ++it) {
      if (it->second.lan || !it->second.offer_sent) continue;
      NetTransport *t = it->second.transport
                            ? it->second.transport
                            : (it->second.session
                                   ? it->second.session->transport()
                                   : nullptr);
      std::string c;
      while (t && t->poll_local_candidate(c)) {
        size_t nl = c.find('\n');
        if (nl != std::string::npos) {
          NET_LOG("[lobby] cand out to %s: %s\n", it->first.c_str(),
                  c.substr(nl + 1, 40).c_str());
          signal_->send_cand(c.substr(0, nl), c.substr(nl + 1), it->first);
        }
      }
    }
  }

  // A joined room whose host never offers (host quit for good — its close
  // frame was lost, or an old relay build without close support): fail
  // out instead of sitting on "JOINING THE ROOM" forever. Rejoin mode has
  // its own budget; a hostless-grace wait there is legitimate. A COLD
  // invite rides rejoin mode's connect flow but has no budget (it fails
  // fast by design), so it takes this timer instead: without it a deep
  // link into a room the relay admitted but whose host never offered —
  // every seat taken in a running game, before the host reported its
  // seats (field, 2026-09-15) — waited forever, since the 12 s signal
  // timer disarms on the worker's ack.
  if (!hosting_ && screen_ == RoomJoining && (!rejoin_mode_ || cold_invite_)) {
    join_wait_ms_ += delta;
    // Probing a maybe-our-own room (see the clipboard auto-join): a live
    // host answers in seconds, so a short window is enough — the long
    // one would be the old 45 s zombie-room hang.
    int limit = own_room_probe_ ? 8000 : 45000;
    if (join_wait_ms_ > limit) {
      join_wait_ms_ = 0;
      if (cold_invite_) {
        // Deletes signal_; nothing below in this tick touches it (the
        // retry loop is gated on !cold_invite_).
        cold_invite_failed("THE HOST IS NOT RESPONDING");
        return;
      }
      fail_headline_ = own_room_probe_ ? "NO ONE IS HOSTING THAT ROOM"
                                       : "THE HOST IS NOT RESPONDING";
      NET_LOG("[lobby] no host answered the join (%s)\n",
              own_room_probe_ ? "own-room probe" : "gave up waiting");
      if (own_room_probe_) {
        set_status("THAT LOOKS LIKE YOUR OWN OLD ROOM");
        // The probed room never answered — remember it dead so the
        // clipboard auto-join can't walk back into the same 8 s probe on
        // the next CodeEntry visit (the iOS wedge: the phone's own old
        // link stays on the clipboard indefinitely).
        mark_room_dead(code_entry_);
      }
      own_room_probe_ = false;
      screen_ = LobbyFailed;
    }
  } else {
    join_wait_ms_ = 0;
    own_room_probe_ = false;
  }

  // Auto-rejoin retry loop (see schedule_rejoin_retry). The budget ticks
  // the WHOLE time we're hostless — not just between retries — so the
  // countdown the joiner sees is honest and the total wait is bounded
  // even while an attempt is in flight.
  // An attempt in flight (WaitConnect: the host's offer answered, the
  // transport or handshake still pending) counts too. It used to stop
  // the clock, so each attempt that timed out handed the next one the
  // budget it started with, and offers over a path that never connects
  // kept the player on this screen for minutes (PR #661 review). A LAN
  // rejoin's attempts keep their own browse timing.
  const bool rejoin_attempt_in_flight =
      session_ && screen_ == WaitConnect && !lan_rejoin_ &&
      session_->role() == NetSession::ClientRole;
  if (rejoin_mode_ && !cold_invite_ && screen_ != LobbyFailed &&
      (!session_ || rejoin_attempt_in_flight)) {
    rejoin_budget_ms_ -= delta;
    if (rejoin_budget_ms_ <= 0) {
      if (session_) {
        delete session_;  // closes + deletes the transport it owns
        session_ = nullptr;
      } else if (transport_) {
        transport_->close();  // an attempt that never became a session
        delete transport_;
        transport_ = nullptr;
      }
      // Leave the room on the relay too. The socket of the last attempt
      // stayed open under the failure screen, and the relay went on
      // counting it as a joiner: with two others in the room a new player
      // was told the room was full until this one dismissed the screen
      // (review of the fork's sync of PR #661).
      if (signal_) {
        signal_->close();
        delete signal_;
        signal_ = nullptr;
      }
      rejoin_retry_ms_ = 0;
      fail_headline_ = "THE HOST DID NOT COME BACK";
      set_status("COULD NOT RECONNECT");
      screen_ = LobbyFailed;
      NET_LOG("[lobby] rejoin gave up (budget expired)\n");
    } else if (seat_reconnect_ && !session_ && screen_ == RoomJoining &&
               !room_code_.empty() && rejoin_retry_ms_ <= 0 &&
               !seat_offer_seen_ &&
               (seat_offer_wait_ms_ += delta) > SEAT_OFFER_WAIT_MS) {
      // The relay took our join and no offer came. A host that still
      // counts our old seat (its room full, the silent seat not freed
      // yet) only notes the knock and forgets it, and the relay's ack
      // disarmed the signal timeout: nothing else would end this wait
      // once the seat opens. Knock again (PR #661 review). The interval
      // is past the host's 10 s silent-seat limit, so the second knock
      // finds the seat free, and it bounds the joins a wait can spend.
      seat_offer_wait_ms_ = 0;
      room_code_.clear();
      schedule_rejoin_retry("no offer from the host", 100);
    } else if (rejoin_retry_ms_ > 0 && !session_) {
      // A retry is scheduled (schedule_rejoin_retry); fire it when the
      // countdown crosses zero — never while an attempt is in flight.
      rejoin_retry_ms_ -= delta;
      if (rejoin_retry_ms_ <= 0) {
        rejoin_retry_ms_ = 0;
        // A fresh virgin transport: an earlier attempt may have consumed an
        // offer, and the relay sends fresh TURN creds with each join.
        if (transport_) {
          transport_->close();
          delete transport_;
        }
        transport_ = NetTransport::create();
        if (transport_) {
          transport_->set_trickle(true);
          // e2e hook (lobby_joiner_reconnect.sh C): every reconnect
          // attempt is relay-only, which the local relay cannot serve,
          // so each one answers the host's offer and never connects.
          static bool dead_path = test_env_int(
              "NEWTONIA_NET_TEST_SEAT_RECONNECT_DEAD_PATH", 0) != 0;
          transport_->set_force_relay(s_join_force_relay ||
                                      (dead_path && seat_reconnect_));
        }
        ice_servers_.clear();
        answer_sent_ = false;
        signal_wait_ms_ = 0;
        seat_offer_wait_ms_ = 0;
        seat_offer_seen_ = false;
        NET_LOG("[lobby] rejoin retry: joining room %s\n", code_entry_.c_str());
        // The retry loop is the mid-game reconnect (a cold invite never
        // gets here) — flag it so the host's seat count can't refuse it.
        signal_->connect_join(net_signal_url(), code_entry_, true, rejoin_token_);
      }
    }
  }

  // JOIN convenience: a valid 5-letter code on the clipboard (the host
  // auto-copies theirs) is entered and joined without typing. Anything
  // else on the clipboard is silently ignored.
  if (code_clip_pending_ && screen_ != CodeEntry) code_clip_pending_ = false;
  if (code_clip_pending_) {
    std::string clip;
    if (net_clipboard_read_poll(clip)) {
      // Android 10+ only serves the clipboard to the FOCUSED window; right
      // after entering the screen the read can come back empty. Retry
      // briefly on touch platforms before concluding it is really empty.
      if (clip.empty() && is_touch_mode() && code_clip_retry_ms_ < 2000) {
        code_clip_retry_ms_ += delta;
        net_clipboard_read_start();  // poll again next tick
      } else {
        code_clip_pending_ = false;
        code_clip_retry_ms_ = 0;
        std::string code = room_code_from_clip(clip);
        bool ok = code.size() == (size_t)NET_ROOM_CODE_LEN;
        for (size_t i = 0; ok && i < code.size(); i++)
          ok = net_room_code_char_ok(code[i]);
        // Not a room code — maybe a manual INVITE blob (what the host's
        // no-server fallback copies)? Enter the manual flow right here:
        // the room relay is not involved, so drop it and stop trickling
        // (the blob and our reply each carry their candidates whole).
        // Taken for the auto-read too, not just the explicit paste
        // (desktop has no explicit paste on this screen: V is a code
        // letter, only controller X pastes) — decode_signal matches
        // nothing but Newtonia's own blob format, so arbitrary clipboard
        // content can't land here. This is the deliberate replacement
        // for the old silent timeout-into-manual fallback (see
        // join_unreachable).
        // ...but the LAN rows outrank the AUTOMATIC blob pickup. On a
        // shared clipboard (one box, or macOS Universal Clipboard between
        // one person's devices) the host's manual fallback copies its
        // INVITE blob right as the joiner's CodeEntry opens, and acting on
        // it here would steal the screen into the manual flow before the
        // beaconing host's row can even appear (field-hit on a one-box
        // mac test). Hold the auto pickup while LAN hosts are listed — or
        // while browse hasn't had time to hear a first beacon yet — and
        // let the 800 ms repoll re-offer the blob; if no host ever shows,
        // the manual flow proceeds as before. An explicit paste
        // (controller X) is user intent and is never held.
        std::string sdp;
        bool lan_hold =
            !code_clip_explicit_ && lan_browse_.running() &&
            (!lan_browse_.hosts().empty() || lan_browse_ms_ < 2500);
        // A build without the manual codes takes no manual invite either:
        // the answer it would have to send back is one of them.
        bool is_blob = !ok && code_entry_.empty() && transport_ &&
                       manual_codes_offered() &&
                       Net::decode_signal(clip, sdp) == 'O';
        if (is_blob && lan_hold && !lan_blob_held_) {
          lan_blob_held_ = true;
          NET_LOG("[lobby] invite blob on clipboard held - lan rows first\n");
        }
        if (is_blob && !lan_hold) {
          NET_LOG("[lobby] manual invite found at code entry\n");
          code_clip_explicit_ = false;
          code_entry_keyboard(false);
          floating_kb_up_ = false;
          if (signal_) {
            signal_->close();
            delete signal_;
            signal_ = nullptr;
          }
          transport_->set_trickle(false);
          transport_->start_join(Net::strip_ice_candidates(sdp));
          screen_ = JoinGathering;
          return;
        }
        if (code_clip_explicit_ && !ok)
          set_status("NO ROOM CODE ON THE CLIPBOARD");
        // Never auto-join a room THIS process hosted (it closed the room
        // when it left) or one confirmed dead. An EXPLICIT paste (the
        // controller X hint) is user intent, like typing — no guards.
        if (ok && !code_clip_explicit_ &&
            (code == s_last_hosted_code || room_is_dead(code)))
          ok = false;
        // An own-room-SUSPECT auto-join (matches the persisted
        // last-hosted pref; probed below) walks the screen into an 8 s
        // RoomJoining probe — no LAN rows, no typing while it runs.
        // While LAN hosts are listed (or browse is still warming) hold
        // it exactly like the blob hold above: the row tap is the better
        // outcome, and on desktop the 800 ms repoll re-offers the code
        // if no host ever shows (the touch single read just skips this
        // visit). Field-hit on iOS: the phone's OWN old link, still on
        // the clipboard from an earlier hosting session, wedged
        // CodeEntry in a probe/fail loop while the Android host's
        // beacon had no row to land on.
        if (ok && !code_clip_explicit_ && code == g_prefs.last_hosted_code &&
            lan_hold) {
          NET_LOG("[lobby] own-room code on clipboard held - lan rows first\n");
          ok = false;
        }
        // A code matching only the PERSISTED last-hosted pref is
        // ambiguous: another live instance on this machine hosting right
        // now (the prefs INI is shared — mac host + mac client on one
        // box), or our own kill-orphaned room idling in its reclaim
        // grace. Probe it: join, but give up fast if no host offers —
        // a live room answers in seconds, the orphan never does.
        // Not the room we were dropped from, though: that match is the
        // other instance on this machine (we were its guest, so it is not
        // our orphan), and its host may be away for longer than the probe
        // waits. That join gets the ordinary wait.
        own_room_probe_ =
            ok && !code_clip_explicit_ && code == g_prefs.last_hosted_code &&
            code != s_dropped_code;
        bool was_explicit = code_clip_explicit_;
        code_clip_explicit_ = false;
        if (ok && code_entry_.empty()) {
          code_entry_ = code;
          confirm();
          // AFTER confirm (which defaults the flag to player-driven):
          // an unsolicited clipboard probe fails silently.
          last_join_was_auto_ = !was_explicit;
        }
      }
    }
  }

#if !defined(__EMSCRIPTEN__) && !defined(__ANDROID__)
  // Keep watching the clipboard while the join screen is idle (desktop
  // only: web reads need a user gesture, Android toasts every read).
  // The one-shot read above fires when the screen OPENS, which misses
  // anything copied after — the offline re-pair flow (Glenn): the game
  // ends, the joiner opens JOIN first, and only THEN does the host
  // re-host manually and auto-copy its fresh invite. This picks up a
  // late room code or invite blob within a second.
  if (screen_ == CodeEntry && !code_clip_pending_ && !is_touch_mode() &&
      code_entry_.empty()) {
    code_clip_repoll_ms_ += delta;
    if (code_clip_repoll_ms_ >= 800) {
      code_clip_repoll_ms_ = 0;
      code_clip_pending_ = true;
      net_clipboard_read_start();
    }
  } else if (screen_ != CodeEntry) {
    code_clip_repoll_ms_ = 0;
  }
#endif

  // Async clipboard read completion (web; immediate on native).
  if (paste_pending_ && net_clipboard_read_poll(paste_buffer_)) {
    paste_pending_ = false;
    if (paste_buffer_.empty())
      set_status("CLIPBOARD EMPTY OR BLOCKED");
    else
      handle_paste(paste_buffer_);
    paste_buffer_.clear();
  }

  if (transport_ && transport_->failed() && screen_ != LobbyFailed) {
    NET_LOG("[lobby] transport failed during signaling\n");
    // A relay-only join can learn it has no relay before its answer has
    // even gone out (gathering finished fast and empty), so the session
    // the WaitConnect retry looks at does not exist yet.
    if (retry_join_after_relay_failure()) return;
    if (rejoin_retry_after_session_loss("transport failed during signaling"))
      return;
    if (retry_join_after_connect_failure("transport failed during signaling"))
      return;
    set_status("CONNECTION FAILED");
    screen_ = LobbyFailed;
    return;
  }

  switch (screen_) {
    case HostGathering:
      if (transport_ && transport_->local_description_ready()) {
        copy_local_description();
        set_status("");  // the screen itself says it was copied
        status_ms_ = 0;
        screen_ = HostWaitAnswer;
      }
      break;

    case JoinGathering:
      if (transport_ && transport_->local_description_ready()) {
        if (lan_joining_) {
          // LAN pairing: the answer rides the TCP socket, not the
          // clipboard (lan_join_update keeps pumping the flush).
          lan_browse_.send_answer(
              Net::encode_signal(false, transport_->local_description()));
        } else {
          copy_local_description();
        }
        status_ms_ = 0;
        screen_ = WaitConnect;
        connect_wait_ms_ = 0;
        session_ = new NetSession(transport_, NetSession::ClientRole);
        transport_ = nullptr;
      }
      break;

    case WaitConnect: {
      connect_wait_ms_ += delta;
      // E2e hook (relay_retry.sh mode 6): lose only the signalling socket
      // N ms after the answer, with the transport still completing.
      static int test_sig_drop =
          test_env_int("NEWTONIA_NET_TEST_SIGNAL_DROP_MS", 0);
      if (test_sig_drop > 0 && !hosting_ && signal_ && answer_sent_ &&
          connect_wait_ms_ >= test_sig_drop) {
        test_sig_drop = 0;
        NET_LOG("[lobby] TEST_SIGNAL_DROP: closing the signalling socket\n");
        signal_->close();
      }
      session_->update(delta);
      NetSession::Phase p = session_->phase();
      if (p == NetSession::Ready) {
        if (session_->role() == NetSession::HostRole) {
          // Host starts the game immediately; the session (and transport)
          // move into the GLGame, which streams snapshots to the peer.
          // In the room flow the signal connection moves too, keeping the
          // room open all game so the peer can rejoin (M2-4).
          NetSession *session = session_;
          session_ = nullptr;
          GLGame *game = new GLGame(session, PAD_NONE);
          game->net_set_worker_session(used_worker_);
          game->net_set_peer_jid(paired_jid_);  // scope in-game Identity events
          game->net_apply_peer_attestation(attested_peer_);
          // The advertised name freezes here for the session: the loss
          // re-beacon must repeat what a LAN joiner tapped and remembered
          // (its net_lan_host_name_), not a fresh local_host_name() read
          // that may have drifted (iOS Game Center alias).
          game->net_lan_beacon_name_ = lan_beacon_name_;
          if (signal_) {
            game->net_adopt_signal(signal_, room_code_, ice_servers_,
                                   room_token_, host_reclaim_ms_ > 0);
            signal_ = nullptr;
          }
          handed_off_to_game_ = true;  // credential lifetime moves to the game
          request_state_change(game);
          return;
        }
        // A host answered: whatever put this room on the clipboard's dead
        // list (a full room, an invite that timed out) is over. Left
        // there, the code would be passed over on the clipboard when the
        // player is dropped from this room later and comes back for it.
        room_not_dead(room_code_);
        held_snapshot_.clear();
        peer_verdict_wait_ms_ = 0;
        members_.clear_seated();  // this session's host sends its own list
        members_heard_ = false;
        room_allowed_sent_ = false;
        host_silent_ms_ = 0;
        test_late_pong_ms = seat_reconnect_ ? 500 : 0;
        screen_ = Connected;
      } else if (p == NetSession::Rejected) {
        // A refusal that will not change (platform policy, a ban) ends a
        // kept seat like the kick and the refusal after the handshake do,
        // and the clipboard must not walk back into it. RejectAnonymous
        // keeps both: a slow verdict produces it too (below).
        if (session_->role() == NetSession::ClientRole &&
            (session_->reject_reason() == NetSession::RejectNotAllowed ||
             session_->reject_reason() == NetSession::RejectBanned)) {
          mark_room_dead(room_code_);
          forget_dropped_seat(room_code_);
        }
        if (session_->reject_reason() == NetSession::RejectVersionMismatch) {
          fail_headline_ = "VERSION MISMATCH";
          set_status("UPDATE BOTH GAMES", 2 * STATUS_SHOW_MS);
        } else if (session_->reject_reason() == NetSession::RejectNotAllowed) {
          // Platform policy refused the pairing — the session decided this
          // inside the handshake (host: MSG_REJECT before WELCOME; client:
          // locally on the host's identity). Terminal, so a rejoin loop
          // can't thrash against a refusal that will never change.
          fail_headline_ = "CANNOT PLAY WITH THAT PLAYER";
          set_status("BLOCKED BY PLATFORM POLICY", 2 * STATUS_SHOW_MS);
        } else if (session_->reject_reason() == NetSession::RejectAnonymous) {
          // The host's own room policy, not the platform's — and the whole
          // reason it is refused inside the handshake: without a reason on
          // the wire this landed in the Failed branch below and told the
          // player their firewall was blocking the game.
          //
          // NOT terminal, unlike the two refusals around it. This one is
          // produced by a TIMEOUT (AdmitWait expiring, net_session.cpp), so
          // it can mean "nobody vouched for you" OR "the worker's verdict
          // lost a race it will probably win next time" — the host cannot
          // tell those apart, since both are the same empty attestation.
          // An auto-rejoin therefore gets its bounded retry back (the same
          // 60 s budget the transport-failure path below uses): before this
          // refusal existed the bare close landed there and retried, and a
          // slow platform verify must not turn a transient drop into a
          // permanent lockout. A first-time joiner has no rejoin budget, so
          // they fall through to the honest headline immediately.
          if (rejoin_retry_after_session_loss("host requires a verified account"))
            break;
          fail_headline_ = "HOST BLOCKS ANONYMOUS PLAYERS";
          set_status("A VERIFIED ACCOUNT IS REQUIRED", 2 * STATUS_SHOW_MS);
        } else if (session_->reject_reason() == NetSession::RejectBanned) {
          fail_headline_ = "REMOVED FROM THE GAME";
          set_status("THE HOST BLOCKED YOU FROM THIS ROOM",
                     2 * STATUS_SHOW_MS);
        } else {
          fail_headline_ = "HOST REFUSED THE CONNECTION";
        }
        screen_ = LobbyFailed;
      } else if (session_->role() == NetSession::ClientRole &&
                 connect_wait_ms_ > REJOIN_CONNECT_TIMEOUT_MS &&
                 session_->transport() &&
                 !session_->transport()->connected() &&
                 retry_join_after_connect_failure(
                     "first join not connected in time")) {
        // Handled (logged inside): restart_join left WaitConnect.
      } else if (rejoin_mode_ && !cold_invite_ && !lan_rejoin_ &&
                 session_->role() == NetSession::ClientRole &&
                 connect_wait_ms_ > REJOIN_CONNECT_TIMEOUT_MS &&
                 session_->transport() &&
                 !session_->transport()->connected() &&
                 rejoin_retry_after_session_loss(
                     "rejoin attempt did not connect in time")) {
        NET_LOG("[lobby] rejoin attempt not connected after %d ms - "
                "retrying\n", REJOIN_CONNECT_TIMEOUT_MS);
      } else if (p == NetSession::Failed ||
                 (session_->role() == NetSession::HostRole &&
                  connect_wait_ms_ > CONNECT_TIMEOUT_MS)) {
        // Only the host runs the clock here: it pasted the reply, so the
        // connection either establishes within seconds or never will. The
        // JOINER's wait includes the humans ferrying the reply code to the
        // host — minutes, not seconds — so it waits until the transport
        // actually fails (or the player backs out).
        NET_LOG("[lobby] connect failed: session_phase=%d waited=%d ms transport_failed=%d\n",
               (int)p, connect_wait_ms_,
               session_->transport() ? (int)session_->transport()->failed() : -1);
        if (retry_join_after_relay_failure()) break;
        if (rejoin_retry_after_session_loss("transport failed mid-handshake"))
          break;
        // Transport failed before the timer above fired (or the handshake
        // timed out on a connected link that then went quiet).
        if (session_->role() == NetSession::ClientRole &&
            retry_join_after_connect_failure("first join failed"))
          break;
        fail_headline_ = "COULD NOT CONNECT";
        set_status("A FIREWALL MAY BE BLOCKING THE GAME", 2 * STATUS_SHOW_MS);
        screen_ = LobbyFailed;
      }
      break;
    }

    case Connected: {
      // e2e hook (test/e2e/lobby_joiner_reconnect.sh), the field case of a
      // host whose network blinked: N ms after being seated, once, this
      // joiner goes deaf for 12 s (the host frees a silent seat at 10 s)
      // and then reads its link as failed.
      host_silent_ms_ += delta;  // zeroed by each message polled below
      // e2e hook, ..._JOINER_ABANDON=2: half a second after being seated
      // again, the abandoned link answers the oldest ping it holds, one
      // the host sent BEFORE it seated us again.
      if (test_late_pong_ms > 0 && test_abandoned_session &&
          test_env_int("NEWTONIA_NET_TEST_LOBBY_JOINER_ABANDON", 0) == 2 &&
          (test_late_pong_ms -= delta) <= 0) {
        NetTransport *old = test_abandoned_session->transport();
        std::vector<unsigned char> m;
        while (old && old->poll(m)) {
          Net::Reader mr(m.empty() ? nullptr : &m[0], m.size());
          Net::Header mh;
          if (!Net::read_header(mr, mh) || mh.msg_type != Net::MSG_PING)
            continue;
          uint32_t stamp = mr.u32();
          std::vector<uint8_t> out;
          Net::put_header(out, Net::MSG_PONG, 2);
          Net::put_u32(out, stamp);
          old->send_unreliable(&out[0], out.size());
          NET_LOG("[lobby] TEST late pong from the abandoned seat\n");
          break;
        }
      }
      static int stall_at =
          test_env_int("NEWTONIA_NET_TEST_LOBBY_JOINER_STALL_MS", -1);
      static int stall_ms = 0;
      bool stall_failed = false;
      if (stall_at >= 0 && !hosting_) {
        stall_ms += delta;
        if (stall_ms >= stall_at) {
          if (stall_ms - delta < stall_at)
            NET_LOG("[lobby] TEST joiner link stalled\n");
          // ..._JOINER_ABANDON=1: no deaf spell. The link is read as
          // failed at once and the old session is left open, unpumped
          // (never deleted), and the knock goes out a second later: the
          // host still counts the seat when it lands, and has only its
          // heartbeat to free it with.
          static bool abandon =
              test_env_int("NEWTONIA_NET_TEST_LOBBY_JOINER_ABANDON", 0) != 0;
          if (!abandon && stall_ms < stall_at + 12000) break;
          stall_at = -1;
          stall_failed = true;
          if (abandon) {
            test_abandoned_session = session_;
            session_ = nullptr;  // leaked on purpose: see above
            host_silent_ms_ = 60000;
          }
          // Straight to the reconnect: the pings queued while deaf must
          // not read as the host just heard.
          if (reconnect_to_waiting_room("link to the host failed")) break;
        }
      }
      session_->update(delta);
      // The host is already in-game streaming snapshots. The first complete
      // one bootstraps the client game: the save-restore constructor
      // rebuilds the world, then the snapshot's NetExtras are applied.
      std::vector<unsigned char> msg;
      while (session_->transport() && session_->transport()->poll(msg)) {
        Net::Reader r(msg.empty() ? nullptr : &msg[0], msg.size());
        Net::Header h;
        if (!Net::read_header(r, h)) continue;
        host_silent_ms_ = 0;
        // A kick can land while we are still sitting on the Connected
        // screen waiting for snapshot #1 (the host can remove someone
        // from the waiting room). This loop dropped everything that
        // wasn't a snapshot chunk, so the goodbye was parsed by nobody
        // and the joiner just watched the link die.
        if (h.msg_type == Net::MSG_EVENT) {
          uint8_t code = r.u8();
          if (code == Net::EV_KICKED) {
            NET_LOG("[lobby] removed from the room by the host\n");
            mark_room_dead(room_code_);  // no auto-rejoin to a room we're out of
            forget_dropped_seat(room_code_);
            fail_headline_ = "REMOVED FROM THE GAME";
            screen_ = LobbyFailed;
            return;
          }
          if (code == Net::EV_ROOM_REFUSED) {
            // Someone already here can't play with us (MSG_MEMBER_REFUSED),
            // and was here first. Nobody is named.
            NET_LOG("[lobby] turned away: someone in the room can't play"
                    " with us\n");
            mark_room_dead(room_code_);
            forget_dropped_seat(room_code_);
            fail_headline_ = "CANNOT PLAY WITH SOMEONE HERE";
            set_status("BLOCKED BY PLATFORM POLICY", 2 * STATUS_SHOW_MS);
            screen_ = LobbyFailed;
            return;
          }
          continue;
        }
        // The waiting room's heartbeat (and a running host's RTT probe):
        // answer at once, so the host can tell a killed joiner from a
        // quiet one. An older host never pings.
        if (h.msg_type == Net::MSG_PING) {
          uint32_t stamp = r.u32();
          if (!r.ok || !session_->transport()) continue;
          std::vector<uint8_t> out;
          Net::put_header(out, Net::MSG_PONG, (uint8_t)session_->player_id());
          Net::put_u32(out, stamp);
          session_->transport()->send_unreliable(&out[0], out.size());
          continue;
        }
        if (h.msg_type == Net::MSG_ROOM_MEMBERS) {
          std::vector<std::string> jids, newer;
          if (Net::read_room_members(r, jids, &newer)) {
            members_.set_seated(jids, newer);
            members_heard_ = true;
            NET_LOG("[lobby] room members from the host: %u other joiner(s)\n",
                    (unsigned)jids.size());
          }
          continue;
        }
        if (h.msg_type != Net::MSG_SNAPSHOT_CHUNK) continue;
        if (!assembler_.add_chunk(r)) continue;

        {
          Save::MemStream probe(assembler_.payload());
          Save::GameState ps;
          if (!Save::deserialize_game(probe, ps)) continue;
          if (!net_state_sane(ps)) continue;  // wait for a sane snapshot
        }
        // Keep the newest; the bootstrap below runs from it.
        held_snapshot_ = assembler_.payload();
      }
      // The other joiners the host seated with us (3-4 player rooms): one
      // the platform refuses means we leave now, before the game starts,
      // rather than sit in a waiting room for a game we can't play. Not a
      // dead room: once that player is gone, joining again works.
      // A member nothing has described yet is looked up at the worker
      // (NetRoomLookup) and held undecided meanwhile; a lookup that keeps
      // failing leaves, like a refusal.
      NetRoomLookup::State look = NetRoomLookup::Idle;
      if (room_lookups()) look = lookup_.update(members_, room_code_, delta);
      const bool look_hold = look == NetRoomLookup::Busy;
      // A refused player who joined after us is the host's to turn away
      // (whoever was here first stays): ask once, and hold meanwhile.
      std::vector<std::string> turn_away;
      const NetPeerVerdict member_v = members_.verdict(look_hold, &turn_away);
      for (size_t i = 0; i < turn_away.size(); i++) {
        if (!members_.first_turn_away(turn_away[i]) || !session_->transport())
          continue;
        NET_LOG("[lobby] asking the host to turn away a newer player in the"
                " room\n");
        std::vector<uint8_t> out;
        Net::put_header(out, Net::MSG_MEMBER_REFUSED,
                        (uint8_t)session_->player_id());
        Net::put_member_refused(out, turn_away[i]);
        session_->transport()->send_reliable(&out[0], out.size());
      }
      if (look == NetRoomLookup::Failed || member_v == NET_PEER_REFUSE) {
        NET_LOG("[lobby] another player in the room refused by platform policy\n");
        // We leave on purpose and the host frees the seat: the code is an
        // ordinary join from now on (the game's twin: net_leave_for_policy).
        forget_dropped_seat(room_code_);
        lookup_.stop();
        held_snapshot_.clear();
        delete session_;  // closes the link, so the host frees our seat
        session_ = nullptr;
        // And the relay socket: left open, the room server would still
        // count us as a joiner and hand us the host's next offer.
        if (signal_) {
          signal_->close();
          delete signal_;
          signal_ = nullptr;
        }
        fail_headline_ = "CANNOT PLAY WITH SOMEONE HERE";
        set_status("BLOCKED BY PLATFORM POLICY", 2 * STATUS_SHOW_MS);
        screen_ = LobbyFailed;
        return;
      }
      // The platform's say on this host, now that the worker has said who
      // they are (net_policy.h; the host asks the same of us before its
      // WELCOME), and on every other joiner the host seated with us. Asked
      // every tick while it is still deciding, for a bounded time, whether
      // or not the snapshot has come: a host's rejoin door holds it back
      // until we answer (MSG_ROOM_ALLOWED below, GLGame::net_host_door_hold),
      // so a refusal or a verdict that never comes has to be acted on
      // without it. Refused, or never decided: leave, closing the link so
      // the host frees the seat, and don't auto-rejoin a room this player
      // may not play in.
      const bool deciding = !held_snapshot_.empty() || members_heard_;
      NetPeerVerdict pv = NET_PEER_WAIT;
      bool member_held = false;  // the answer pending is a member's
      if (deciding) {
        pv = net_peer_verdict(session_->peer_identity(), attested_peer_);
        if (pv == NET_PEER_ALLOW) {
          pv = member_v;
          member_held = pv != NET_PEER_ALLOW;
        }
      }
      // Everyone here allowed, host included: say so once. Only once the
      // host has named who is here, or an empty room would allow by
      // default. An older host ignores it.
      if (deciding && pv == NET_PEER_ALLOW && members_heard_ &&
          !room_allowed_sent_ && session_->transport()) {
        room_allowed_sent_ = true;
        NET_LOG("[lobby] telling the host we allow everyone in the room\n");
        std::vector<uint8_t> out;
        Net::put_header(out, Net::MSG_ROOM_ALLOWED,
                        (uint8_t)session_->player_id());
        session_->transport()->send_reliable(&out[0], out.size());
      }
      if (deciding) {
        // A lookup still finding out bounds its own wait (NetRoomLookup).
        const bool looking = member_held && look_hold;
        if (pv == NET_PEER_WAIT &&
            (looking || peer_verdict_wait_ms_ < PEER_VERDICT_WAIT_MS)) {
          if (peer_verdict_wait_ms_ == 0)
            NET_LOG("[lobby] holding the bootstrap for the platform's verdict\n");
          // Real time, zero for a sub-ms tick (see NetRoomLookup::update);
          // nonzero marks the wait as begun.
          if (!looking) peer_verdict_wait_ms_ += delta > 0 ? delta : 0;
          if (peer_verdict_wait_ms_ == 0) peer_verdict_wait_ms_ = 1;
          // Holding: fall through to the transport check below, so a link
          // that dies meanwhile takes its usual retry path.
        } else if (pv != NET_PEER_ALLOW) {
          NET_LOG("[lobby] %s refused by platform policy (%s)\n",
                  member_held ? "another player in the room" : "host",
                  pv == NET_PEER_WAIT ? "no verdict" : "refused");
          held_snapshot_.clear();
          mark_room_dead(room_code_);
          forget_dropped_seat(room_code_);
          lookup_.stop();
          delete session_;  // closes the link, so the host frees our seat
          session_ = nullptr;
          if (signal_) {  // see the member refusal above
            signal_->close();
            delete signal_;
            signal_ = nullptr;
          }
          fail_headline_ = member_held ? "CANNOT PLAY WITH SOMEONE HERE"
                                       : "CANNOT PLAY WITH THAT PLAYER";
          set_status("BLOCKED BY PLATFORM POLICY", 2 * STATUS_SHOW_MS);
          screen_ = LobbyFailed;
          return;
        } else if (held_snapshot_.empty()) {
          // Allowed, still in the waiting room: the budget belonged to the
          // check that just finished. A later joiner's check gets its own
          // full PEER_VERDICT_WAIT_MS, not what this one left over.
          if (peer_verdict_wait_ms_ > 0) {
            NET_LOG("[lobby] platform allowed everyone here after %d ms\n",
                    peer_verdict_wait_ms_);
            peer_verdict_wait_ms_ = 0;
          }
        } else {
          if (peer_verdict_wait_ms_ > 0)
            NET_LOG("[lobby] platform allowed the host after %d ms\n",
                    peer_verdict_wait_ms_);
          Save::MemStream in(held_snapshot_);
          held_snapshot_.clear();
          Save::GameState s;
          // Re-reads what the probe above accepted, so it can't fail.
          if (Save::deserialize_game(in, s)) {
            // In: the host admitted us and the platform allowed them, and
            // everyone else the host seated with us.
            net_peer_admitted(attested_peer_);
            members_.admit_allowed();
            NetSession *session = session_;
            session_ = nullptr;
            GLGame *game = new GLGame(s, session, PAD_NONE);
            game->net_room_code_ = room_code_;  // enables client auto-rejoin
            game->net_rejoin_token_ = rejoin_token_;
            game->net_set_worker_session(used_worker_);
            game->net_apply_peer_attestation(attested_peer_);
            // A LAN-door join remembers the host's NAME the way a relay join
            // remembers the code — it is the rejoin identity (round 4).
            game->net_lan_host_name_ = lan_host_name_;
            game->net_apply_extras(in, s);
            // The game keeps checking whoever takes a free seat later
            // (3-4 player rooms), looking newcomers up the same way.
            lookup_.stop();
            game->net_adopt_room_members(members_, room_lookups());
            handed_off_to_game_ = true;  // credential lifetime moves to the game
            request_state_change(game);
            return;
          }
        }
      }
      if (stall_failed || session_->phase() == NetSession::Failed ||
          (session_->transport() && session_->transport()->failed())) {
        if (reconnect_to_waiting_room("link to the host failed")) break;
        if (rejoin_retry_after_session_loss("transport flapped before snapshot"))
          break;
        fail_headline_ = "LOST CONNECTION TO THE HOST";
        set_status("CONNECTION LOST");
        screen_ = LobbyFailed;
      }
      break;
    }

    default:
      break;
  }
}

void NetLobby::draw() {
  glClear(GL_COLOR_BUFFER_BIT);
  glViewport(0, 0, window.x(), window.y());

  // Same drifting perspective starfield as the menu.
  float proj[16];
  mat4_perspective(proj, 90.0f, window.x() / window.y(), 100.0f, 2000.0f);
  for (int wrap = -1; wrap <= 1; wrap++) {
    float vp[16];
    mat4_translate(vp, proj, -viewpoint.x() + wrap * WORLD_W, -viewpoint.y(),
                   0.0f);
    gles2_set_vp(vp);
    starfield->draw_front(viewpoint);
    starfield->draw_rear(viewpoint);
  }

  float hw = window.x() / Overlay::SAFE_AREA_SCALE;
  float hh = window.y() / Overlay::SAFE_AREA_SCALE;
  float ortho[16];
  mat4_ortho(ortho, -hw, hw, -hh, hh, -1.0f, 1.0f);
  gles2_set_vp(ortho);

  // Touch: hoist the header toward the top edge — the soft keyboard eats
  // the bottom half on the code-entry screen, so vertical space is scarce.
  // The chooser and the room screen have no keyboard and spread down the
  // whole screen, so there it spreads with them.
  bool spread_screen = is_touch_mode() &&
                       (screen_ == Choose || screen_ == RoomHost);
  float spread = spread_screen ? TapBand::touch_spread() : 1.0f;
  Typer::draw_centered(0, is_touch_mode() ? 480.0f * spread : 320.0f,
                       "ONLINE CO-OP", 40);

  const int sz = 18, line = 52;
  int y = 120;
  std::vector<std::string> lines;
  // Index into `lines` of the one row that carries the verified tick (the
  // HOSTED BY badge), or -1. The tick is drawn larger than the text, so it
  // can't ride the string — the draw loop needs to know which row it is.
  int verified_line = -1;
  bool blink = (currentTime / 700) % 2 == 0;
  // Re-established below by whichever screen draws them; cleared here so a
  // stale row can never be clicked on a screen that no longer shows it.
  host_peer_line0_ = host_start_line_ = host_anon_line_ = -1;
  host_invite_line_ = -1;

  switch (screen_) {
    case Choose: {
      // Two words, no gloss: HOST and JOIN say what they do, and the
      // explanatory pair under them was two more lines to read on a screen
      // whose whole job is one choice.
      if (is_touch_mode()) {
        // The tap targets are the screen halves (see touch_tap): spread
        // the labels apart and skip the "> " cursor — a desktop cue.
        Typer::draw_centered(0, 210 * spread, "HOST", 44);
        Typer::draw_centered(0, -110 * spread, "JOIN", 44);
        y = -280;
      } else {
        MenuSelect::draw_row(60, "HOST", 26, selection_ == 0);
        MenuSelect::draw_row(-40, "JOIN", 26, selection_ == 1);
        y = -160;
      }
      break;
    }
    case RoomHost:
      if (room_code_.empty()) {
        lines.push_back("CREATING A ROOM");
        if (blink) lines.push_back("PLEASE WAIT");
      } else if (is_touch_mode() && host_manage_ && waiting_room()) {
        // The manage view (FOURPLAYER.md O3, touch pass): the desktop
        // peer rows as a full-screen roster — the main room content is
        // replaced, and the bottom band reads BACK (returning here, not
        // tearing the room down). One block per seated pilot: the name
        // line, then finger-sized KICK / BAN zones (BAN only where a ban
        // would hold — the same net_identity_bannable rule as every other
        // surface). First tap arms ("CONFIRM KICK"), a second on the same
        // zone performs, any other tap disarms: the touch spelling of the
        // desktop two-confirm rule. Geometry from TapBand::roster_* —
        // shared with the in-game host roster.
        char buf[40];
        snprintf(buf, sizeof(buf), "PLAYERS %d/%d", (int)seated_.size() + 1,
                 net_seat_cap());
        Typer::draw_centered(0, TapBand::roster_heading_y(), buf, 24);
        int block = 0;
        for (const SeatedPeer &sp : seated_) {
          if (block >= TapBand::ROSTER_BLOCKS) break;  // cap 4 = 3 peers
          std::string name = seated_display_name(sp);
          char row[48];
          if (name.empty())
            snprintf(row, sizeof(row), "PLAYER %d", sp.seat);
          else
            snprintf(row, sizeof(row), "PLAYER %d - %s", sp.seat,
                     name.c_str());
          Typer::draw_centered(0, TapBand::roster_row_y(block), row, 20);
          bool split = host_row_can_ban(block);
          bool armed_row = manage_armed_session_ == sp.session;
          const char *kick = (armed_row && !manage_armed_ban_)
                                 ? "CONFIRM KICK" : "KICK";
          TapBand::roster_action(block, false, split).draw(kick);
          if (split) {
            const char *ban = (armed_row && manage_armed_ban_)
                                  ? "CONFIRM BAN" : "BAN";
            TapBand::roster_action(block, true, split).draw(ban);
          }
          block++;
        }
        // The admission policy rides the manage view once anyone is
        // seated — beside the pilots it governs, and the same spot the
        // pause roster gives it (TapBand::roster_anon). On the main room
        // screen it sat one finger-width under the MANAGE band (field
        // screenshot, 2026-08-26: two adjacent targets read as one).
        {
          std::string anon = "ALLOW ANONYMOUS PLAYERS   ";
          anon += g_prefs.allow_anonymous ? "YES" : "NO";
          TapBand::roster_anon().draw(anon.c_str());
        }
      } else if (is_touch_mode()) {
        // Spread over the full height under the hoisted header — the
        // default stack hugs the lower half of a phone screen.
        // Sparse on purpose (Glenn): the code + one clipboard/share line
        // say it all, and the LAN line only appears when a joiner is
        // actually mid-exchange.
        bool seated = waiting_room() && !seated_.empty();
        Typer::draw_centered(0, 375 * spread, "ROOM CODE", 20);
        Typer::draw_centered(0, 305 * spread, room_code_.c_str(), 54);
        TapBand share = room_share_band(seated);
        if (net_share_available())
          share.draw("TAP TO SHARE");
        else
          Typer::draw_centered(0, share.y - 10, "COPIED TO CLIPBOARD", 20);
        if (lan_announce_.running() && lan_announce_.peer_engaged())
          Typer::draw_centered(0, -145 * spread + 14,
                               "A LAN PLAYER IS CONNECTING", 14);
        // The count line blinks while the host waits alone; once anyone
        // is seated its row becomes the steady MANAGE band — the way
        // into the roster above (steady like the other bands: a
        // vanishing tap target reads as a dead button mid-blink).
        if (seated) {
          char buf[40];
          snprintf(buf, sizeof(buf), "PLAYERS %d/%d - TAP TO MANAGE",
                   (int)seated_.size() + 1, net_seat_cap());
          room_manage_band().draw(buf);
        } else if (blink) {
          char buf[40];
          if (waiting_room())
            snprintf(buf, sizeof(buf), "WAITING FOR PLAYERS %d/%d",
                     (int)seated_.size() + 1, net_seat_cap());
          else
            snprintf(buf, sizeof(buf), "WAITING FOR PLAYER 2");
          Typer::draw_centered(0, room_row(1, 22).y, buf, 22);
        }
        if (seated) room_start_band().draw("TAP TO START");
        // The host's admission policy, the desktop roster row's touch
        // twin — up BEFORE anyone arrives, which is exactly when a host
        // would set it (the touch lobby simply had no way to see or set
        // it; field, 2026-08-26). Tap toggles (see touch_tap). EMPTY room
        // only: with anyone seated its spot sits one finger-width under
        // the MANAGE band (field screenshot, same day — two adjacent
        // targets read as one), so the row moves into the manage view,
        // beside the pilots it governs.
        if (waiting_room() && seated_.empty()) {
          std::string anon = "ALLOW ANONYMOUS PLAYERS   ";
          anon += g_prefs.allow_anonymous ? "YES" : "NO";
          room_anon_band().draw(anon.c_str());
        }
      } else {
        lines.push_back("ROOM CODE");
        // The waiting room grows a roster under this block (a count line, a
        // row per seated peer, the START row), so lift the code and the
        // list into the dead band under the ONLINE CO-OP header at 320 —
        // the code's glyphs reach ~86 above its anchor, so 140 still clears
        // it. That space is what keeps the roster near full size instead of
        // compressing to fit; the classic pair keeps its exact old layout.
        bool room_list = waiting_room();
        Typer::draw_centered(0, room_list ? 140 : 20, room_code_.c_str(), 48);
        y = room_list ? 20 : -100;
        lines.push_back("COPIED TO CLIPBOARD");
        lines.push_back("");
        // Pushed on the off-phase too (as a blank) — a conditional push
        // here makes every line below it jump each blink.
        if (waiting_room()) {
          // PB-D6 roster: the count line, one row per seated peer (its
          // attested name, else the role label), and the START hint once
          // anyone is in. Rows are pushed unconditionally so the blink
          // phase can't make them jump.
          char buf[48];
          snprintf(buf, sizeof(buf), "WAITING FOR PLAYERS %d/%d",
                   (int)seated_.size() + 1, net_seat_cap());
          lines.push_back(blink ? buf : "");
          host_peer_line0_ = (int)lines.size();  // where the mouse finds them
          for (const SeatedPeer &sp : seated_) {
            // Attested name, late attestation, or the LAN door's offline
            // claim — see seated_display_name (shared with the touch
            // manage view).
            std::string name = seated_display_name(sp);
            if (name.empty())
              snprintf(buf, sizeof(buf), "PLAYER %d - READY", sp.seat);
            else
              snprintf(buf, sizeof(buf), "PLAYER %d - %s", sp.seat,
                       name.c_str());
            // The highlighted row carries the shared cursor marks and says
            // what confirm does to it (these rows have no column geometry,
            // so it is Typer::cursored's string form, not draw_row).
            // The action names the BAN, because a kick is one: the pilot is
            // barred from this room for as long as it exists, and a label
            // reading only KICK left the host with no sign the game could
            // do it at all (field, 2026-08-13).
            int row = (int)(&sp - &seated_[0]);
            std::string line = buf;
            bool can_ban = host_row_can_ban(row);
            bool can_profile = host_row_can_profile(row);
            if (host_sel_ != row) {
              // Every peer row says the actions exist — the whole reason
              // the host could not find them. Only the CURSOR's row says
              // which one is picked (host_ban_ describes that row alone).
              line += "   ";
              if (can_profile) line += "PROFILE / ";
              line += can_ban ? "KICK / BAN" : "KICK";
            } else if (host_row_profile_picked(row)) {
              // The platform's profile card for this player: nothing to
              // arm, and KICK is always one step to the right.
              line = Typer::cursored(line + "   < PROFILE >", true);
            } else {
              // The action the row is offering, with the arrows that swap
              // it — one row, two actions, and which one is armed is never
              // in doubt. Kept short: a row is "PLAYER 4 - " plus a name of
              // up to 24 glyphs before any of this.
              const char *act = host_ban_ ? "BAN" : "KICK";
              line += "   ";
              if (host_kick_armed_ == row) {
                line += "[CONFIRM ";
                line += act;
                line += "]";
              } else if (can_ban || can_profile) {
                line += "< ";
                line += act;
                line += " >";
              } else {
                // No second action to swap to, so no arrows offering one.
                line += "KICK";
              }
              line = Typer::cursored(line, true);
            }
            lines.push_back(line);
          }
          int sel_row = host_row_selected();
          if (!seated_.empty()) {
            lines.push_back("");
            // The start row is the resting selection, so it carries the
            // cursor whenever no peer row is picked; with one picked, this
            // line says what confirm will do to them instead.
            host_start_line_ = (int)lines.size();
            // With a peer picked the row itself says what the keys do
            // ("< KICK >" / "[CONFIRM KICK]"), so this line only has to
            // keep the way out visible.
            // A menu option, named for what it does — no key spelled out
            // and no swapping to a hint about some other row. The cursor
            // says which one confirm answers; that is the whole grammar of
            // every other list in the game.
            lines.push_back(Typer::cursored(
                "START GAME", host_row_kind(sel_row) == HostRowStart));
          }
          // Who may fill the seats that are still empty — the host's call,
          // so it lives with the room, and its twin is the in-game roster's
          // row of the same name. Drawn even with nobody seated: setting it
          // BEFORE anyone arrives is the whole point.
          if (host_invite_offered()) {
            host_invite_line_ = (int)lines.size();
            lines.push_back(Typer::cursored(
                "INVITE FRIENDS", host_row_kind(sel_row) == HostRowInvite));
          }
          host_anon_line_ = (int)lines.size();
          {
            std::string anon = "ALLOW ANONYMOUS PLAYERS   ";
            anon += g_prefs.allow_anonymous ? "YES" : "NO";
            lines.push_back(host_row_kind(sel_row) == HostRowAnon
                                ? Typer::cursored(anon, true)
                                : anon);
          }
        } else {
          lines.push_back(blink ? "WAITING FOR PLAYER 2" : "");
        }
        if (lan_announce_.running() && lan_announce_.peer_engaged())
          lines.push_back("A LAN PLAYER IS CONNECTING");
      }
      break;
    case CodeEntry: {
      std::string slots;
      for (int i = 0; i < NET_ROOM_CODE_LEN; i++) {
        slots += (size_t)i < code_entry_.size() ? code_entry_[i] : '-';
        if (i + 1 < NET_ROOM_CODE_LEN) slots += ' ';
      }
      if (is_touch_mode()) {
        // The soft keyboard covers the lower half of the screen — stack
        // the heading, code and hint in the top half under the hoisted
        // header, with generous spacing. The EXIT TO MENU band at the
        // bottom is under the keyboard here, so the exit lives in the TOP
        // RIGHT instead (see touch_tap) — the centre of the top strip is
        // the ONLINE CO-OP header.
        kBackBand.draw("BACK");
        // LAN host bands under the code slots while hosts are visible
        // (tapped in touch_tap; a mismatched version still taps through
        // to lan_join_selected, which explains instead of joining). No
        // typing hint: the heading + blank slots say it all. With hosts
        // the code block compresses upward so three finger-sized bands
        // fit above the soft keyboard (see kLanBand).
        const std::vector<NetLan::HostInfo> &lh = lan_browse_.hosts();
        float lift = lan_band_lift();
        int fit = lan_bands_fit(lift);
        int show = (int)lh.size() > fit ? fit : (int)lh.size();
        if (show > 0) {
          if (lift > 0.0f) {
            // The measured keyboard reaches above the base band stack
            // (iPhone landscape ~60% coverage) — the heading and code
            // move up so the lifted bands have room underneath. Sit them
            // RELATIVE to the topmost visible band rather than at the
            // worst-case fixed spot: with one host row there is ~100
            // units of free air, and parking the code at the ceiling
            // crowded the ONLINE CO-OP header (field report). Clamped to
            // the old fixed position (345) so a tall keyboard + full
            // band list never pushes into the header.
            const TapBand &low = kLanBand[kLanBandCount - 1];
            float stack_top = (low.y - low.size) + (low.size + low.pad) +
                              lift + (show - 1) * kLanBandSpacing;
            float slots_y = stack_top + 76.0f;  // glyphs reach 2*28 down
            if (slots_y > 345.0f) slots_y = 345.0f;
            Typer::draw_centered(0, slots_y + 50.0f, "ENTER THE ROOM CODE",
                                 12);
            Typer::draw_centered(0, slots_y, slots.c_str(), 28);
          } else {
            // Clear of the ONLINE CO-OP title (glyphs reach ~y 400).
            Typer::draw_centered(0, 375, "ENTER THE ROOM CODE", 14);
            Typer::draw_centered(0, 315, slots.c_str(), 34);
          }
        } else {
          Typer::draw_centered(0, 360, "ENTER THE ROOM CODE", sz);
          Typer::draw_centered(0, 230, slots.c_str(), 48);
        }
        y = 80;
        for (int i = 0; i < show; i++) {
          std::string label =
              lh[i].proto == Net::PROTO_VERSION
                  ? "TAP TO JOIN " + lh[i].name
                  : lh[i].name + " - DIFFERENT VERSION";
          // Bottom-up fill: host 0 takes the LOWEST band.
          lan_band_at(kLanBandCount - show + i, lift).draw(label.c_str());
        }
      } else {
        // Heading + code live in the top half: the Steam Deck's floating
        // keyboard docks over the bottom half of the screen (same reason
        // the touch layout hoists them above the soft keyboard).
        Typer::draw_centered(0, 200, "ENTER THE ROOM CODE", sz);
        Typer::draw_centered(0, 120, slots.c_str(), 48);
        // The LAN rows live in the bottom half, which the Deck's floating
        // keyboard covers — mirror the touch layout's while-typing
        // visibility with a compact line in the free strip above the
        // header (keyboard input is consumed by the keyboard, so joining
        // has to wait for its dismissal anyway).
        if (floating_kb_up_ && !lan_browse_.hosts().empty()) {
          std::string top = "ON THIS NETWORK - " + lan_browse_.hosts()[0].name;
          if (lan_browse_.hosts().size() > 1) top += " +";
          Typer::draw_centered(0, 428, top.c_str(), 12);
          Typer::draw_centered(0, 392, "CLOSE THE KEYBOARD TO JOIN", 9);
        }
        // Controller flow: button hints replace the keyboard hint.
        // Hidden while the Deck's floating keyboard is up — the
        // keyboard IS the input then, and it types plain key events;
        // the first controller event that reaches us proves it was
        // dismissed (it consumes controller input while showing).
        // Drawn directly, not via the shared lines stack (its y sits
        // in the error text): -48 keeps breathing room under the
        // transient status (glyphs to ~-26) (Glenn, Deck, twice).
        // On hardware where the floating keyboard has actually shown
        // (Deck) the picker grid never draws at all — the keyboard is
        // the typing surface and Y re-summons it (Glenn), so the LAN
        // rows take the roomier keyboard-flow spots below instead.
        bool grid = code_entry_grid();
        // The Deck hint omits B - DELETE: the floating keyboard owns
        // typing AND has its own backspace, so a delete key hint is
        // noise there (Glenn). B still backs out of a highlighted LAN
        // row and deletes a typed char — it's just not advertised.
        if (controller_seen_ && !floating_kb_up_) {
          // In the pad's own vocabulary and, under Steam Input, its own
          // layout (pad.h): a DualShock pilot reads shapes, not letters
          // that pad doesn't print, and a remapped pad reads its remap.
          char keys[96];
          if (floating_kb_available_)
            snprintf(keys, sizeof(keys), "%s - PASTE   %s - KEYBOARD",
                     Typer::button_text(pad_action_label_any(PAD_ACT_PASTE)).c_str(),
                     Typer::button_text(pad_action_label_any(PAD_ACT_KEYBOARD)).c_str());
          else
            snprintf(keys, sizeof(keys), "%s - TYPE   %s - DELETE   %s - PASTE",
                     Typer::button_text(pad_action_label_any(PAD_ACT_CONFIRM)).c_str(),
                     Typer::button_text(pad_action_label_any(PAD_ACT_BACK)).c_str(),
                     Typer::button_text(pad_action_label_any(PAD_ACT_PASTE)).c_str());
          Typer::draw_centered(0, -48, keys, sz);
        }
        if (grid) {
          draw_picker();
          // LAN host rows under the picker grid (grid bottom ~ -204):
          // walking down off the grid's last row highlights them, A
          // joins, B backs out (see controller()).
          // Between the picker's second row (bottoms ~ -248) and the
          // EXIT TO MENU band text at -420.
          const std::vector<NetLan::HostInfo> &lh = lan_browse_.hosts();
          int show = lan_rows_shown();
          if (show > 0) {
            Typer::draw_centered(0, -262, "ON THIS NETWORK", 9);
            for (int i = 0; i < show; i++) {
              std::string row = lh[i].name;
              if (lh[i].proto != Net::PROTO_VERSION)
                row += " - DIFFERENT VERSION";
              MenuSelect::draw_row(lan_desktop_row_band(i, true).y, row,
                                   lan_sel_ == i ? 14 : 11, lan_sel_ == i);
            }
            // The keyboard flow's join hint in the pad's vocabulary
            // (Glenn, Deck). The status line moved to the top half for
            // this layout, so the 2-row stack can reach down here
            // freely (bottom ~ -376, clear of the band text at -420).
            const std::string join =
                "UP/DOWN AND " +
                Typer::button_text(pad_action_label_any(PAD_ACT_CONFIRM)) +
                " TO JOIN";
            Typer::draw_centered(0, -296.0f - (float)show * 32.0f,
                                 join.c_str(), 8);
          }
        } else {
          // LAN host rows clear of the header (y=320) and heading/code
          // (200/120) above; up/down moves the highlight (arrows or
          // pad — see keyboard()/picker_nav), Enter or A joins.
          const std::vector<NetLan::HostInfo> &lh = lan_browse_.hosts();
          int show = lan_rows_shown();
          if (show > 0) {
            Typer::draw_centered(0, -110, "ON THIS NETWORK", 12);
            for (int i = 0; i < show; i++) {
              std::string row = lh[i].name;
              if (lh[i].proto != Net::PROTO_VERSION)
                row += " - DIFFERENT VERSION";
              MenuSelect::draw_row(lan_desktop_row_band(i, false).y, row,
                                   lan_sel_ == i ? 18 : 14, lan_sel_ == i);
            }
            // 14 extra under the last row: a SELECTED row's size-18
            // glyphs reach ~36 below their anchor, which left the hint
            // nearly touching the name (Glenn's screenshot).
            char join[64];
            snprintf(join, sizeof(join), "UP/DOWN AND %s TO JOIN",
                     controller_seen_
                         ? Typer::button_text(pad_action_label_any(PAD_ACT_CONFIRM)).c_str()
                         : "ENTER");
            Typer::draw_centered(0, -174.0f - (float)show * 46.0f, join, 10);
          }
        }
      }
      break;
    }
    case RoomJoining:
      if (rejoin_mode_ && !cold_invite_) {
        // Honest about what's happening: the room survives the host's
        // socket for the reclaim grace window and we're waiting to see if
        // the host resumes — this is not a stuck join. The countdown is
        // the rejoin budget (ticks continuously; see the retry loop). A
        // cold invite has no such wait, so it falls to the plain
        // "JOINING THE ROOM" else below.
        lines.push_back("WAITING FOR THE HOST TO COME BACK");
        char left[40];
        snprintf(left, sizeof(left), "GIVING UP IN %d",
                 rejoin_budget_ms_ > 0 ? rejoin_budget_ms_ / 1000 + 1 : 0);
        lines.push_back(left);
        // LAN rejoin: the browse is live the whole wait, so show what it
        // hears. The remembered name still auto-joins the instant it
        // reappears; the rows are the manual escape hatch for a host
        // that comes back under a DIFFERENT name (re-signed into Game
        // Center, or the beacon renamed in the tap-vs-rename window) —
        // or for joining someone else instead of riding out the budget.
        // Same layout and inputs as the CodeEntry rows (tap bands on
        // touch, highlight + Enter/A elsewhere — see lan_rejoin_browsing
        // in confirm/nav_input/touch_tap).
        if (lan_rejoin_ && !lan_joining_) {
          const std::vector<NetLan::HostInfo> &lh = lan_browse_.hosts();
          if (is_touch_mode()) {
            float lift = lan_band_lift();
            int fit = lan_bands_fit(lift);
            int show = (int)lh.size() > fit ? fit : (int)lh.size();
            if (show > 0) y = -120;  // the bands own the y 49..225 strip
            for (int i = 0; i < show; i++) {
              std::string label =
                  lh[i].proto == Net::PROTO_VERSION
                      ? "TAP TO JOIN " + lh[i].name
                      : lh[i].name + " - DIFFERENT VERSION";
              lan_band_at(kLanBandCount - show + i, lift).draw(label.c_str());
            }
          } else {
            int show = lan_rows_shown();
            if (show > 0) {
              Typer::draw_centered(0, -110, "ON THIS NETWORK", 12);
              for (int i = 0; i < show; i++) {
                std::string row = lh[i].name;
                if (lh[i].proto != Net::PROTO_VERSION)
                  row += " - DIFFERENT VERSION";
                MenuSelect::draw_row(lan_desktop_row_band(i, false).y, row,
                                     lan_sel_ == i ? 18 : 14, lan_sel_ == i);
              }
              const std::string join =
                  "UP/DOWN AND " +
                  (controller_seen_
                       ? Typer::button_text(
                             pad_action_label_any(PAD_ACT_CONFIRM))
                       : std::string("ENTER")) +
                  " TO JOIN";
              Typer::draw_centered(0, -174.0f - (float)show * 46.0f,
                                   join.c_str(), 10);
            }
          }
        }
      } else if (lan_joining_) {
        lines.push_back(("JOINING " + lan_host_name_).c_str());
        lines.push_back("ON THIS NETWORK");
        if (blink) lines.push_back("PLEASE WAIT");
      } else {
        lines.push_back("JOINING THE ROOM");
        if (blink) lines.push_back("PLEASE WAIT");
      }
      break;
    case HostGathering:
      lines.push_back("PREPARING YOUR INVITE CODE");
      if (blink) lines.push_back("PLEASE WAIT");
      break;
    case HostWaitAnswer:
      lines.push_back("INVITE CODE COPIED");
      lines.push_back("SEND IT TO YOUR FRIEND");
      lines.push_back("V - PASTE THEIR REPLY");
      lines.push_back("");
      lines.push_back("C - COPY THE INVITE AGAIN");
      if (lan_announce_.running() && lan_announce_.peer_engaged())
        lines.push_back("A LAN PLAYER IS CONNECTING");
      break;
    case JoinWaitOffer:
      lines.push_back("GET THE INVITE FROM YOUR HOST");
      lines.push_back("");
      lines.push_back("V - PASTE THE INVITE CODE");
      break;
    case JoinGathering:
      lines.push_back("PREPARING YOUR REPLY CODE");
      if (blink) lines.push_back("PLEASE WAIT");
      break;
    case WaitConnect:
      if (hosting_) {
        char waited[48];
        snprintf(waited, sizeof(waited), "CONNECTING %d", connect_wait_ms_ / 1000);
        lines.push_back(waited);
      } else if (signal_) {
        // Room flow: everything is automatic from here.
        lines.push_back("FOUND THE HOST");
        if (blink) lines.push_back("CONNECTING");
      } else {
        lines.push_back("REPLY CODE COPIED TO CLIPBOARD");
        lines.push_back("SEND IT BACK TO THE HOST");
        lines.push_back("");
        // Blank on the off-phase so the COPY hint below doesn't jump.
        lines.push_back(blink ? "WAITING FOR CONNECTION" : "");
        lines.push_back("");
        lines.push_back("C - COPY THE REPLY AGAIN");
      }
      break;
    case Connected: {
      // Only the joiner sees this screen — a moment on the classic pair
      // (handshake to first snapshot), the whole waiting-room period on a
      // multi-seat room, so the seat is the WELCOME-assigned one, not a
      // hardcoded 2 (a seat-3 joiner stared at "YOU ARE PLAYER 2" for
      // minutes otherwise). A legacy/pre-handshake blank falls back to 2.
      lines.push_back("CONNECTED!");
      {
        int seat = session_ ? session_->player_id() : 0;
        if (seat < 2) seat = 2;
        char seat_buf[24];
        snprintf(seat_buf, sizeof(seat_buf), "YOU ARE PLAYER %d", seat);
        lines.push_back(seat_buf);
      }
      // The host's identity badge from the WELCOME append ("HOSTED BY
      // GLENN - STEAM"; a nameless host is player 1, "HOSTED BY
      // PLAYER 1 - DESKTOP"); a legacy host draws exactly the old screen.
      std::string badge;
      bool badge_verified = false;
      if (session_) {
        NetIdentity host_id = session_->peer_identity();  // claimed (WELCOME)
        net_apply_attested(host_id, attested_peer_);       // worker overlay
        NetIdentityCtx ctx = used_worker_ ? NET_ID_ONLINE : NET_ID_OFFLINE;
        badge = net_identity_badge_or(host_id, "PLAYER 1", ctx,
                                      &badge_verified);
      }
      if (!badge.empty()) {
        if (badge_verified) verified_line = (int)lines.size();
        lines.push_back("HOSTED BY " + badge);
      }
      // The platform's profile card for the host, where it has one and
      // expects the game to offer it (net_policy.h). It makes this screen
      // a two-row ladder with the exit band under it: the cursor opens on
      // this row (a stray confirm never leaves the room) and walks down
      // onto BACK TO MENU, since a drawn row the cursor cannot reach looks
      // broken (kit105, 2026-12-25).
      joiner_profile_line_ = -1;
      if (joiner_profile_offered()) {
        joiner_profile_line_ = (int)lines.size();
        lines.push_back(Typer::cursored("VIEW PROFILE", joiner_sel_ == 0));
      } else {
        joiner_sel_ = 0;  // no ladder: the next one opens on the profile
      }
      lines.push_back("");
      // What the joiner is actually waiting for is the host pressing START —
      // "THE HOST'S WORLD" described the snapshot they'd receive, which is
      // machinery, not the thing that has to happen next.
      if (blink) lines.push_back("WAITING FOR HOST START");
      break;
    }
    case LobbyFailed: {
      lines.push_back(fail_headline_);
      lines.push_back("");
      // A sign-in screen answers confirm with the platform's sign-in, so
      // it says so; a pad pilot reads the pad's confirm button, not ENTER.
      const bool sign_in =
          policy_blocked_ && policy_reason_ == NET_ONLINE_REFUSED_SIGN_IN;
      if (is_touch_mode()) {
        lines.push_back(sign_in ? "TAP TO SIGN IN" : "TAP TO TRY AGAIN");
      } else {
        lines.push_back((controller_seen_
                             ? Typer::button_text(pad_action_label_any(PAD_ACT_CONFIRM))
                             : std::string("ENTER")) +
                        (sign_in ? " - SIGN IN" : " - TRY AGAIN"));
      }
      break;
    }
  }

  // Fit the list above the BACK TO MENU band instead of walking into it.
  // Every screen here used a fixed 52-unit spacing from a fixed origin,
  // which was fine while the lists were a known handful of rows — but the
  // waiting room's roster GROWS with the room (a count line, one row per
  // seated peer, and the START row), so at 2/4 "ENTER - START GAME" landed
  // on top of the band, and a full room would have run off the screen
  // (field: "all the lobby text overlaps"). Shrink the step and the text
  // together, only when the list is genuinely too long, so short screens
  // keep their exact layout.
  int line_h = line, line_sz = sz;
  int rows = (int)lines.size() - 1;
  // Leaves room for the status line BELOW the list and the band below that.
  const int kListBottom = -300;
  if (rows > 0 && y - rows * line_h < kListBottom) {
    float fit = (float)(y - kListBottom) / (float)(rows * line_h);
    line_h = (int)(line_h * fit);
    line_sz = (int)(sz * fit);
    if (line_sz < 10) line_sz = 10;  // never shrink past legibility
  }
  // What the hit-test reads (see list_row_at): the layout as DRAWN, after
  // the fit shrink above.
  list_origin_y_ = y;
  list_line_h_ = line_h;
  list_line_sz_ = line_sz;
  list_rows_ = (int)lines.size();
  // Published on change (NEWTONIA_NET_DEBUG): the shrink means these numbers
  // move as the roster grows, so anything outside this file that needs to
  // know where a row IS — a headless driver aiming a click, a field report
  // about a mis-hit — should read them rather than re-deriving the formula
  // and drifting from it (which is exactly how nseat_lobby_mouse.sh started
  // clicking the wrong row when this list gained one).
  {
    static int last[5] = {0, 0, 0, 0, 0};
    int now5[5] = {(int)y, line_h, line_sz, (int)lines.size(), host_start_line_};
    if (memcmp(last, now5, sizeof last) != 0) {
      memcpy(last, now5, sizeof last);
      NET_LOG("[lobby] list geom origin=%d step=%d size=%d rows=%d start=%d anon=%d\n",
              (int)y, line_h, line_sz, (int)lines.size(), host_start_line_,
              host_anon_line_);
    }
  }
  for (size_t i = 0; i < lines.size(); i++) {
    if (!lines[i].empty())
      Typer::draw_centered_verified(0, y - (int)i * line_h, lines[i].c_str(),
                                    line_sz, (int)i == verified_line);
  }

  // (The joiner waiting screens used to add a CANCEL band above the
  // return band; both exits stacked read as clutter — EXIT TO MENU is
  // the one universal exit, and an empty join screen is two taps away.)

  // The rejoin wait's persistent heading + countdown already say
  // everything the transient status could ("RECONNECTING", "ROOM
  // FOUND..."); two WAITING lines just read as clutter. Errors go to
  // LobbyFailed, so nothing informative is lost.
  // A pending invite has its own line instead of a timed status: it
  // shows for as long as the invite waits, ahead of whatever transient
  // status (RECONNECTING on a retry frame) would take the spot, and on the
  // rejoin wait too, where it is news — it says how to take it.
  bool invite_notice = invite_noted_ && Invites::has_pending();
  bool status_redundant = rejoin_mode_ && screen_ == RoomJoining;
  if (invite_notice ||
      (status_ms_ > 0 && !status_.empty() && !status_redundant)) {
    // Touch code entry: the usual status spot is behind the soft
    // keyboard; tuck it under the hint line instead.
    // CodeEntry hoists the status out of the bottom half on touch (soft
    // keyboard) AND in the controller layout (picker + LAN rows + join
    // hint own the space down to ~-376); it sits in the gap between the
    // code slots (glyphs to 24) and the button-hint line at -48 — low in
    // that gap, since at size 15 it descends to ~-26 and y 20 grazed the
    // code glyphs (Glenn, Deck).
    // Everywhere else it hangs one step BELOW the list rather than at a
    // fixed -320: the waiting room's roster reaches further down as the
    // room fills, and "A PLAYER IS CONNECTING" — which fires exactly when
    // a joiner arrives — landed straight on "ENTER - START GAME" (field).
    // Clamped so it never rises above its classic spot on a short screen,
    // and never drops into the BACK TO MENU band.
    int sy;
    if (screen_ == CodeEntry && (is_touch_mode() || controller_seen_)) {
      sy = 4;
    } else {
      sy = (lines.empty() ? y : y - rows * line_h) - line_h;
      if (sy > -320) sy = -320;
      if (sy < -360) sy = -360;
      if (spread_screen) sy = (int)(sy * spread);
    }
    Typer::draw_centered(
        0, sy,
        invite_notice ? "INVITE RECEIVED - LEAVE THIS ROOM TO JOIN IT"
                      : status_.c_str(),
        15);
  }

  // Touch: the bottom strip is a tap zone (see touch_tap). Desktop: on the
  // Choose screen the band is also the third selectable row (HOST / JOIN /
  // exit), and on the rejoin wait it is the screen's ONE menu row — always
  // cursored, because confirm answers it there (unless a LAN host row
  // holds the highlight, where Enter joins that row instead). The other
  // lobby screens have no selection ladder, so their band is a plain
  // (unselected) label — still tappable, and Esc still works everywhere.
  bool band_armed =
      (screen_ == Choose && selection_ == 2) ||
      (rejoin_mode_ && screen_ == RoomJoining &&
       !(lan_rejoin_browsing() && lan_sel_ >= 0)) ||
      // ...and the waiting room, whose ladder walks down onto it: a drawn
      // row the cursor cannot reach is a row that looks broken (field,
      // 2026-08-13). Esc still leaves from anywhere on the screen.
      (screen_ == RoomHost && waiting_room() &&
       host_row_kind(host_row_selected()) == HostRowExit) ||
      // ...and a joiner's waiting screen once it has a row of its own
      // (VIEW PROFILE): the band is the second row of that ladder.
      (joiner_profile_offered() && joiner_sel_ == 1);
  // In the touch manage view the band pops one level (back to the room
  // screen) instead of tearing the room down, and the label says so —
  // the AUDIO sub-screen's "BACK TO OPTIONS" convention.
  bool manage_view = is_touch_mode() && host_manage_ && screen_ == RoomHost &&
                     waiting_room() && !room_code_.empty();
  lobby_exit_band().draw(
      is_touch_mode()
          ? Typer::cursored(manage_view ? "BACK" : "EXIT TO MENU", true)
                .c_str()
          : Typer::cursored("BACK TO MENU", band_armed).c_str(),
      currentTime);
}

void NetLobby::keyboard(unsigned char key, int x, int y) {
  (void)x;
  (void)y;
  // Fresh-press ledger for keyboard_up's confirm gate (see there).
  nav_pressed_.insert(nav_key(key));
  // Code entry happens on key-down: this is where real characters arrive
  // on every platform (GLUT char events, SDL_TEXTINPUT on mobile). The
  // key-up path must NOT also feed the code field — Android's touch layer
  // synthesizes key-ups ('p' from the pause zone, '\r' from taps) that
  // would otherwise leak stray characters into it.
  if (screen_ != CodeEntry) return;
  // Touch synthesizes '\r' on finger-down too, and a full code auto-joins,
  // so Enter is meaningless there — it would only flash the length hint.
  if (is_touch_mode() && (key == '\r' || key == '\n')) return;
  // Deck: a Steam-shortcut keyboard summon is invisible (Steamworks has
  // no SHOWN callback — Y is the observable path), but its keystrokes
  // are not: a typed character arriving while the controller layout is
  // up, on hardware where the floating keyboard has shown, means an OSD
  // is open over it. Flip on the first keystroke. Never fires on
  // desktop — floating_kb_available_ only latches where the keyboard
  // really shows.
  if (controller_seen_ && floating_kb_available_ && !floating_kb_up_ &&
      !is_touch_mode()) {
    bool typed = (key >= 'a' && key <= 'z') || (key >= 'A' && key <= 'Z') ||
                 (key >= '0' && key <= '9') || key == 8 || key == 127;
    if (typed) floating_kb_up_ = true;
  }
  // Arrow keys (128+GLUT specials — code entry ignores them, so the
  // keys were free; deliberately NOT nav_key-translated, which would
  // turn them into W/A/D code letters).
  if (!is_touch_mode() && controller_seen_ && !floating_kb_up_) {
    // The picker is showing: arrows drive the same grid+LAN-row
    // navigation the pad does, and Enter acts like the pad's A —
    // type the highlighted character, or join a highlighted host.
    // Direct typing/backspace still work through code_entry_key.
    switch (key) {
      case 128 + 100: picker_nav('a'); return;  // left
      case 128 + 101: picker_nav('w'); return;  // up
      case 128 + 102: picker_nav('d'); return;  // right
      case 128 + 103: picker_nav('s'); return;  // down
    }
    if (key == '\r' || key == '\n') {
      controller_confirm();
      return;
    }
  } else if (!is_touch_mode() && lan_rows_shown() > 0) {
    // No picker (pure keyboard flow): up/down moves the highlight
    // between the discovered hosts and the code field (-1).
    int n = lan_rows_shown();
    if (key == 128 + 101) {  // up: code field wraps to the last row
      lan_sel_ = (lan_sel_ <= -1) ? n - 1 : lan_sel_ - 1;
      return;
    }
    if (key == 128 + 103) {  // down: past the last row = code field
      lan_sel_ = (lan_sel_ >= n - 1) ? -1 : lan_sel_ + 1;
      return;
    }
  }
  code_entry_key(key);
}

// Room-code typing: letters/digits from the code alphabet, backspace,
// Enter to submit. Runs INSTEAD of the shortcut keys — V, C and W are
// all valid code characters.
void NetLobby::code_entry_key(unsigned char key) {
  if (key == '\r' || key == '\n') {
    if (lan_sel_ >= 0) {  // a LAN host row is highlighted: join it
      lan_join_selected();
      return;
    }
    confirm();
    return;
  }
  if (key == 8 || key == 127) {  // backspace / delete
    if (!code_entry_.empty()) code_entry_.erase(code_entry_.size() - 1);
    return;
  }
  // Hidden TURN-test hook: codes never contain 0, so a leading zero arms
  // a relay-only join instead of feeding the code field. Two same-device
  // instances (the one-phone test, see TESTING.md) otherwise always pick
  // the direct ICE path and the relay goes unexercised.
  if (key == '0' && code_entry_.empty()) {
    s_join_force_relay = !s_join_force_relay;
    set_status(s_join_force_relay ? "RELAY-ONLY JOIN ARMED (TEST)"
                                  : "RELAY-ONLY JOIN DISARMED",
               8000);
    return;
  }
  bool alnum = (key >= 'a' && key <= 'z') || (key >= 'A' && key <= 'Z') ||
               (key >= '0' && key <= '9');
  if (code_entry_.size() < (size_t)NET_ROOM_CODE_LEN &&
      net_room_code_char_ok((char)key)) {
    char c = (char)key;
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    code_entry_ += c;
    // Codes are fixed-length: join the moment the last slot fills.
    if (code_entry_.size() == (size_t)NET_ROOM_CODE_LEN) confirm();
  } else if (alnum && code_entry_.size() < (size_t)NET_ROOM_CODE_LEN) {
    // Deliberately absent from the code alphabet: 0/O, 1/I and 5/S are
    // confusable in the game font, F is the fullscreen key. Say so
    // instead of silently eating the keystroke.
    set_status("CODES NEVER USE 0 I OR F");
  }
}

void NetLobby::keyboard_up(unsigned char key, int x, int y) {
  (void)x;
  (void)y;
  key = nav_key(key);  // arrows navigate like WASD
  if (key == 27) {
    leave_to_menu();
    return;
  }
  // Touch platforms synthesize key-ups from finger zones ('p', '\r', ' ',
  // 'x'); touch_tap() owns all lobby interaction there, so acting on keys
  // here would double-handle taps (and corrupt the code field). Controller
  // input still works: it arrives via controller() -> nav_input directly.
  if (is_touch_mode()) return;
  // Code characters are consumed on key-down in keyboard(); swallowing
  // them here keeps V/C/W/S shortcuts from also firing while typing.
  if (screen_ == CodeEntry) return;
  // A confirm release acts only if its PRESS landed in this lobby
  // (nav_pressed_, recorded in keyboard()): the auto-rejoin hand-off
  // arrives mid-fight, so a fire key held through the disconnect used to
  // release HERE — onto the rejoin wait, where confirm exits — and threw
  // the rejoin away (field, 2026-08-08). Esc stays immediate: it is not
  // a gameplay-hold key, and in-game it already meant "leave".
  bool fresh = nav_pressed_.erase(key) > 0;
  if (MenuSelect::is_confirm(key) && !fresh) return;
  nav_input(key);
}

// The single lobby decision ladder (see net_lobby.h) — everything that
// navigates off the CodeEntry screen lands here exactly once.
void NetLobby::nav_input(unsigned char key) {
  if (MenuSelect::is_back(key)) {
    // The touch manage view pops one level (Android back / Esc under
    // forced touch), never straight out of the room.
    if (screen_ == RoomHost && host_manage_) {
      host_manage_ = false;
      manage_disarm();
      return;
    }
    // On the waiting room's roster, back means "out of this row" first.
    // The screen labels it BACK, but leave_to_menu() tears the whole room
    // down (every seated peer dropped, the code dead) — a destructive
    // action behind a key that reads as a step backwards. The in-game
    // roster already disarms here; this is its lobby twin.
    if (screen_ == RoomHost && waiting_room() &&
        (host_kick_armed_ >= 0 || host_sel_ >= 0)) {
      if (host_kick_armed_ >= 0) host_kick_armed_ = -1;
      else host_sel_ = -1;
      return;
    }
    leave_to_menu();
    return;
  }
  if (MenuSelect::is_confirm(key)) {
    confirm();
    return;
  }
  if (screen_ == Choose) {
    // Three rows: HOST, JOIN, and the exit band (selectable like the menu
    // screens' bands — confirm on it leaves to the menu).
    if (MenuSelect::move(key, selection_, 3)) return;
  } else if (lan_rejoin_browsing()) {
    // lo = -1: the highlight can walk off the top of the list to "nothing
    // selected", which is where the rejoin wait sits until a host is picked.
    if (MenuSelect::move_within(key, lan_sel_, -1, lan_rows_shown() - 1))
      return;
  } else if (screen_ == RoomHost && waiting_room()) {
    // Walk the rows in DRAWN order (peers, START, the policy row) and map
    // back: stepping the raw peer index ran the cursor backwards, because
    // the trailing rows are drawn UNDERNEATH the peers — down off START
    // jumped to the top peer (field, 2026-08-13).
    int visual = host_row_selected();
    if (MenuSelect::move(key, visual, host_row_count())) {
      host_row_select(visual);
      return;
    }
    if (MenuSelect::is_left(key) || MenuSelect::is_right(key)) {
      if (host_row_kind(visual) == HostRowAnon) {
        toggle_allow_anonymous();
        return;
      }
      // Left/right on a peer row chooses KICK or BAN (the mid-game roster's
      // twin, GLGame::roster_nav) — BAN only where a ban would hold.
      // Where the platform has a profile for the player (net_policy.h) the
      // row has a third action, left of KICK: PROFILE, KICK, BAN, one step
      // per press.
      if (host_sel_ >= 0) {
        if (MenuSelect::is_right(key)) {
          if (host_row_profile_picked(host_sel_)) host_profile_ = false;
          else host_ban_ = host_row_can_ban(host_sel_);
        } else {
          if (host_ban_) host_ban_ = false;
          else host_profile_ = host_row_can_profile(host_sel_);
        }
        host_kick_armed_ = -1;  // changing the action disarms
        return;
      }
    }
  } else if (joiner_profile_offered()) {
    // The joiner's waiting screen: VIEW PROFILE, then the exit band.
    const int was = joiner_sel_;
    if (MenuSelect::move(key, joiner_sel_, 2)) {
      if (joiner_sel_ != was)
        NET_LOG("[lobby] joiner's cursor on %s\n",
                joiner_sel_ == 1 ? "BACK TO MENU" : "VIEW PROFILE");
      return;
    }
  }
  switch (key) {
    case 'v':
    case 'V':
      start_paste();
      break;
    case 'c':
    case 'C':
      copy_local_description();
      break;
    default:
      break;
  }
}

// One navigation model for the picker grid + the LAN host rows under
// it, spoken in logical wasd. Fed by BOTH the controller translator
// (dpad/stick) and the keyboard arrow keys — the picker shows whenever
// a controller has been seen, but a player with both devices in reach
// uses either, and the arrows previously did nothing there (Glenn).
void NetLobby::picker_nav(unsigned char key) {
  // Deck (floating keyboard proven): there is no picker grid — the
  // keyboard types, so up/down just walk the code field (-1) and the
  // LAN host rows, and left/right mean nothing (Glenn).
  if (floating_kb_available_) {
    MenuSelect::move_within(key, lan_sel_, -1, lan_rows_shown() - 1);
    return;
  }
  switch (key) {
    case 'w':
      if (lan_sel_ >= 0) lan_sel_--;  // -1 = back onto the grid
      else picker_move(0, -1);
      break;
    case 's':
      if (lan_sel_ >= 0) {
        if (lan_sel_ < lan_rows_shown() - 1) lan_sel_++;
      } else if (lan_rows_shown() > 0 && picker_on_bottom_row()) {
        lan_sel_ = 0;  // walk off the grid into the rows
      } else {
        picker_move(0, 1);
      }
      break;
    case 'a':
      if (lan_sel_ < 0) picker_move(-1, 0);
      break;
    case 'd':
      if (lan_sel_ < 0) picker_move(1, 0);
      break;
    default:
      break;
  }
}

// Wraps the picker selection through the alphabet: dx walks the strip
// (wrapping row to row), dy jumps a row keeping the column.
void NetLobby::picker_move(int dx, int dy) {
  int n = (int)strlen(NET_ROOM_CODE_ALPHABET);
  if (dx) picker_index_ = (picker_index_ + dx + n) % n;
  if (dy) {
    int rows = (n + PICKER_COLS - 1) / PICKER_COLS;
    int row = (picker_index_ / PICKER_COLS + dy + rows) % rows;
    picker_index_ = row * PICKER_COLS + picker_index_ % PICKER_COLS;
    if (picker_index_ >= n) picker_index_ = n - 1;  // short last row
  }
}

// A / right trigger: on CodeEntry it types the picker's character (the
// join fires automatically when the last slot fills, same as typing);
// everywhere else it is ENTER.
void NetLobby::controller_confirm() {
  // Touch platforms never draw the picker (the soft keyboard owns code
  // entry there), so a paired controller must not type from it blind.
  if (screen_ == CodeEntry && !is_touch_mode()) {
    if (lan_sel_ >= 0) {  // a LAN host row is highlighted: join it
      lan_join_selected();
      return;
    }
    // Deck: no picker to type from — A acts like Enter on the typed
    // code (join on full, length hint otherwise).
    if (floating_kb_available_) {
      confirm();
      return;
    }
    code_entry_key((unsigned char)NET_ROOM_CODE_ALPHABET[picker_index_]);
    return;
  }
  confirm();
}

// The picker's last (possibly short) row — walking down off it enters
// the LAN host rows drawn underneath.
bool NetLobby::picker_on_bottom_row() const {
  int n = (int)strlen(NET_ROOM_CODE_ALPHABET);
  int rows = (n + PICKER_COLS - 1) / PICKER_COLS;
  return picker_index_ / PICKER_COLS == rows - 1;
}

// How many LAN host rows the current screen draws — the picker layout
// fits 2 under the grid; the keyboard layout AND the Deck's gridless
// controller layout (floating keyboard proven, rows in the same
// roomier spots) fit 3. Draw and selection both use this so the
// highlight can never land on an invisible host.
int NetLobby::lan_rows_shown() const {
  int n = (int)lan_browse_.hosts().size();
  int cap = (controller_seen_ && !floating_kb_available_) ? 2 : 3;
  return n > cap ? cap : n;
}

// CodeEntry draws the controller picker grid (with its compact LAN rows)
// only when a pad has been seen and no floating keyboard is up or proven;
// everywhere else the keyboard layout's roomier rows draw. The mouse
// hit-test keys off the same flag (see touch_tap's CodeEntry case).
bool NetLobby::code_entry_grid() const {
  return controller_seen_ && !floating_kb_up_ && !floating_kb_available_;
}

void NetLobby::controller(SDL_Event event) {
  // Only real controller events prove a pad: platform loops (web_main's
  // default case in particular) forward OTHER unhandled event types
  // through here too, and those must not summon the picker.
  if (event.type == SDL_CONTROLLERBUTTONDOWN ||
      event.type == SDL_CONTROLLERAXISMOTION) {
    controller_seen_ = true;
    // The Deck's floating keyboard consumes BUTTON input while it is
    // showing, so a button press reaching us proves it was dismissed and
    // the picker may come back. AXIS events do NOT count: stick drift
    // and gyro noise stream through the keyboard continuously, and
    // clearing on them brought the picker back underneath it within
    // milliseconds ("both keyboards are showing"). A deliberate hard
    // flick past the nav threshold also counts as proof.
    if (event.type == SDL_CONTROLLERBUTTONDOWN ||
        (event.type == SDL_CONTROLLERAXISMOTION &&
         (event.caxis.value > NAV_STICK_ON || event.caxis.value < -NAV_STICK_ON)))
      floating_kb_up_ = false;
  }

  // X (paste) and Y (copy) are lobby shortcuts on every screen, not nav.
  if (event.type == SDL_CONTROLLERBUTTONDOWN) {
    if (event.cbutton.button == SDL_CONTROLLER_BUTTON_X) {
      // CodeEntry advertises X - PASTE: re-run the clipboard CODE read
      // as an explicit paste. start_paste() is the manual flow's SDP
      // blob path and ignores a bare room code.
      if (screen_ == CodeEntry) {
        code_entry_.clear();  // the pasted code replaces partial typing
        code_clip_explicit_ = true;
        code_clip_pending_ = true;
        net_clipboard_read_start();
      } else {
        start_paste();
      }
      return;
    }
    if (event.cbutton.button == SDL_CONTROLLER_BUTTON_Y) {
      // Deck: Y re-summons the floating keyboard on CodeEntry (its copy
      // meaning is useless there — nothing local to copy yet). Steam
      // has no keyboard-SHOWN callback, so a Steam+X summon leaves the
      // layout stuck in controller mode (Glenn); Y routes the summon
      // through the game so the mode toggles reliably both ways.
      if (screen_ == CodeEntry && floating_kb_available_ &&
          !is_touch_mode()) {
        floating_kb_up_ = code_entry_keyboard(true);
        return;
      }
      copy_local_description();
      return;
    }
  }

  // CodeEntry keeps its richer pad semantics, but the raw dpad/stick/
  // trigger decoding (and its arm/release hysteresis) is the shared
  // translator's job — the picker just remaps the logical keys: w/a/s/d
  // drive the character grid, Enter (A or the right trigger — the in-game
  // fire button, what a Steam Deck player reaches for) types the picker's
  // character, Esc (B/Back) deletes before it backs out. Sharing the
  // translator also shares its latches, so a stick held across the
  // Choose→CodeEntry transition stays armed instead of double-stepping.
  if (screen_ == CodeEntry) {
    if (event.type == SDL_CONTROLLERBUTTONDOWN &&
        event.cbutton.button == SDL_CONTROLLER_BUTTON_B &&
        !is_touch_mode() && lan_sel_ >= 0) {
      // B steps back out of the LAN host rows before it deletes/leaves.
      lan_sel_ = -1;
      return;
    }
    if (event.type == SDL_CONTROLLERBUTTONDOWN &&
        event.cbutton.button == SDL_CONTROLLER_BUTTON_B &&
        !is_touch_mode() && !code_entry_.empty()) {
      // Console convention: B deletes while there is something to delete,
      // and only backs out of an empty code field (non-touch only — the
      // soft keyboard owns code entry on touch).
      code_entry_key(8);
      return;
    }
    if (event.type == SDL_CONTROLLERBUTTONDOWN &&
        event.cbutton.button == SDL_CONTROLLER_BUTTON_START)
      return;  // Start is not a picker key (A/RT type, and joins on full)
    // LAN host rows sit BELOW the picker grid (max 2 drawn): walking down
    // off the grid's bottom row enters them, up from the top row returns
    // to the grid, A joins the highlighted host (controller_confirm), B
    // backs out (above). lan_sel_ -1 = the picker owns the pad.
    unsigned char nk = nav_key_from_controller(event);
    switch (nk) {
      case 'w': case 's': case 'a': case 'd':
        picker_nav(nk);
        break;
      case '\r': controller_confirm(); break;
      case 27:   leave_to_menu(); break;
      default:   break;
    }
    return;
  }

  // Every other lobby screen speaks the shared nav language: d-pad/stick =
  // w/s, A/Start/right-trigger = confirm, B/Back = Esc (leave to menu).
  unsigned char k = nav_key_from_controller(event);
  if (k) nav_input(k);
}

// Which row of the drawn text list a tap at normalized ny landed on, or -1
// past either end. Row i is anchored at origin - i*step with its glyphs
// hanging ~2*size below, so the band a row owns is the step centred on that
// ink — rows tile the list with no dead gaps between them.
int NetLobby::list_row_at(float ny) const {
  if (list_line_h_ <= 0 || list_rows_ <= 0) return -1;
  float vy = (1.0f - 2.0f * ny) * Typer::scaled_window_height;
  float rel = (list_origin_y_ - list_line_sz_) - vy;  // 0 at row 0's mid-line
  int i = (int)floorf(rel / (float)list_line_h_ + 0.5f);
  if (i < 0 || i >= list_rows_) return -1;
  return i;
}

void NetLobby::touch_tap(float nx, float ny) {
  // Bottom strip on every screen = EXIT TO MENU. for_pointer() is what
  // keeps a MOUSE click honest: the band runs to the bottom edge with a
  // finger's padding, which off touch made the lowest ~19% of the window
  // an exit — clicking below the roster left the room (field, 2026-08-13).
  if (lobby_exit_band().for_pointer().contains(nx, ny)) {
    // The touch manage view relabels this band BACK (see the draw): it
    // pops the view, never the room — leave_to_menu() here would tear
    // down every seated peer behind a label that promised a step back.
    if (is_touch_mode() && screen_ == RoomHost && host_manage_ &&
        waiting_room() && !room_code_.empty()) {
      host_manage_ = false;
      manage_disarm();
      return;
    }
    // A rejoin lobby arrives mid-fight, and on touch the in-game fire
    // zone overlaps this strip — a fire-mash tail landing just after the
    // hand-off would abandon the recoverable rejoin (the touch twin of
    // the held-fire race the fresh-press ledgers stop for keys and pads;
    // taps carry no held state, so a short arm delay stands in). A
    // deliberate exit tap comes later than a mash tail.
    if (rejoin_mode_ && is_touch_mode() && age_ms_ < kRejoinTapGraceMs)
      return;
    leave_to_menu();
    return;
  }
  switch (screen_) {
    case Choose:
      // Upper band = HOST, lower band = JOIN (mirrors the drawn rows).
      selection_ = (ny < 0.5f) ? 0 : 1;
      confirm();
      break;
    case CodeEntry:
      if (is_touch_mode()) {
        // Top-right = BACK: the usual bottom exit band is physically
        // under the soft keyboard, so this is the only reachable way out
        // of code entry on touch. Touch-only, like the band it stands in
        // for — on desktop it drew nothing and still ate clicks.
        if (kBackBand.contains(nx, ny)) {
          leave_to_menu();
          return;
        }
        // LAN host bands (drawn in place of the typing hint). A version
        // mismatch taps through to the explanatory status message.
        const std::vector<NetLan::HostInfo> &lh = lan_browse_.hosts();
        float lift = lan_band_lift();
        int fit = lan_bands_fit(lift);
        int show = (int)lh.size() > fit ? fit : (int)lh.size();
        for (int i = 0; i < show; i++) {
          // Mirror of the draw's bottom-up fill (and its keyboard lift).
          if (lan_band_at(kLanBandCount - show + i, lift).contains(nx, ny)) {
            lan_sel_ = i;
            lan_join_selected();
            return;
          }
        }
      } else {
        // Mouse: hit-test the rows this layout actually DRAWS (grid or
        // keyboard flow), not the touch bands — those sit up beside the
        // code slots here, so clicking the code field joined a LAN host
        // while clicking the drawn host name did nothing (Glenn, Windows
        // mouse, 2026-08-08).
        int show = lan_rows_shown();
        bool grid = code_entry_grid();
        for (int i = 0; i < show; i++) {
          if (lan_desktop_row_band(i, grid).contains(nx, ny)) {
            lan_sel_ = i;
            lan_join_selected();
            return;
          }
        }
      }
      // Re-summon a dismissed soft keyboard (touch; no-op elsewhere).
      floating_kb_up_ = code_entry_keyboard(true);
        if (floating_kb_up_) floating_kb_available_ = true;
      break;
    case RoomHost:
      // Touch manage view: it replaced the whole room screen, so while it
      // is open it answers every tap (the main bands are not drawn — the
      // TapBand rule cuts both ways). The BACK band is handled at the top
      // of this function, where the shared bottom strip is hit-tested.
      if (is_touch_mode() && host_manage_ && waiting_room() &&
          !room_code_.empty()) {
        {
          int block = 0;
          bool handled = false;
          for (SeatedPeer &sp : seated_) {
            if (block >= TapBand::ROSTER_BLOCKS) break;
            bool split = host_row_can_ban(block);
            bool kick_hit =
                TapBand::roster_action(block, false, split).contains(nx, ny);
            bool ban_hit =
                split &&
                TapBand::roster_action(block, true, split).contains(nx, ny);
            if (kick_hit || ban_hit) {
              if (manage_armed_session_ == sp.session &&
                  manage_armed_ban_ == ban_hit) {
                // Second tap on the armed zone performs the removal —
                // through the same host_kick_selected the desktop rows
                // use, so the goodbye/ban bookkeeping cannot diverge.
                manage_disarm();
                host_sel_ = block;
                host_kick_selected(ban_hit);
                host_sel_ = -1;
              } else {
                manage_armed_session_ = sp.session;
                manage_armed_ban_ = ban_hit;
              }
              handled = true;
              break;
            }
            block++;
          }
          // The policy band under the blocks (drawn from the same
          // TapBand::roster_anon) — toggling it leaves an armed removal
          // armed, the pause roster's precedent for this exact tap.
          if (!handled && TapBand::roster_anon().contains(nx, ny)) {
            toggle_allow_anonymous();
            handled = true;
          }
          // A tap on nothing in particular disarms — a removal should
          // never survive the host's attention moving elsewhere.
          if (!handled) manage_disarm();
        }
        break;
      }
      // The waiting room's start band outranks the share band below it —
      // waiting_room_start() guards itself (no-op when nobody is seated
      // or the hand-off already happened), so a stale tap is safe.
      // Touch-gated like the draw (the TapBand rule: drawn == tappable):
      // desktop forwards every mouse click and Deck tap here too, and the
      // undrawn band overlaps the desktop layout's room code — an idle
      // click on the code must not start the game (desktop starts on
      // Enter, the drawn "ENTER - START GAME" row).
      if (is_touch_mode() && waiting_room() && !seated_.empty() &&
          room_start_band().contains(nx, ny)) {
        waiting_room_start();
        break;
      }
      // The MANAGE band on the count line's spot — the way into the
      // roster above. Gated like its draw (touch, peers seated, room up).
      if (is_touch_mode() && waiting_room() && !seated_.empty() &&
          !room_code_.empty() && room_manage_band().contains(nx, ny)) {
        host_manage_ = true;
        manage_disarm();
        break;
      }
      // The policy band under the waiting count. Touch-gated like the
      // draw (the TapBand rule): on desktop this strip crosses the drawn
      // roster list, whose own anon row answers the click below. Gated on
      // the code too — the band is only drawn once the room exists, and
      // "CREATING A ROOM" must not eat a tap into a policy flip — and on
      // the EMPTY room, matching the draw: with pilots seated the row
      // lives in the manage view instead.
      if (is_touch_mode() && waiting_room() && seated_.empty() &&
          !room_code_.empty() && room_anon_band().contains(nx, ny)) {
        toggle_allow_anonymous();
        break;
      }
      // Mouse / Deck pointer: the DRAWN roster rows are the buttons. The
      // touch band above is undrawn off touch, so this screen answered no
      // click at all — "ENTER - START GAME" read as a button and wasn't
      // one (field, 2026-08-13). Rows come from list_row_at, i.e. the
      // geometry the draw just recorded, so they can't drift as the list
      // shrinks to fit.
      if (!is_touch_mode() && waiting_room()) {
        int row = list_row_at(ny);
        int peers = (int)seated_.size();
        if (host_peer_line0_ >= 0 && row >= host_peer_line0_ &&
            row < host_peer_line0_ + peers) {
          // Click to pick, click again to arm, once more to remove — the
          // mouse spelling of the keyboard's select-then-two-confirms, so
          // one stray click still can't end anyone's game. Through
          // host_row_select, NOT a bare host_sel_ write: moving the
          // highlight must reset host_ban_ to KICK (or a BAN armed on an
          // attested row rode a click onto a row that only offers KICK,
          // where host_row_can_ban never gets asked) and clear a stale
          // host_tail_sel_ (or the kick's reset to -1 resolved the next
          // confirm through the old tail row — BACK TO MENU).
          int sel = row - host_peer_line0_;
          if (host_row_selected() != sel) {
            host_row_select(sel);
          } else {
            confirm();
          }
          break;
        }
        if (host_invite_line_ >= 0 && row == host_invite_line_ &&
            host_invite_row() >= 0) {
          host_row_select(host_invite_row());
          Invites::show_send();
          break;
        }
        if (host_anon_line_ >= 0 && row == host_anon_line_) {
          host_row_select(host_anon_row());
          toggle_allow_anonymous();
          break;
        }
        if (host_start_line_ >= 0 && row == host_start_line_) {
          // The line always reads START GAME (see draw), so the click that
          // lands on it means what it reads — peer picked or not. It used
          // to deselect instead, back when the draw swapped this line to
          // "ESC - BACK" with a peer picked; the label stopped swapping and
          // the click has to follow. Select the row first: that clears an
          // armed removal and its BAN flag on the way (host_row_select).
          host_row_select(host_start_row());
          waiting_room_start();
          break;
        }
      }
      if (room_share_band(waiting_room() && !seated_.empty())
              .contains(nx, ny) && !room_code_.empty() &&
          net_share_available())
        // Share ONE universal link, regardless of the host's platform: the
        // recipient's device resolves it at tap time (invites.h). Installed
        // iOS/Android apps auto-open via Universal/App Links; Steam desktop
        // gets a "Join on Steam" button; everyone else falls through to the
        // browser game, which reads ?code= and joins. The bare code still
        // rides along in the text for manual entry.
        net_share_text("Join my Newtonia co-op game: " + net_join_url(room_code_) +
                       "  (room code: " + room_code_ + ")");
      break;
    case RoomJoining:
      // The rejoin wait screen's live host rows (see draw): the manual
      // escape hatch when the host came back under a different name.
      if (lan_rejoin_browsing()) {
        if (is_touch_mode()) {
          const std::vector<NetLan::HostInfo> &lh = lan_browse_.hosts();
          float lift = lan_band_lift();
          int fit = lan_bands_fit(lift);
          int show = (int)lh.size() > fit ? fit : (int)lh.size();
          for (int i = 0; i < show; i++) {
            // Mirror of the draw's bottom-up fill.
            if (lan_band_at(kLanBandCount - show + i, lift).contains(nx, ny)) {
              lan_sel_ = i;
              lan_join_selected();
              return;
            }
          }
        } else {
          // Mouse: the drawn desktop rows, same geometry as the draw —
          // the CodeEntry twin above explains why not the touch bands.
          int show = lan_rows_shown();
          for (int i = 0; i < show; i++) {
            if (lan_desktop_row_band(i, false).contains(nx, ny)) {
              lan_sel_ = i;
              lan_join_selected();
              return;
            }
          }
        }
      }
      break;
    case LobbyFailed:
      confirm();  // same as ENTER: back to the choose screen
      break;
    case Connected:
      // The joiner's VIEW PROFILE row answers the pointer on the row the
      // draw recorded (list_row_at), as the host's roster rows do.
      if (joiner_profile_offered() && joiner_profile_line_ >= 0 &&
          list_row_at(ny) == joiner_profile_line_) {
        joiner_sel_ = 0;  // the click picks the row it landed on
        confirm();
      }
      break;
    default:
      break;  // waiting screens have nothing to tap
  }
}

bool NetLobby::back_pressed() {
  // The touch manage view is one level deep: back closes it, not the room.
  if (screen_ == RoomHost && host_manage_) {
    host_manage_ = false;
    manage_disarm();
    return true;
  }
  leave_to_menu();
  return true;
}
