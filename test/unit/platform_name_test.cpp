// Unit test of the name a peer's rows draw when the platform names its own
// players (net_policy.h net_peer_platform_name, asked by the display helpers
// in net_identity.cpp). Runs against the default backend's test hook, which
// answers the way a console backend does from its own service: "TAG " plus
// the last four characters of the account the worker verified.
//
//   g++ -std=c++11 -Wall -I. test/unit/platform_name_test.cpp
//       net_identity.cpp net_policy.cpp -o /tmp/platform_name_test
//
// TESTING.md lists it; linux.yml runs it.

#include "net_identity.h"
#include "net_policy.h"

#include <cstdio>
#include <cstdlib>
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

static NetIdentity xbox_player(const char *account) {
  NetIdentity id;
  id.platform = NET_PLATFORM_XBOX;
  id.platform_trust = NET_TRUST_ATTESTED;
  id.platform_account = account;
  return id;
}

int main() {
  setenv("NEWTONIA_NET_TEST_PLATFORM_NAMES", "1", 1);

  // A verified player with an account: the platform's name on every helper.
  NetIdentity a = xbox_player("2814660000001234");
  expect(net_identity_name_or(a, "PLAYER 2", NET_ID_ONLINE), "TAG 1234",
         "name of a verified player");
  expect(net_identity_badge_or(a, "PLAYER 2", NET_ID_ONLINE),
         "TAG 1234 - XBOX", "badge with fallback");
  expect(net_identity_badge(a, NET_ID_ONLINE), "TAG 1234 - XBOX", "badge");

  // The platform's name comes before a name the worker attested.
  NetIdentity named = a;
  named.name = "WORKERNAME";
  named.name_trust = NET_TRUST_ATTESTED;
  expect(net_identity_name_or(named, "PLAYER 2", NET_ID_ONLINE), "TAG 1234",
         "platform name before the worker's");

  // No account (another platform's player, or an unverified reader): the
  // helpers answer as they always did.
  NetIdentity plain;
  plain.platform = NET_PLATFORM_XBOX;
  plain.platform_trust = NET_TRUST_ATTESTED;
  expect(net_identity_name_or(plain, "PLAYER 2", NET_ID_ONLINE), "PLAYER 2",
         "no account keeps the role label");
  expect(net_identity_badge_or(plain, "PLAYER 2", NET_ID_ONLINE),
         "PLAYER 2 - XBOX", "no account keeps the role badge");

  // An account under a platform nobody attested is not asked about.
  NetIdentity claimed = a;
  claimed.platform_trust = NET_TRUST_CLAIMED;
  expect(net_identity_name_or(claimed, "PLAYER 2", NET_ID_ONLINE), "PLAYER 2",
         "claimed platform is not named");
  expect(net_identity_badge(claimed, NET_ID_ONLINE), "", "claimed: no badge");

  // The stored identity is untouched: nothing a ban or a relay reads moved.
  expect(a.name, "", "identity name not written");
  if (a.name_trust != NET_TRUST_ABSENT) {
    std::printf("FAIL name trust was written\n");
    failures++;
  }
  if (!net_identity_anonymous(a)) {
    std::printf("FAIL a platform-named player stopped counting as nameless\n");
    failures++;
  }

  // The local player's own badge takes the platform's name for them.
  const std::string me = net_local_identity_badge("PLAYER 1");
  if (me.compare(0, 9, "LOCAL TAG") != 0) {
    std::printf("FAIL local badge: got \"%s\"\n", me.c_str());
    failures++;
  }

  if (failures) return 1;
  std::printf("platform name display: all passed\n");
  return 0;
}
