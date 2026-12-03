#pragma once

#include <string>

// Platform-neutral game-invite seam, following the presence/achievements
// seam pattern (presence.h, achievements.h). The room code is the universal
// join token: the platform invite system is used ONLY to ferry that code
// from host to joiner (and hand it back on accept) — the actual connection
// still runs over our own signaling + WebRTC path, so no platform networking
// is involved. The default backend is a no-op; Steam slots in behind
// STEAM_BUILD (steam_invites.cpp), and any other platform behind
// NEWTONIA_INVITES_BACKEND, which supplies the Invites::Backend functions
// declared in invites.cpp (the Xbox fork's console backend lands there with
// no shared-layer edit, like NEWTONIA_NET_POLICY_BACKEND).
//
// Flow:
//   host gets a room code   -> Invites::set_joinable(code)   (friends see "Join Game")
//   session fills / host out -> Invites::clear_joinable()
//   friend accepts an invite -> poll_accepted_invite() yields the code
//                               -> the game joins it via NetLobby(code)

namespace Invites {

// Register the platform backend's invite callbacks. Call once at startup,
// right after the platform's own init (e.g. SteamAPI_Init) and BEFORE the
// first callback pump: the Steam backend must register its
// GameRichPresenceJoinRequested_t handler before the first
// SteamAPI_RunCallbacks(), or an invite accepted while the game is already
// running is missed. No-op on builds without a backend.
void init();

// Host: advertise a joinable co-op session carrying this room code, so
// friends get a "Join Game" option in the platform overlay/friends list.
// Safe to call repeatedly.
void set_joinable(const std::string &room_code);

// No longer joinable — the second (only) co-op slot filled, or the host
// left the lobby/game. Removes the friends-list Join option.
void clear_joinable();

// A friend accepted an invite, or the game was cold-launched from one: if a
// room code is pending, move it into code_out and return true (draining it).
// Poll from the menu each frame; feed the code to a new NetLobby(code_out).
bool poll_accepted_invite(std::string &code_out);

// True while an accepted invite waits for poll_accepted_invite. Screens that
// cannot take it themselves (a lobby already in a room) use this to say one
// arrived; the menu picks it up once the player leaves.
bool has_pending();

// Hand back a code taken with poll_accepted_invite and never acted on (a
// game held it for its pause menu and ended first). Only fills an EMPTY
// slot, checked under the same lock: an acceptance that arrived since is
// newer and wins. No focus request — the window is already ours.
void restore_held(const std::string &code);

// The platform has its own "invite friends" picker for the room currently
// advertised with set_joinable (a console's shell UI). False on builds
// without one, and until the platform has the room (advertising can be
// async), so a row offering it only shows once it would work.
bool send_available();

// Open that picker. The platform sends the invites itself; an accepted one
// comes back through note_accepted like any other. No-op when
// send_available() is false.
void show_send();

// Cold launch: called once at startup with argc/argv so a "+connect <code>"
// the platform appended to the command line becomes a pending accepted
// invite (the running-game path arrives through the backend callback).
void capture_launch(int argc, char **argv);

// Backends call this with the platform "connect" string when a friend
// accepts an invite; the shared layer extracts the room code from it (the
// string is "+connect <code>", but a bare code is tolerated too).
void note_accepted(const char *connect_string);

// Desktop window focus: accepting an invite while the game is already running
// (Steam launches an already-running game via steam://run WITHOUT bringing it
// to the front) sets a one-shot request. The desktop entry point (glut.cpp)
// drains it each frame and re-raises/activates the window. Returns true at
// most once per request; false otherwise. No-op consumer on mobile/web.
bool take_focus_request();

} // namespace Invites
