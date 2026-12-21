#include "net_transport.h"

// Backend factories live in their own translation units so that every
// platform's source glob can compile all net_*.cpp files unconditionally:
// net_transport_rtc.cpp is empty without NEWTONIA_NET_RTC, and
// net_transport_web.cpp is empty outside Emscripten.
#if defined(NEWTONIA_NET_RTC)
NetTransport* create_rtc_transport();
bool rtc_port_held(unsigned short port);
bool rtc_port_no_relay(unsigned short port);
void rtc_set_test_port(int port);
#elif defined(__EMSCRIPTEN__)
NetTransport* create_web_transport();
#endif

#ifndef NEWTONIA_NET_PORT_BACKEND
#include <cstdlib>

// Default: any port. NEWTONIA_NET_UDP_PORT=N pins the first transport to
// N, so the pinning and its fallbacks can be exercised without a platform
// backend (the loopback self-test's second transport takes the fallback).
unsigned short net_preferred_udp_port() {
  static int port = -1;
  if (port < 0) {
    const char* e = std::getenv("NEWTONIA_NET_UDP_PORT");
    int v = e ? std::atoi(e) : 0;
    port = (v > 0 && v < 65536) ? v : 0;
  }
  return (unsigned short)port;
}
#endif

NetTransport* NetTransport::create() {
#if defined(NEWTONIA_NET_DISABLED)
  // Force-disabled build (public web deploys): backend compiled but
  // unreachable — net_available() already hides every entry point.
  return nullptr;
#elif defined(NEWTONIA_NET_RTC)
  return create_rtc_transport();
#elif defined(__EMSCRIPTEN__)
  return create_web_transport();
#else
  return nullptr;
#endif
}

// Share-sheet seam: real implementations live in android_main.cpp and
// ios_share.mm; every other platform (desktop AND web — the lobby falls
// back to its clipboard wording) gets these no-ops.
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#if !defined(__ANDROID__) && !(defined(__APPLE__) && TARGET_OS_IPHONE)
void net_share_text(const std::string&) {}
bool net_share_available() { return false; }
#endif

#if !defined(__EMSCRIPTEN__) && !defined(NEWTONIA_PORT_CLIPBOARD)

// Native clipboard is synchronous — the web versions (net_transport_web.cpp)
// are the reason this is an async-shaped three-call API. A port whose SDL
// backend keeps only a private in-process buffer defines
// NEWTONIA_PORT_CLIPBOARD and supplies these three against the system
// clipboard itself (SDL2's WinRT backend has no clipboard: text "copied"
// there could not be pasted anywhere else on the device).
#include <SDL.h>

void net_clipboard_write(const std::string& text) {
  SDL_SetClipboardText(text.c_str());
}

void net_clipboard_read_start() {}

bool net_clipboard_read_poll(std::string& out) {
  char* text = SDL_GetClipboardText();
  out = text ? text : "";
  SDL_free(text);
  return true;
}

#endif /* !__EMSCRIPTEN__ && !NEWTONIA_PORT_CLIPBOARD */

#ifndef NEWTONIA_NET_RTC

// No native backend: nothing to test. (The web backend cannot loopback
// in-process — the single-threaded browser can't block on its own event
// loop; the nwtest_* hooks in net_transport_web.cpp are its equivalent.)
bool net_selftest() { return false; }
bool net_selftest_quit() { return false; }
void net_selftest_shutdown(const char*) {}
void net_shutdown() {}

#else

#include <SDL.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

static void selftest_sleep(int ms) {
  std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

// NEWTONIA_NET_SELFTEST_TRICKLE=1: run the pair in trickle mode (the room
// code flow) and relay candidates by hand. With a preferred UDP port set,
// any candidate naming that port while no transport holds it came from a
// peer connection that failed to bind and was replaced, and fails the test.
static bool selftest_trickle() {
  const char* e = std::getenv("NEWTONIA_NET_SELFTEST_TRICKLE");
  return e && e[0] == '1';
}

// The port field of "mid\ncandidate:F C UDP PRIO ADDR PORT typ ...".
static unsigned selftest_cand_port(const std::string& c) {
  size_t at = c.find(" typ ");
  if (at == std::string::npos) return 0;
  size_t sp = c.rfind(' ', at - 1);
  if (sp == std::string::npos) return 0;
  return (unsigned)std::atoi(c.c_str() + sp + 1);
}

// Moves trickled candidates from one side to the other; false on a stale
// candidate (see selftest_trickle).
static bool selftest_relay_cands(NetTransport* from, NetTransport* to,
                                 const char* who) {
  std::string c;
  unsigned short want = net_preferred_udp_port();
  while (from->poll_local_candidate(c)) {
    size_t nl = c.find('\n');
    if (nl == std::string::npos) continue;
    if (want && selftest_cand_port(c) == want && !rtc_port_held(want)) {
      SDL_Log("net_selftest: %s sent a candidate on port %u it does not hold"
              " (stale, from a replaced peer connection)", who,
              (unsigned)want);
      return false;
    }
    to->add_remote_candidate(c.substr(0, nl), c.substr(nl + 1));
  }
  return true;
}

// Drives a full host/join handshake and a bidirectional echo over both
// channels using only the public NetTransport interface — the same calls
// the lobby and game will make. With `keep_host`/`keep_join` a passing pair
// is handed back still connected instead of being closed (net_selftest_quit).
static bool net_selftest_attempt(NetTransport** keep_host = NULL,
                                 NetTransport** keep_join = NULL) {
  NetTransport* host = NetTransport::create();
  NetTransport* join = NetTransport::create();
  if (!host || !join) {
    delete host;
    delete join;
    return false;
  }

  static const unsigned char REL_MSG[] = {'R', 1, 2, 3};
  static const unsigned char UNREL_MSG[] = {'U', 9, 8, 7};

#if defined(NEWTONIA_NET_RELAY_ONLY)
  // A relay-only build has no TURN server for this loopback pair, so it
  // pairs the way LAN play does (host candidates, exempt from the policy).
  host->set_lan_only(true);
  join->set_lan_only(true);
#endif

  const bool trickle = selftest_trickle();
  if (trickle) {
    host->set_trickle(true);
    join->set_trickle(true);
  }
  bool stale = false;
  bool host_answered = false;  // the host takes candidates only after this
  // Trickle candidates flow in every wait loop below.
  auto pump = [&]() {
    if (!trickle) return;
    if (!selftest_relay_cands(host, join, "host")) stale = true;
    if (host_answered && !selftest_relay_cands(join, host, "join"))
      stale = true;
  };

  bool pass = false;
  bool join_got_rel = false, join_got_unrel = false;
  bool host_got_rel = false, host_got_unrel = false;

  do {
    host->start_host();
    int waited = 0;
    while (!host->local_description_ready() && !host->failed() &&
           waited < 30000) {
      selftest_sleep(100);
      waited += 100;
    }
    if (!host->local_description_ready()) break;
    SDL_Log("net_selftest: host offer ready (%d ms)", waited);

    join->start_join(host->local_description());
    waited = 0;
    while (!join->local_description_ready() && !join->failed() &&
           waited < 30000) {
      pump();
      selftest_sleep(100);
      waited += 100;
    }
    if (!join->local_description_ready()) break;
    SDL_Log("net_selftest: join answer ready (%d ms)", waited);

    host->set_remote_answer(join->local_description());
    host_answered = true;
    waited = 0;
    while (!(host->connected() && join->connected()) && !host->failed() &&
           !join->failed() && !stale && waited < 30000) {
      pump();
      selftest_sleep(100);
      waited += 100;
    }
    if (!(host->connected() && join->connected())) break;
    SDL_Log("net_selftest: connected (%d ms)", waited);

    // Bidirectional echo. Unreliable sends are repeated every 500 ms since
    // a maxRetransmits=0 channel guarantees nothing, even on loopback.
    host->send_reliable(REL_MSG, sizeof(REL_MSG));
    std::vector<unsigned char> msg;
    for (waited = 0; waited < 15000; waited += 50) {
      if (waited % 500 == 0) {
        if (!join_got_unrel) host->send_unreliable(UNREL_MSG, sizeof(UNREL_MSG));
        if (join_got_rel && !host_got_rel)
          join->send_reliable(REL_MSG, sizeof(REL_MSG));
        if (join_got_unrel && !host_got_unrel)
          join->send_unreliable(UNREL_MSG, sizeof(UNREL_MSG));
      }
      while (join->poll(msg)) {
        if (msg.size() == sizeof(REL_MSG) && msg[0] == 'R') join_got_rel = true;
        if (msg.size() == sizeof(UNREL_MSG) && msg[0] == 'U') join_got_unrel = true;
      }
      while (host->poll(msg)) {
        if (msg.size() == sizeof(REL_MSG) && msg[0] == 'R') host_got_rel = true;
        if (msg.size() == sizeof(UNREL_MSG) && msg[0] == 'U') host_got_unrel = true;
      }
      if (join_got_rel && join_got_unrel && host_got_rel && host_got_unrel)
        break;
      selftest_sleep(50);
    }
    pump();
    pass = join_got_rel && join_got_unrel && host_got_rel && host_got_unrel &&
           !stale;
  } while (0);

  SDL_Log("net_selftest: rel %d/%d unrel %d/%d host_failed=%d join_failed=%d",
          (int)join_got_rel, (int)host_got_rel, (int)join_got_unrel,
          (int)host_got_unrel, (int)host->failed(), (int)join->failed());
  // A platform port backend (or NEWTONIA_NET_UDP_PORT): say whether one of
  // the pair really holds the port, so a PASS on such a build also proves
  // the pinning (the other side always falls back to an ephemeral port).
  if (unsigned short want = net_preferred_udp_port())
    SDL_Log("net_selftest: preferred UDP port %u %s", (unsigned)want,
            rtc_port_held(want) ? "bound by one side"
                                      : "NOT bound (both sides ephemeral)");

  if (pass && keep_host && keep_join) {
    *keep_host = host;
    *keep_join = join;
    return true;
  }
  host->close();
  join->close();
  delete host;
  delete join;
  return pass;
}

// NEWTONIA_NET_SELFTEST_PORTS=A,B: the preferred port changing from A to B
// while a connection still holds A. One transport binds A; after the change
// a second binds B (A still held must not block it) and a third falls back
// to an ephemeral port; closing each releases exactly its own port.
static bool net_selftest_ports(const char* spec) {
  int a = 0, b = 0;
  if (std::sscanf(spec, "%d,%d", &a, &b) != 2 || a <= 1024 || b <= 1024 ||
      a > 65535 || b > 65535 || a == b) {
    SDL_Log("net_selftest ports: want NEWTONIA_NET_SELFTEST_PORTS=A,B");
    return false;
  }
  NetTransport* t1 = NetTransport::create();
  NetTransport* t2 = NetTransport::create();
  NetTransport* t3 = NetTransport::create();
  rtc_set_test_port(a);
  t1->start_host();  // binds when its first channel starts negotiation
  rtc_set_test_port(b);
  t2->start_host();
  t3->start_host();
  bool ok = !t1->failed() && !t2->failed() && !t3->failed();
  const bool a1 = rtc_port_held((unsigned short)a);
  const bool b1 = rtc_port_held((unsigned short)b);
  t2->close();
  const bool b2 = rtc_port_held((unsigned short)b);  // t3 must not hold B
  t1->close();
  const bool a2 = rtc_port_held((unsigned short)a);
  t3->close();
  rtc_set_test_port(-1);
  delete t1;
  delete t2;
  delete t3;
  ok = ok && a1 && b1 && !b2 && !a2;
  SDL_Log("net_selftest ports: A=%d held %d, B=%d held %d after the change,"
          " B free once its holder closed %d, A free %d: %s", a, (int)a1, b,
          (int)b1, (int)!b2, (int)!a2, ok ? "PASS" : "FAIL");
  return ok;
}

// NEWTONIA_NET_SELFTEST_TURN="urls|user|cred" (the NEWTONIA_NET_TURN
// format; needs a TURN server, so it is a hand-run check): three connections
// in a row gather a relay candidate. With NEWTONIA_NET_UDP_PORT set they all
// leave from the same local port, and a TURN server allows one allocation
// per client address: a connection that closed without releasing its
// allocation leaves the next one without a relay (error 437) for as long as
// the allocation lives. Guards the release-on-close hunk of the libjuice
// patch.
//
// NEWTONIA_NET_SELFTEST_TURN_MODE covers a game that was KILLED while it
// held an allocation, which nothing can release: "hold" allocates on the
// preferred port and exits without closing; "stale", run straight after
// it with the same NEWTONIA_NET_UDP_PORT, must see its first connection
// come up on that port with no relay and its second, made after closing
// the first at the lobby's 10 s deadline, leave from an ephemeral port
// with one. "expire" (in place of "stale", with an answering STUN server
// and NEWTONIA_NET_TEST_PORT_NO_RELAY_MS=8000): the first connection stays
// up past the set-aside time, and closing it must not start that again.
static bool selftest_turn_gather(NetTransport* t, int tenths) {
  bool relay = false;
  std::string c;
  for (int i = 0; i < tenths && !relay; i++) {
    while (t->poll_local_candidate(c))
      if (c.find(" typ relay") != std::string::npos) relay = true;
    if (!relay) selftest_sleep(100);
  }
  return relay;
}

static bool net_selftest_turn_killed(const std::vector<std::string>& servers,
                                     const std::string& mode) {
  const unsigned short want = net_preferred_udp_port();
  if (!want) {
    SDL_Log("net_selftest turn %s: needs NEWTONIA_NET_UDP_PORT: FAIL",
            mode.c_str());
    return false;
  }
  NetTransport* t = NetTransport::create();
  if (!t) return false;
  t->set_ice_servers(servers);
  t->set_trickle(true);
  t->start_host();
  if (mode == "hold") {
    const bool relay = selftest_turn_gather(t, 80);
    const bool pinned = rtc_port_held(want);
    SDL_Log("net_selftest turn hold: relay %d on port %u %d - exiting "
            "without closing: %s", (int)relay, (unsigned)want, (int)pinned,
            relay && pinned ? "PASS" : "FAIL");
    fflush(NULL);
    std::_Exit(relay && pinned ? 0 : 1);  // no close: the allocation stays
  }
  // stale: the 437 retries take ~4 s, then gathering ends without a relay.
  // Close it when the lobby would: at the 10 s relay-only deadline,
  // whether or not gathering has ended by then (with a silent STUN server,
  // NEWTONIA_NET_TEST_STUN, it has not, and the port must still be set
  // aside for the retry).
  const bool relay1 = selftest_turn_gather(t, 100);
  const bool early = rtc_port_no_relay(want);
  if (mode == "expire") {
    // A long direct session: gathering ended without a relay and set the
    // port aside, and the connection outlives that (shortened with
    // NEWTONIA_NET_TEST_PORT_NO_RELAY_MS). Closing it must not set the
    // port aside again: the next connection pins it.
    while (rtc_port_no_relay(want)) selftest_sleep(100);
    t->close();
    delete t;
    const bool again = rtc_port_no_relay(want);
    t = NetTransport::create();
    if (!t) return false;
    t->set_ice_servers(servers);
    t->set_trickle(true);
    t->start_host();
    const bool pinned2 = rtc_port_held(want);
    t->close();
    delete t;
    const bool ok = early && !relay1 && !again && pinned2;
    SDL_Log("net_selftest turn expire: set aside when gathering ended %d, "
            "set aside again by the close %d (want 0), next connection on "
            "port %u %d: %s", (int)early, (int)again, (unsigned)want,
            (int)pinned2, ok ? "PASS" : "FAIL");
    return ok;
  }
  const bool pinned1 = rtc_port_held(want);
  t->close();
  delete t;
  t = NetTransport::create();
  if (!t) return false;
  t->set_ice_servers(servers);
  t->set_trickle(true);
  t->start_host();
  const bool relay2 = selftest_turn_gather(t, 80);
  const bool pinned2 = rtc_port_held(want);
  t->close();
  delete t;
  const bool ok = pinned1 && !relay1 && !pinned2 && relay2;
  SDL_Log("net_selftest turn stale: first connection on port %u %d, relay "
          "%d (want 1, 0), set aside %s; second on the port %d, relay %d "
          "(want 0, 1): %s",
          (unsigned)want, (int)pinned1, (int)relay1,
          early ? "when gathering ended" : "at close", (int)pinned2,
          (int)relay2, ok ? "PASS" : "FAIL");
  return ok;
}

static bool net_selftest_turn(const char* spec) {
  std::string s(spec);
  for (size_t i = 0; i < s.size(); i++)
    if (s[i] == '|') s[i] = '\n';
  std::vector<std::string> servers(1, s);
  if (const char* mode = std::getenv("NEWTONIA_NET_SELFTEST_TURN_MODE"))
    return net_selftest_turn_killed(servers, mode);
  for (int round = 1; round <= 3; round++) {
    NetTransport* t = NetTransport::create();
    if (!t) return false;
    t->set_ice_servers(servers);
    t->set_trickle(true);
    t->start_host();
    bool relay = false;
    std::string c;
    for (int i = 0; i < 80 && !relay; i++) {  // the 437 retries take ~4 s
      while (t->poll_local_candidate(c))
        if (c.find(" typ relay") != std::string::npos) relay = true;
      if (!relay) selftest_sleep(100);
    }
    // With a preferred port set, the check is only about the leak if this
    // connection really sits on that port: a busy port falls back to an
    // ephemeral one, whose 5-tuple is new and would allocate fine with
    // the leak still there.
    const unsigned short want = net_preferred_udp_port();
    const bool pinned = !want || rtc_port_held(want);
    t->close();
    delete t;
    SDL_Log("net_selftest turn: connection %d %s relay candidate", round,
            relay ? "got a" : "got NO");
    if (!pinned) {
      SDL_Log("net_selftest turn: connection %d is NOT on the preferred UDP "
              "port %u: FAIL", round, (unsigned)want);
      return false;
    }
    if (want)
      SDL_Log("net_selftest turn: connection %d on preferred UDP port %u",
              round, (unsigned)want);
    if (!relay) {
      SDL_Log("net_selftest turn: FAIL");
      return false;
    }
  }
  SDL_Log("net_selftest turn: PASS");
  return true;
}

static bool net_selftest_run(NetTransport** keep_host,
                             NetTransport** keep_join) {
  if (const char* spec = std::getenv("NEWTONIA_NET_SELFTEST_PORTS"))
    if (!net_selftest_ports(spec)) return false;
  if (const char* spec = std::getenv("NEWTONIA_NET_SELFTEST_TURN"))
    if (!net_selftest_turn(spec)) return false;
  // The loopback ICE handshake can flake on CI runners: offer and answer
  // ready in ~100 ms, then the connect wait times out with neither side
  // failed (seen on windows-latest). A fresh transport pair gets fresh
  // sockets and a fresh ICE session, so retry before failing the gate.
  const int ATTEMPTS = 3;
  for (int attempt = 1; attempt <= ATTEMPTS; ++attempt) {
    if (attempt > 1)
      SDL_Log("net_selftest: retrying (attempt %d/%d)", attempt, ATTEMPTS);
    if (net_selftest_attempt(keep_host, keep_join)) return true;
  }
  return false;
}

bool net_selftest() { return net_selftest_run(NULL, NULL); }

// net_shutdown() under a time limit. A shutdown that never returns leaves
// the main thread inside the library, so the limit cannot be reported by
// returning: a second thread prints the verdict and ends the process.
void net_selftest_shutdown(const char* open) {
  std::mutex m;
  std::condition_variable cv;
  bool done = false;
  std::thread guard([&]() {
    std::unique_lock<std::mutex> lock(m);
    if (cv.wait_for(lock, std::chrono::seconds((int)NET_SELFTEST_QUIT_LIMIT_S),
                    [&]() { return done; }))
      return;
    std::printf("net_selftest quit: the shutdown did not return within %d s"
                " with %s open\nNET SELFTEST FAIL\n",
                (int)NET_SELFTEST_QUIT_LIMIT_S, open);
    std::fflush(NULL);
    std::_Exit(1);
  });
  net_shutdown();
  {
    std::lock_guard<std::mutex> lock(m);
    done = true;
  }
  cv.notify_one();
  guard.join();
  SDL_Log("net_selftest quit: shut down with %s open", open);
}

bool net_selftest_quit() {
  NetTransport* host = NULL;
  NetTransport* join = NULL;
  const bool ok = net_selftest_run(&host, &join);
  // On a pass the pair is still connected, and it is never closed or
  // deleted: the library has to stop under it, as it does when the window
  // is closed in the middle of a game.
  net_selftest_shutdown(host ? "a connection" : "nothing");
  return ok;
}

#endif /* NEWTONIA_NET_RTC */
