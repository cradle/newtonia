// Unit test of the two display questions a platform backend may answer for
// players of OTHER platforms (net_policy.h net_peer_name_shown and
// net_platform_badge, asked by the display helpers in net_identity.cpp).
// Runs against the default backend's test hook, which answers the way a
// console backend may: no badge for another platform, and another
// platform's name either never shown ("hide") or shown once its check has
// answered, unless the check refused it ("filter").
//
//   g++ -std=c++11 -Wall -I. test/unit/foreign_names_test.cpp
//       net_identity.cpp net_policy.cpp -o /tmp/foreign_names_test
//   /tmp/foreign_names_test hide && /tmp/foreign_names_test filter &&
//       /tmp/foreign_names_test off
//
// TESTING.md lists it; linux.yml runs it.

#include "net_identity.h"
#include "net_policy.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

// The one piece of the game these files lean on: typer.cpp's glyph
// predicate (which needs GL). This set is enough here.
bool net_name_char_drawable(char c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
         (c >= '0' && c <= '9') || c == ' ' || c == ',' || c == '-';
}

static int failures = 0;
static void expect(const std::string &got, const char *want, const char *what) {
  if (got == want) return;
  std::printf("FAIL %s: got \"%s\", want \"%s\"\n", what, got.c_str(), want);
  failures++;
}

static void expect_tick(const NetIdentity &id, bool want, const char *what) {
  if (net_identity_verified(id, NET_ID_ONLINE) == want) return;
  std::printf("FAIL %s: verified tick %s, want %s\n", what,
              want ? "missing" : "drawn", want ? "drawn" : "none");
  failures++;
}

static NetIdentity player(uint8_t platform, const char *name) {
  NetIdentity id;
  id.platform = platform;
  id.platform_trust = NET_TRUST_ATTESTED;
  id.name = name;
  id.name_trust = id.name.empty() ? NET_TRUST_ABSENT : NET_TRUST_ATTESTED;
  return id;
}

int main(int argc, char **argv) {
  const char *mode = argc > 1 ? argv[1] : "off";
  // This build stands in for a console: its own platform is tag 6.
  setenv("NEWTONIA_NET_TEST_PLATFORM", "6", 1);
  if (std::strcmp(mode, "off") != 0)
    setenv("NEWTONIA_NET_TEST_FOREIGN_PLAYERS", mode, 1);
  else
    unsetenv("NEWTONIA_NET_TEST_FOREIGN_PLAYERS");

  NetIdentity steam = player(NET_PLATFORM_STEAM, "GLENN");
  NetIdentity rude = player(NET_PLATFORM_ANDROID, "A BAD NAME");
  NetIdentity own = player(NET_PLATFORM_XBOX, "");
  NetIdentity nameless = player(NET_PLATFORM_IOS, "");

  if (std::strcmp(mode, "off") == 0) {
    // No backend opinion: every build draws what it always drew.
    expect(net_identity_badge(steam, NET_ID_ONLINE), "GLENN - STEAM", "off badge");
    expect(net_identity_name_or(rude, "PLAYER 3", NET_ID_ONLINE), "A BAD NAME",
           "off name");
    expect(net_identity_badge_or(nameless, "PLAYER 4", NET_ID_ONLINE),
           "PLAYER 4 - IOS", "off nameless badge");
    expect(net_platform_badge(NET_PLATFORM_WEB), "WEB", "off label");
    // The tick is where it always was: on any row with an attested field.
    expect_tick(steam, true, "off: named row ticks");
    expect_tick(nameless, true, "off: badge-only row ticks");
    expect_tick(NetIdentity(), false, "off: nothing attested, no tick");
  } else {
    // Another platform is never named by its badge; this one still is.
    expect(net_platform_badge(NET_PLATFORM_STEAM), "", "foreign badge");
    expect(net_platform_badge(NET_PLATFORM_DESKTOP), "", "foreign badge 2");
    expect(net_platform_badge(NET_PLATFORM_XBOX), "XBOX", "own badge");
    expect(net_identity_badge_or(own, "PLAYER 1", NET_ID_ONLINE),
           "PLAYER 1 - XBOX", "own row keeps its badge");
    // A nameless player of another platform: the role label alone, and
    // nothing at all where the caller has no fallback.
    expect(net_identity_badge_or(nameless, "PLAYER 4", NET_ID_ONLINE),
           "PLAYER 4", "foreign nameless row");
    expect(net_identity_badge(nameless, NET_ID_ONLINE), "",
           "foreign nameless badge");
    // The log label is not the drawn one.
    expect(net_platform_label(NET_PLATFORM_STEAM), "STEAM", "log label");
    // The verified tick vouches for what the row draws. This platform's
    // own row draws its attested badge and keeps the tick; a row left with
    // the role label alone has nothing attested on it and gets none.
    expect_tick(own, true, "own row keeps its tick");
    expect_tick(nameless, false, "role label alone: no tick");
  }

  if (std::strcmp(mode, "hide") == 0) {
    for (int i = 0; i < 5; i++)
      expect(net_identity_name_or(steam, "PLAYER 2", NET_ID_ONLINE),
             "PLAYER 2", "hidden name");
    expect(net_identity_badge_or(steam, "PLAYER 2", NET_ID_ONLINE), "PLAYER 2",
           "hidden name, no badge");
    expect(net_identity_badge(steam, NET_ID_ONLINE), "", "hidden: no badge");
    expect_tick(steam, false, "hidden name: no tick on the role label");
  }

  if (std::strcmp(mode, "filter") == 0) {
    // While the check is out the row draws its role label; the caller asks
    // again each frame and the name appears once the check has answered.
    expect(net_identity_name_or(steam, "PLAYER 2", NET_ID_ONLINE), "PLAYER 2",
           "check still out (1)");
    expect(net_identity_badge_or(steam, "PLAYER 2", NET_ID_ONLINE), "PLAYER 2",
           "check still out (2)");
    expect(net_identity_name_or(steam, "PLAYER 2", NET_ID_ONLINE), "GLENN",
           "name after the check answered");
    expect(net_identity_badge_or(steam, "PLAYER 2", NET_ID_ONLINE), "GLENN",
           "name alone, no badge");
    expect(net_identity_badge(steam, NET_ID_ONLINE), "GLENN", "badge is the name");
    expect_tick(steam, true, "shown attested name ticks");
    // A name the check refused never draws, however often it is asked, and
    // its row never ticks.
    for (int i = 0; i < 6; i++)
      expect(net_identity_name_or(rude, "PLAYER 3", NET_ID_ONLINE), "PLAYER 3",
             "refused name");
    expect_tick(rude, false, "refused name: no tick");
    // The tick arrives with the name, not before it: while the check is
    // out the row is the role label alone.
    NetIdentity late = player(NET_PLATFORM_WEB, "LATE");
    expect_tick(late, false, "check still out: no tick");
    expect(net_identity_badge_or(late, "PLAYER 4", NET_ID_ONLINE), "PLAYER 4",
           "check still out: role label");
    expect_tick(late, true, "check answered: tick");
    expect(net_identity_badge_or(late, "PLAYER 4", NET_ID_ONLINE), "LATE",
           "check answered: name");
    // The same answers reach a caller that asks the seam directly (the
    // leaderboard's rows).
    if (!net_peer_name_shown(NET_PLATFORM_STEAM, "GLENN") ||
        net_peer_name_shown(NET_PLATFORM_ANDROID, "A BAD NAME")) {
      std::printf("FAIL direct answers\n");
      failures++;
    }
  }

  // Whatever the answer, the stored identity is untouched: nothing a ban,
  // the anonymous rule or a relay reads has moved.
  expect(steam.name, "GLENN", "identity name not written");
  if (net_identity_anonymous(steam)) {
    std::printf("FAIL a held-back name made its player anonymous\n");
    failures++;
  }

  if (failures) return 1;
  std::printf("other platforms' names and badges (%s): all passed\n", mode);
  return 0;
}
