// Unit test for the invite seam's pending slot (invites.cpp): a held code
// handed back with restore_held never overwrites a newer acceptance, in
// either order. Built in linux.yml:
//   g++ -std=c++11 -Wall -I. test/unit/invites_test.cpp invites.cpp
#include "invites.h"
#include <cstdio>
#include <string>

static int fails = 0;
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

  if (fails) return 1;
  printf("invites_test OK\n");
  return 0;
}
