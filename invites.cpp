#include "invites.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

// Shared invite layer: owns the pending-code handoff and the connect-string
// parsing, so every backend (and the cold-launch path) funnels through one
// place. Platform backends implement Backend::init/set_joinable/clear_joinable
// behind their own build flags; there is no default backend, so builds without
// a platform integration carry zero cost — capture_launch still works, so a
// "+connect <code>" on the command line joins even without one.

#if defined(STEAM_BUILD) || defined(NEWTONIA_INVITES_BACKEND)
#define NEWTONIA_HAS_INVITES_BACKEND
namespace Invites {
namespace Backend {  // steam_invites.cpp, or a NEWTONIA_INVITES_BACKEND TU
void init();
void set_joinable(const std::string &room_code);
void clear_joinable();
#ifdef NEWTONIA_INVITES_BACKEND
// Only a NEWTONIA_INVITES_BACKEND has its own send picker so far; Steam's
// overlay invite dialog could follow (ActivateGameOverlayInviteDialog...).
bool send_available();
void show_send();
#endif
}
}
#endif

namespace Invites {

namespace {

// A room code accepted (via callback or launch arg) and awaiting the menu's
// poll. Empty when nothing is pending. Guarded by s_mutex: the deep-link
// backends deliver on a platform thread (Android's UI thread, an iOS UIKit
// callback) while Menu::tick drains on the game thread.
std::string s_pending;
std::mutex s_mutex;

// One-shot "raise the window" request, set alongside s_pending when an invite
// is accepted and drained by the desktop entry point (glut.cpp). Same guard.
bool s_focus_request = false;

// The advertised connect string is "+connect <code>"; pull <code> back out.
// Tolerant of a bare code (no "+connect" prefix) so capture_launch can hand
// us either form.
std::string parse_connect(const char *s) {
  if (!s) return std::string();
  std::string in(s);
  const std::string key = "+connect";
  size_t p = in.find(key);
  size_t start = (p == std::string::npos) ? 0 : p + key.size();
  while (start < in.size() && std::isspace((unsigned char)in[start])) start++;
  size_t end = start;
  while (end < in.size() && !std::isspace((unsigned char)in[end])) end++;
  return in.substr(start, end - start);
}

} // namespace

void init() {
#ifdef NEWTONIA_HAS_INVITES_BACKEND
  Backend::init();
#endif
}

void set_joinable(const std::string &room_code) {
#ifdef NEWTONIA_HAS_INVITES_BACKEND
  Backend::set_joinable(room_code);
#else
  (void)room_code;
#endif
}

void clear_joinable() {
#ifdef NEWTONIA_HAS_INVITES_BACKEND
  Backend::clear_joinable();
#endif
}

bool send_available() {
#ifdef NEWTONIA_INVITES_BACKEND
  return Backend::send_available();
#else
  return false;
#endif
}

void show_send() {
#ifdef NEWTONIA_INVITES_BACKEND
  if (Backend::send_available()) Backend::show_send();
#endif
}

void note_accepted(const char *connect_string) {
  std::string code = parse_connect(connect_string);
  if (code.empty()) return;
  std::lock_guard<std::mutex> lock(s_mutex);
  s_pending = code;
  s_focus_request = true;  // raise the window if we're already running
}

// e2e hook (test/e2e/dropped_rejoin.sh): NEWTONIA_TEST_INVITE_FILE names a
// file, and when one appears holding a line (ended by a newline) that line
// is accepted as an invite and the file removed. A platform delivers an
// invite at any moment, to whatever screen is up; "+connect" on the command
// line can only do the launch. Inert without the variable.
static void test_invite_file_poll() {
  static const char *path = std::getenv("NEWTONIA_TEST_INVITE_FILE");
  if (!path || !*path) return;
  std::FILE *f = std::fopen(path, "r");
  if (!f) return;
  char buf[64] = {0};
  if (!std::fgets(buf, sizeof buf, f)) buf[0] = 0;
  std::fclose(f);
  // Only a whole line is taken (the file is put in place by a rename, and
  // one caught before its line is written is left for the next poll).
  if (!std::strchr(buf, '\n')) return;
  std::remove(path);
  note_accepted(buf);
}

void restore_held(const std::string &code) {
  if (code.empty()) return;
  std::lock_guard<std::mutex> lock(s_mutex);
  if (s_pending.empty()) s_pending = code;  // a newer acceptance wins
}

bool poll_accepted_invite(std::string &code_out) {
  test_invite_file_poll();
  std::lock_guard<std::mutex> lock(s_mutex);
  if (s_pending.empty()) return false;
  code_out = s_pending;
  s_pending.clear();
  return true;
}

bool has_pending() {
  test_invite_file_poll();
  std::lock_guard<std::mutex> lock(s_mutex);
  return !s_pending.empty();
}

bool take_focus_request() {
  std::lock_guard<std::mutex> lock(s_mutex);
  if (!s_focus_request) return false;
  s_focus_request = false;
  return true;
}

void capture_launch(int argc, char **argv) {
  // The platform appends the connect string to the command line on a cold
  // launch. Look for the "+connect <code>" pair we advertise.
  for (int i = 0; i + 1 < argc; i++) {
    if (argv[i] && std::strcmp(argv[i], "+connect") == 0) {
      note_accepted(argv[i + 1]);  // parse_connect tolerates the bare code
      return;
    }
  }
}

} // namespace Invites
