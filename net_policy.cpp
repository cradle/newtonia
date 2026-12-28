#include "net_policy.h"
#include "net_protocol.h"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>

// Default backend: everything allowed, everywhere — shipping this seam
// changes no behavior on any platform. A platform backend TU defines
// NEWTONIA_NET_POLICY_BACKEND for the whole build and provides these
// functions itself (the Xbox fork's private privilege-check backend).

#ifndef NEWTONIA_NET_POLICY_BACKEND

// Test hook, inert without the env var: "signin:N" refuses online play as
// SIGN_IN until N ms after the first explain() call (the platform's sign-in
// dialog opening and a player signing in), so test/e2e/policy_signin.sh can
// drive the lobby's sign-in screen and its recovery without a platform
// backend. Cached: allowed() is a hot-path call (see net_policy.h).
namespace {
typedef std::chrono::steady_clock signin_clock;
long test_signin_ms() {
  static long ms = -2;
  if (ms == -2) {
    const char *e = std::getenv("NEWTONIA_NET_TEST_ONLINE_SIGNIN");
    ms = (e && std::strncmp(e, "signin:", 7) == 0) ? std::atol(e + 7) : -1;
  }
  return ms;
}
bool s_test_explained = false;
signin_clock::time_point s_test_explained_at;
}  // namespace

bool net_online_play_allowed() {
  const long ms = test_signin_ms();
  if (ms < 0) return true;
  return s_test_explained &&
         signin_clock::now() - s_test_explained_at >=
             std::chrono::milliseconds(ms);
}

void net_online_play_explain() {
  if (test_signin_ms() < 0 || s_test_explained) return;
  s_test_explained = true;
  s_test_explained_at = signin_clock::now();
  NET_LOG("net: platform sign-in dialog opened (test hook)\n");
}

NetOnlineRefusal net_online_play_refusal() {
  return test_signin_ms() < 0 ? NET_ONLINE_REFUSED_ACCOUNT
                              : NET_ONLINE_REFUSED_SIGN_IN;
}

bool net_comms_allowed_with(const NetIdentity &) {
  // Test hook, inert without the env var (the pattern of the other
  // NEWTONIA_NET_TEST_* runtime hooks): refuse every peer, so the e2e
  // driver test/e2e/policy.sh can exercise the RejectNotAllowed handshake
  // path — the host's pre-WELCOME MSG_REJECT and the lobby's "CANNOT PLAY
  // WITH THAT PLAYER" screen — without a real platform policy backend.
  // Cached: this runs inside the handshake pump (see net_policy.h).
  static int refuse = -1;
  if (refuse < 0) {
    const char *e = std::getenv("NEWTONIA_NET_TEST_REFUSE_COMMS");
    refuse = (e && e[0] && e[0] != '0') ? 1 : 0;
  }
  return refuse == 0;
}

NetPeerVerdict net_peer_verdict(const NetIdentity &claimed,
                                const NetIdentity &attested) {
  // Test hook, inert without the env var. "refuse" refuses every peer and
  // "wait" never answers, so test/e2e/policy_peer.sh can drive the held
  // WELCOME and the joiner's gate to both of their ends without a platform
  // backend. "rejoin-wait" allows the first episode and never answers
  // later ones; "rejoin-wait:N" answers a later episode after N ms
  // (test/e2e/policy_peer_rejoin.sh: the paused-host reconnect). An
  // episode is a run of calls without a second's gap, which is how the
  // joiner's per-tick poll looks while it holds a bootstrap.
  // "refuse-name:NAME[,NAME...]" refuses only the peers with those names,
  // claimed or attested, standing in for players on a block list
  // (test/e2e/policy_members.sh: other joiners in a 3-4 player room).
  // "slow:N" answers nothing for N ms after its first call and allows
  // everyone after: a joiner whose own platform check is slow
  // (policy_members.sh: the rejoin door holds them meanwhile).
  // "slow-each:N" is the same per peer: each name answers N ms after it
  // was first asked about, so one player's checks of several others start
  // and finish separately (door_hold_queue.sh).
  static int mode = -1;
  static long wait_ms = -1;
  static std::string refused_name;
  if (mode < 0) {
    const char *e = std::getenv("NEWTONIA_NET_TEST_PEER_VERDICT");
    mode = !e ? 0 : std::strcmp(e, "refuse") == 0 ? 1
             : std::strcmp(e, "wait") == 0       ? 2
             : std::strncmp(e, "rejoin-wait", 11) == 0 ? 3
             : std::strncmp(e, "refuse-name:", 12) == 0 ? 4
             : std::strncmp(e, "slow:", 5) == 0           ? 5
             : std::strncmp(e, "slow-each:", 10) == 0     ? 6 : 0;
    if (mode == 3 && e[11] == ':') wait_ms = std::atol(e + 12);
    if (mode == 4) refused_name = e + 12;
    if (mode == 5) wait_ms = std::atol(e + 5);
    if (mode == 6) wait_ms = std::atol(e + 10);
  }
  if (mode == 6) {
    static std::map<std::string, std::chrono::steady_clock::time_point>
        first_asked;
    const std::string who = !attested.name.empty() ? attested.name
                                                   : claimed.name;
    std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    std::map<std::string, std::chrono::steady_clock::time_point>::iterator it =
        first_asked.find(who);
    if (it == first_asked.end())
      it = first_asked.insert(std::make_pair(who, now)).first;
    return now - it->second >= std::chrono::milliseconds(wait_ms)
               ? NET_PEER_ALLOW
               : NET_PEER_WAIT;
  }
  if (mode == 5) {
    static bool started = false;
    static std::chrono::steady_clock::time_point first;
    std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    if (!started) {
      started = true;
      first = now;
    }
    return now - first >= std::chrono::milliseconds(wait_ms) ? NET_PEER_ALLOW
                                                             : NET_PEER_WAIT;
  }
  if (mode == 4) {
    const std::string list = "," + refused_name + ",";
    const bool hit =
        (!claimed.name.empty() &&
         list.find("," + claimed.name + ",") != std::string::npos) ||
        (!attested.name.empty() &&
         list.find("," + attested.name + ",") != std::string::npos);
    return hit ? NET_PEER_REFUSE : NET_PEER_ALLOW;
  }
  if (mode == 1) return NET_PEER_REFUSE;
  if (mode == 2) return NET_PEER_WAIT;
  if (mode != 3) return NET_PEER_ALLOW;
  typedef std::chrono::steady_clock clock;
  static bool any = false;
  static int episode = 0;
  static clock::time_point last, start;
  clock::time_point now = clock::now();
  if (!any || now - last > std::chrono::milliseconds(1000)) {
    ++episode;
    start = now;
  }
  any = true;
  last = now;
  if (episode == 1) return NET_PEER_ALLOW;
  if (wait_ms >= 0 && now - start >= std::chrono::milliseconds(wait_ms))
    return NET_PEER_ALLOW;
  return NET_PEER_WAIT;
}

void net_peer_admitted(const NetIdentity &) {
  // The e2e drivers count this line (test/e2e/nseat_anon.sh): one per
  // admitted pilot, none for a refused one.
  NET_LOG("net: platform told peer admitted\n");
}

// Test hook, inert without the env var: NEWTONIA_NET_TEST_PEER_PROFILE=1
// offers a profile for every other player and "xbox" only for one the
// worker attests as an Xbox player with an account id, the rule a console
// backend applies; showing one logs a line the e2e drivers count
// (test/e2e/peer_profile.sh). Cached: asked per row, per frame.
static int test_profile_mode() {
  static int mode = -1;
  if (mode < 0) {
    const char *e = std::getenv("NEWTONIA_NET_TEST_PEER_PROFILE");
    mode = !e || !e[0] || e[0] == '0' ? 0
           : std::strcmp(e, "xbox") == 0 ? 2 : 1;
  }
  return mode;
}

bool net_peer_profile_available(const NetIdentity &who) {
  const int mode = test_profile_mode();
  if (mode == 1) return true;
  if (mode == 2)
    return who.platform == NET_PLATFORM_XBOX &&
           who.platform_trust == NET_TRUST_ATTESTED &&
           !who.platform_account.empty();
  return false;
}

void net_peer_show_profile(const NetIdentity &who) {
  if (!net_peer_profile_available(who)) return;
  NET_LOG("net: platform profile shown (platform %u, account %s)\n",
          (unsigned)who.platform,
          who.platform_account.empty() ? "none" : "given");
}

bool net_profile_accounts_wanted() { return test_profile_mode() != 0; }

// Test hook, inert without the env var: NEWTONIA_NET_TEST_PLATFORM_NAMES=1
// names every player the worker attests with an account id "TAG " plus the
// last four characters of that id, the way a console backend answers from
// its own service, and the local player "LOCAL TAG"
// (test/e2e/peer_profile.sh, board_profile.sh). Cached like the others.
static bool test_platform_names() {
  static int on = -1;
  if (on < 0) {
    const char *e = std::getenv("NEWTONIA_NET_TEST_PLATFORM_NAMES");
    on = e && e[0] && e[0] != '0';
  }
  return on == 1;
}

std::string net_peer_platform_name(const NetIdentity &who) {
  if (!test_platform_names() || who.platform_trust != NET_TRUST_ATTESTED ||
      who.platform_account.empty())
    return std::string();
  const std::string &a = who.platform_account;
  return "TAG " + (a.size() > 4 ? a.substr(a.size() - 4) : a);
}

std::string net_local_platform_name() {
  return test_platform_names() ? std::string("LOCAL TAG") : std::string();
}

// Test hook, inert without the env var: NEWTONIA_NET_TEST_FOREIGN_PLAYERS
// answers the two display questions the way a console backend may for
// players of every platform but this build's own. "hide" shows none of
// their names; "filter" shows a name only once it has been asked about
// FILTER_ASKS times (a check that is still out) and never one containing
// "BAD" (a check that refused it); both draw no badge for their platforms.
// test/unit/platform_name_test.cpp drives it. Cached like the others.
static int test_foreign_mode() {
  static int mode = -1;
  if (mode < 0) {
    const char *e = std::getenv("NEWTONIA_NET_TEST_FOREIGN_PLAYERS");
    mode = !e || !e[0] || e[0] == '0' ? 0
           : std::strcmp(e, "filter") == 0 ? 2 : 1;
  }
  return mode;
}

static bool test_foreign(uint8_t platform) {
  static const uint8_t own = net_local_identity().platform;
  return platform != own;
}

bool net_peer_name_shown(uint8_t platform, const std::string &name) {
  const int mode = test_foreign_mode();
  if (mode == 0 || !test_foreign(platform)) return true;
  if (mode == 1) return false;
  if (name.find("BAD") != std::string::npos) return false;
  static const int FILTER_ASKS = 3;
  static std::map<std::string, int> asked;
  int &n = asked[name];
  if (n < FILTER_ASKS) n++;
  return n >= FILTER_ASKS;
}

const char *net_platform_badge(uint8_t platform) {
  if (test_foreign_mode() != 0 && test_foreign(platform)) return "";
  return net_platform_label(platform);
}

#endif  // NEWTONIA_NET_POLICY_BACKEND
