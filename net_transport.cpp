#include "net_transport.h"

// Backend factories live in their own translation units so that every
// platform's source glob can compile all net_*.cpp files unconditionally:
// net_transport_rtc.cpp is empty without NEWTONIA_NET_RTC, and
// net_transport_web.cpp is empty outside Emscripten.
#if defined(NEWTONIA_NET_RTC)
NetTransport* create_rtc_transport();
bool rtc_preferred_port_held();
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

#else

#include <SDL.h>

#include <cstring>
#include <chrono>
#include <thread>

static void selftest_sleep(int ms) {
  std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

// Drives a full host/join handshake and a bidirectional echo over both
// channels using only the public NetTransport interface — the same calls
// the lobby and game will make.
static bool net_selftest_attempt() {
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
      selftest_sleep(100);
      waited += 100;
    }
    if (!join->local_description_ready()) break;
    SDL_Log("net_selftest: join answer ready (%d ms)", waited);

    host->set_remote_answer(join->local_description());
    waited = 0;
    while (!(host->connected() && join->connected()) && !host->failed() &&
           !join->failed() && waited < 30000) {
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
    pass = join_got_rel && join_got_unrel && host_got_rel && host_got_unrel;
  } while (0);

  SDL_Log("net_selftest: rel %d/%d unrel %d/%d host_failed=%d join_failed=%d",
          (int)join_got_rel, (int)host_got_rel, (int)join_got_unrel,
          (int)host_got_unrel, (int)host->failed(), (int)join->failed());
  // A platform port backend (or NEWTONIA_NET_UDP_PORT): say whether one of
  // the pair really holds the port, so a PASS on such a build also proves
  // the pinning (the other side always falls back to an ephemeral port).
  if (unsigned short want = net_preferred_udp_port())
    SDL_Log("net_selftest: preferred UDP port %u %s", (unsigned)want,
            rtc_preferred_port_held() ? "bound by one side"
                                      : "NOT bound (both sides ephemeral)");

  host->close();
  join->close();
  delete host;
  delete join;
  return pass;
}

bool net_selftest() {
  // The loopback ICE handshake can flake on CI runners: offer and answer
  // ready in ~100 ms, then the connect wait times out with neither side
  // failed (seen on windows-latest). A fresh transport pair gets fresh
  // sockets and a fresh ICE session, so retry before failing the gate.
  const int ATTEMPTS = 3;
  for (int attempt = 1; attempt <= ATTEMPTS; ++attempt) {
    if (attempt > 1)
      SDL_Log("net_selftest: retrying (attempt %d/%d)", attempt, ATTEMPTS);
    if (net_selftest_attempt()) return true;
  }
  return false;
}

#endif /* NEWTONIA_NET_RTC */
