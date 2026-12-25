// Unit test for the leaderboard client's frame builder and row parser where
// they carry a platform account (net_board.h NetBoardProto; LEADERBOARD.md
// "Profile accounts"): the reader's identity on `top`, and the `account` a
// row may come back with.
// Build and run: TESTING.md (it links net_board.cpp and net_signal.cpp).
#include <stdio.h>

#include <string>

#include "net_board.h"
#include "net_identity.h"
#include "net_policy.h"
#include "preferences.h"

// net_signal.cpp (linked for its JSON helpers) reads its URL from here.
Preferences g_prefs;
Preferences::Preferences() {}

// What net_board.cpp asks of the identity and policy layers: no backend.
bool net_has_verify_backend() { return false; }
std::string net_local_verify_credential() { return std::string(); }
std::string net_local_verify_credential_peek() { return std::string(); }
bool net_online_play_allowed() { return true; }

static int failures = 0;
static void check(bool ok, const char *what) {
  if (ok) return;
  printf("FAIL %s\n", what);
  failures++;
}

static bool has(const std::string &s, const char *part) {
  return s.find(part) != std::string::npos;
}

// One `top` answer holding a single row with the given extra field text.
static bool one_row(const std::string &extra, NetBoard::Row &out) {
  std::string frame =
      "{\"t\":\"top\",\"season\":\"s1\",\"players\":1,\"rows\":[{\"rank\":1,"
      "\"name\":\"\",\"platform\":6,\"verified\":true,\"score\":900,"
      "\"generation\":3,\"run_id\":\"0000000000000001\",\"has_replay\":true" +
      extra + "}]}";
  NetBoard::Event ev;
  if (!NetBoardProto::parse_frame(frame, ev) || ev.rows.size() != 1)
    return false;
  out = ev.rows[0];
  return true;
}

int main() {
  // The plain request is what every earlier build sent.
  std::string plain = NetBoardProto::top_frame("s1", 1, 100);
  check(!has(plain, "cred") && !has(plain, "platform") && !has(plain, "name"),
        "a plain top names nobody");
  check(NetBoardProto::top_frame("s1", 1, 100, 6, "PILOT", "") == plain,
        "no credential: the reader is not named");
  std::string who = NetBoardProto::top_frame("s1", 1, 100, 6, "PI\"LOT", "tok\"en");
  check(has(who, "\"platform\":6") && has(who, "\"cred\":\"tok\\\"en\"") &&
            has(who, "\"name\":\"PI\\\"LOT\""),
        "the reader's identity rides the request, escaped");
  check(who.compare(0, plain.size() - 1, plain, 0, plain.size() - 1) == 0,
        "the identity is appended to the plain request");

  NetBoard::Row r;
  check(one_row("", r) && r.account.empty() && r.platform == 6 && r.score == 900,
        "a row without an account");
  check(one_row(",\"account\":\"2814660000000001\"", r) &&
            r.account == "2814660000000001",
        "a row's account is kept");
  check(one_row(",\"account\":\"AbC123\"", r) && r.account == "AbC123",
        "letters and digits pass");
  // The account reaches a platform call: anything else is dropped whole.
  check(one_row(",\"account\":\"12 34\"", r) && r.account.empty(),
        "a space drops the account");
  check(one_row(",\"account\":\"12;rm\"", r) && r.account.empty(),
        "punctuation drops the account");
  check(one_row(",\"account\":\"" + std::string(33, '1') + "\"", r) &&
            r.account.empty(),
        "an over-long account is dropped");
  check(one_row(",\"account\":\"" + std::string(32, '1') + "\"", r) &&
            r.account.size() == 32,
        "32 characters is the most");
  check(one_row(",\"account\":17", r) && r.account.empty(),
        "a number is not an account");

  if (failures) return 1;
  printf("BOARD-PROTO-TEST-OK\n");
  return 0;
}
