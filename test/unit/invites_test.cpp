// Unit test for the invite seam's pending slot (invites.cpp): a held code
// handed back with restore_held never overwrites a newer acceptance, in
// either order. Built twice in linux.yml: plain, and with
// -DNEWTONIA_INVITES_BACKEND, where a counting backend below checks that
// every seam call reaches a platform backend (the Xbox fork's MPA backend
// is one; review of cradle/newtonia-xbox#90 found the seam still dispatching
// on STEAM_BUILD alone).
//   g++ -std=c++11 -Wall -I. test/unit/invites_test.cpp invites.cpp
//   g++ -std=c++11 -Wall -I. -DNEWTONIA_INVITES_BACKEND
//       test/unit/invites_test.cpp invites.cpp
#include "invites.h"
#include <cstdio>
#include <string>

static int fails = 0;

#ifdef NEWTONIA_INVITES_BACKEND
namespace Invites {
namespace Backend {
int inits = 0, sets = 0, clears = 0, sends = 0;
bool available = false;
std::string last_code;
void init() { inits++; }
void set_joinable(const std::string &c) { sets++; last_code = c; }
void clear_joinable() { clears++; }
bool send_available() { return available; }
void show_send() { sends++; }
}  // namespace Backend
}  // namespace Invites
#endif
static void expect(bool ok, const char *what) {
  if (!ok) { printf("FAIL: %s\n", what); fails++; }
}

int main() {
  std::string got;

  // Newer acceptance arrives BEFORE the hand-back: the hand-back yields.
  Invites::note_accepted("+connect HJKMN");
  Invites::restore_held("ABCDE");
  expect(Invites::poll_accepted_invite(got) && got == "HJKMN",
         "newer acceptance survives a later hand-back");
  expect(!Invites::poll_accepted_invite(got), "slot empty after poll");

  // Hand-back first, newer acceptance AFTER: the acceptance replaces it.
  Invites::restore_held("ABCDE");
  Invites::note_accepted("+connect HJKMN");
  expect(Invites::poll_accepted_invite(got) && got == "HJKMN",
         "acceptance after a hand-back wins");

  // Hand-back alone fills the empty slot, and raises no window.
  Invites::take_focus_request();
  Invites::restore_held("ABCDE");
  expect(Invites::has_pending(), "hand-back fills an empty slot");
  expect(!Invites::take_focus_request(), "hand-back requests no focus");
  expect(Invites::poll_accepted_invite(got) && got == "ABCDE",
         "hand-back code is what the menu polls");

  // An empty hand-back is a no-op.
  Invites::restore_held("");
  expect(!Invites::has_pending(), "empty hand-back leaves the slot empty");

#ifdef NEWTONIA_INVITES_BACKEND
  {
    using namespace Invites::Backend;
    Invites::init();
    Invites::set_joinable("HJKMN");
    Invites::clear_joinable();
    expect(inits == 1, "init reaches the backend");
    expect(sets == 1 && last_code == "HJKMN",
           "set_joinable reaches the backend with the code");
    expect(clears == 1, "clear_joinable reaches the backend");
    expect(!Invites::send_available(), "send_available is the backend's");
    Invites::show_send();
    expect(sends == 0, "show_send does nothing while unavailable");
    available = true;
    expect(Invites::send_available(), "send_available follows the backend");
    Invites::show_send();
    expect(sends == 1, "show_send reaches an available backend");
  }
#else
  expect(!Invites::send_available(), "no backend: nothing to send with");
#endif

  if (fails) return 1;
  printf("invites_test OK\n");
  return 0;
}
