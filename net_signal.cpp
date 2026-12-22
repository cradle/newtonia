// Shared half of the signaling seam (see net_signal.h): JSON helpers,
// frame parsing, URL resolution and the relay self-test. The WebSocket
// itself lives in the per-platform backends (net_signal_rtc.cpp /
// net_signal_web.cpp).

#include "net_signal.h"
#include "net_protocol.h"
#include "preferences.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The baked default signaling worker (Glenn's production worker, deployed
// 2026-07-04 — signal/README.md). Overridable at COMPILE time; the RUNTIME
// overrides in net_signal_url() (the NEWTONIA_SIGNAL_URL env var, the prefs
// `signal_url`) still win over whatever is baked here:
//   -DNEWTONIA_SIGNAL_BETA=1  -> the isolated beta worker (its own Durable
//        Objects + secrets; deploy-signal auto-deploys it on master pushes
//        touching signal/**). deploy-ios's `signal_worker: beta` dispatch sets
//        this so a TestFlight build can be tested against beta WITHOUT touching
//        production. wrangler.toml [env.beta] name = newtonia-signal-beta.
//   -DNEWTONIA_SIGNAL_URL_DEFAULT='"wss://.../ws"'  -> any arbitrary worker
//        (the general escape hatch; quote the string for the preprocessor).
#ifndef NEWTONIA_SIGNAL_URL_DEFAULT
#  if defined(NEWTONIA_SIGNAL_BETA)
#    define NEWTONIA_SIGNAL_URL_DEFAULT "wss://newtonia-signal-beta.gfmcc.workers.dev/ws"
#  else
#    define NEWTONIA_SIGNAL_URL_DEFAULT "wss://newtonia-signal.gfmcc.workers.dev/ws"
#  endif
#endif
static const char *SIGNAL_URL_DEFAULT = NEWTONIA_SIGNAL_URL_DEFAULT;

#ifdef __EMSCRIPTEN__
std::string net_signal_url_web_override();  // net_signal_web.cpp
#endif

std::string net_signal_url() {
#ifdef __EMSCRIPTEN__
  std::string over = net_signal_url_web_override();
  if (!over.empty()) return over;
#endif
  const char *env = getenv("NEWTONIA_SIGNAL_URL");
  if (env && env[0]) return env;
  // M2 decision: the baked default is overridable via `signal_url` in the
  // preferences INI (self-hosted relays; the env var stays the dev override).
  if (!g_prefs.signal_url.empty()) return g_prefs.signal_url;
  return SIGNAL_URL_DEFAULT;
}

// The public site (GitHub Pages) that hosts the /join landing page and the
// browser game under /play. Keep in sync with web/site/CNAME.
static const char *JOIN_URL_BASE = "https://newtonia.metonymous.com/join?code=";

std::string net_join_url(const std::string &room_code) {
  return std::string(JOIN_URL_BASE) + room_code;
}

// No 0/O/1/I/5/S (confusable in the game font). No F: the desktop build
// toggles fullscreen on F at the window layer, before the lobby's code
// entry ever sees it — so codes simply never contain one (keep in sync
// with CODE_ALPHABET in signal/src/worker.js).
const char *NET_ROOM_CODE_ALPHABET = "ABCDEGHJKLMNPQRTUVWXYZ2346789";

bool net_room_code_char_ok(char c) {
  if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
  return c != '\0' && strchr(NET_ROOM_CODE_ALPHABET, c) != NULL;
}

namespace NetSig {

std::string json_escape(const std::string &s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (size_t i = 0; i < s.size(); i++) {
    unsigned char c = (unsigned char)s[i];
    switch (c) {
      case '"':  out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char buf[8];
          snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out += (char)c;
        }
    }
  }
  return out;
}

static bool unescape_into(const std::string &s, size_t begin, size_t end,
                          std::string &out) {
  out.clear();
  for (size_t i = begin; i < end; i++) {
    char c = s[i];
    if (c != '\\') { out += c; continue; }
    if (++i >= end) return false;
    switch (s[i]) {
      case '"':  out += '"'; break;
      case '\\': out += '\\'; break;
      case '/':  out += '/'; break;
      case 'n':  out += '\n'; break;
      case 'r':  out += '\r'; break;
      case 't':  out += '\t'; break;
      case 'b':  out += '\b'; break;
      case 'f':  out += '\f'; break;
      case 'u': {
        if (i + 4 >= end) return false;
        int v = 0;
        for (int k = 0; k < 4; k++) {
          char h = s[i + 1 + k];
          v <<= 4;
          if (h >= '0' && h <= '9') v |= h - '0';
          else if (h >= 'a' && h <= 'f') v |= h - 'a' + 10;
          else if (h >= 'A' && h <= 'F') v |= h - 'A' + 10;
          else return false;
        }
        i += 4;
        // The protocol is ASCII; anything beyond is replaced, not lost.
        out += (v < 0x80) ? (char)v : '?';
        break;
      }
      default: return false;
    }
  }
  return true;
}

std::string identity_frame(uint8_t platform, const std::string &name,
                           const std::string &cred) {
  std::string f = "{\"t\":\"identity\",\"platform\":" +
                  std::to_string((unsigned)platform) +
                  ",\"name\":\"" + json_escape(name) + "\"";
  if (!cred.empty()) f += ",\"cred\":\"" + json_escape(cred) + "\"";
  f += "}";
  return f;
}

std::string lookup_frame(const std::string &jids) {
  return "{\"t\":\"lookup\",\"jids\":\"" + json_escape(jids) + "\"}";
}

std::string join_query(const std::string &code, bool rejoin,
                       const std::string &rejoin_token) {
  std::string upper;
  for (size_t i = 0; i < code.size(); i++) {
    char c = code[i];
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    upper += c;
  }
  std::string q = "?role=join&code=" + upper;
  if (rejoin) q += "&rejoin=1";
  // E2e hook (test/e2e/rejoin_auth.sh): simulate a pre-token client build in
  // a mixed room so the worker takes its legacy fallback and the host's live
  // DataChannel PeerJoin guard is exercised directly.
  static bool no_rt = getenv("NEWTONIA_NET_TEST_NO_REJOIN_TOKEN") != NULL;
  if (no_rt) return q;
  if (!rejoin_token.empty()) {
    std::string clean;
    for (size_t i = 0; i < rejoin_token.size() && clean.size() < 64; i++) {
      char c = rejoin_token[i];
      if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
          (c >= 'A' && c <= 'Z') || c == '-' || c == '_')
        clean += c;
    }
    q += "&rt=" + (clean.empty() ? std::string("1") : clean);
  } else {
    q += "&rt=1";
  }
  return q;
}

std::string seats_frame(int free, const std::string &jids) {
  if (free < 0) free = 0;
  return "{\"t\":\"seats\",\"free\":" + std::to_string(free) +
         ",\"jids\":\"" + json_escape(jids) + "\"}";
}

// Locate the value text of a bare (unquoted) scalar field "key":<value>.
// Returns the [begin,end) span of the value, or false if the key is absent
// or immediately followed by a string (which json_field handles instead).
static bool scalar_span(const std::string &json, const char *key,
                        size_t &begin, size_t &end) {
  std::string needle = "\"";
  needle += key;
  needle += "\":";
  size_t at = json.find(needle);
  if (at == std::string::npos) return false;
  size_t i = at + needle.size();
  while (i < json.size() && (json[i] == ' ' || json[i] == '\t')) i++;
  if (i >= json.size() || json[i] == '"') return false;  // a string value
  begin = i;
  while (i < json.size() && json[i] != ',' && json[i] != '}' &&
         json[i] != ' ' && json[i] != '\t')
    i++;
  end = i;
  return end > begin;
}

bool json_uint_field(const std::string &json, const char *key, unsigned &out) {
  size_t b, e;
  if (!scalar_span(json, key, b, e)) return false;
  unsigned v = 0;
  bool any = false;
  for (size_t i = b; i < e; i++) {
    if (json[i] < '0' || json[i] > '9') return false;
    v = v * 10 + (unsigned)(json[i] - '0');
    any = true;
  }
  if (!any) return false;
  out = v;
  return true;
}

bool json_bool_field(const std::string &json, const char *key, bool &out) {
  size_t b, e;
  if (!scalar_span(json, key, b, e)) return false;
  std::string v = json.substr(b, e - b);
  if (v == "true" || v == "1") { out = true; return true; }
  if (v == "false" || v == "0") { out = false; return true; }
  return false;
}

bool json_field(const std::string &json, const char *key, std::string &out) {
  std::string needle = "\"";
  needle += key;
  needle += "\":\"";
  size_t at = json.find(needle);
  if (at == std::string::npos) return false;
  size_t begin = at + needle.size();
  size_t i = begin;
  while (i < json.size()) {
    if (json[i] == '\\') { i += 2; continue; }
    if (json[i] == '"') break;
    i++;
  }
  if (i >= json.size()) return false;
  return unescape_into(json, begin, i, out);
}

std::string offer_frame(const std::string &sdp, const std::string &to) {
  std::string f = "{\"t\":\"offer\",\"pv\":\"" +
                  std::to_string(Net::PROTO_VERSION) + "\"";
  if (!to.empty()) f += ",\"to\":\"" + json_escape(to) + "\"";
  return f + ",\"sdp\":\"" + json_escape(sdp) + "\"}";
}

std::string answer_frame(const std::string &sdp) {
  return "{\"t\":\"answer\",\"pv\":\"" + std::to_string(Net::PROTO_VERSION) +
         "\",\"sdp\":\"" + json_escape(sdp) + "\"}";
}

std::string cand_frame(const std::string &mid, const std::string &cand,
                       const std::string &to) {
  std::string f = "{\"t\":\"cand\",\"mid\":\"" + json_escape(mid) + "\"";
  if (!to.empty()) f += ",\"to\":\"" + json_escape(to) + "\"";
  return f + ",\"cand\":\"" + json_escape(cand) + "\"}";
}

bool parse_frame(const std::string &frame, NetSignal::Event &ev) {
  std::string t;
  if (!json_field(frame, "t", t)) return false;
  // Wholesale reset: a reused Event must never leak a prior frame's values
  // into this one. Field-by-field clearing is exactly how the ban-token
  // field got missed (a tokenless identity frame inherited the previous
  // frame's key and banned the WRONG account) — a new Event field is now
  // covered here by construction. The polls reset the same way before
  // their synthesized (non-parsed) events.
  ev = NetSignal::Event();
  if (t == "room") {
    ev.kind = NetSignal::Event::Room;
    json_field(frame, "token", ev.text2);  // reclaim token (M3-1)
    return json_field(frame, "code", ev.text);
  }
  if (t == "joined") {
    ev.kind = NetSignal::Event::Joined;
    json_field(frame, "token", ev.text2);  // seat-bound rejoin token (W-02)
    return true;
  }
  if (t == "lookready") { ev.kind = NetSignal::Event::LookReady; return true; }
  if (t == "looked") {
    ev.kind = NetSignal::Event::Looked;
    json_field(frame, "jids", ev.text);
    json_field(frame, "pending", ev.text2);
    json_bool_field(frame, "ok", ev.verified);
    return true;
  }
  if (t == "ice") {
    std::string u, n, p;
    if (!json_field(frame, "urls", u)) return false;
    json_field(frame, "username", n);
    json_field(frame, "credential", p);
    ev.kind = NetSignal::Event::Ice;
    ev.text = u + "\n" + n + "\n" + p;
    return true;
  }
  if (t == "cand") {
    ev.kind = NetSignal::Event::Cand;
    json_field(frame, "mid", ev.text2);
    json_field(frame, "from", ev.peer);  // sending joiner (host side, PB-D5)
    return json_field(frame, "cand", ev.text);
  }
  if (t == "offer") {
    ev.kind = NetSignal::Event::Offer;
    json_field(frame, "pv", ev.text2);  // peer PROTO_VERSION; empty = old build
    return json_field(frame, "sdp", ev.text);
  }
  if (t == "answer") {
    ev.kind = NetSignal::Event::Answer;
    json_field(frame, "pv", ev.text2);
    json_field(frame, "from", ev.peer);  // answering joiner (PB-D5)
    return json_field(frame, "sdp", ev.text);
  }
  if (t == "identity") {
    // Worker peer attestation (NETPLAY.md V0): {role, platform, name,
    // verified}. Name is optional (badge-only / role-labelled); platform and
    // verified are JSON scalars. The name is sanitized by the consumer.
    ev.kind = NetSignal::Event::Identity;
    json_field(frame, "role", ev.text2);
    json_field(frame, "name", ev.text);
    json_field(frame, "from", ev.peer);  // which joiner (host side, PB-D5)
    // The worker's ban token; absent from an old worker (ev.key stays "").
    json_field(frame, "key", ev.key);
    // Xbox user id, Xbox to Xbox only (see NetIdentity::platform_account).
    json_field(frame, "xuid", ev.account);
    unsigned plat = 0;
    ev.platform = json_uint_field(frame, "platform", plat) ? (uint8_t)plat : 0;
    bool ver = false;
    ev.verified = json_bool_field(frame, "verified", ver) ? ver : false;
    return true;
  }
  if (t == "err")    { ev.kind = NetSignal::Event::Error;  json_field(frame, "reason", ev.text); return true; }
  if (t == "peer") {
    std::string e;
    if (!json_field(frame, "ev", e)) return false;
    json_field(frame, "from", ev.peer);  // which joiner (host side, PB-D5)
    if (e == "join") {
      ev.kind = NetSignal::Event::PeerJoin;
      bool rj = false;
      ev.rejoin = json_bool_field(frame, "rejoin", rj) ? rj : false;
      return true;
    }
    if (e == "waiting") { ev.kind = NetSignal::Event::PeerWaiting; return true; }
    if (e == "leave" || e == "host-lost") { ev.kind = NetSignal::Event::PeerLeave; return true; }
    if (e == "host-back") { ev.kind = NetSignal::Event::HostBack; return true; }
    return false;  // unknown peer events are skipped
  }
  return false;
}

}  // namespace NetSig

// ---- self-test -----------------------------------------------------------

#if defined(NEWTONIA_NET_RTC)

#include <SDL.h>

#include "net_transport.h"  // net_selftest_shutdown

#include <chrono>
#include <iostream>
#include <thread>

namespace {
bool wait_event(NetSignal *s, NetSignal::Event::Kind want,
                NetSignal::Event &ev, int ms) {
  for (int i = 0; i < ms / 50; i++) {
    while (s->poll(ev)) {
      if (ev.kind == want) return true;
      if (ev.kind == NetSignal::Event::Error ||
          ev.kind == NetSignal::Event::Closed) {
        // Say WHY. Without this every failure looks the same from outside:
        // a relay that rate-limited the caller reads exactly like a broken
        // CA bundle, which is the most alarming thing this test can report
        // (TESTING.md, per-platform TLS pass) and the one CI cannot tell
        // apart on its own.
        // BOTH streams, deliberately. SDL_Log is where the net logs live
        // and is what logcat / Console.app show for the manual mobile
        // passes — but on Apple it goes through NSLog, which reaches a
        // terminal and not a CI pipe, so on macOS it would be invisible to
        // the very gate that needs it. std::cout is the stream the verdict
        // line already uses (glut.cpp), so it is captured everywhere.
        const char *kind =
            ev.kind == NetSignal::Event::Error ? "error" : "closed";
        SDL_Log("net_signal_selftest: %s%s%s", kind,
                ev.text.empty() ? "" : " - ", ev.text.c_str());
        std::cout << "net_signal_selftest: " << kind
                  << (ev.text.empty() ? "" : " - ") << ev.text << std::endl;
        return false;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  // Timed out with no error and no close — a blackholed or stalled
  // connection. Say so for the same reason the branch above does: a FAIL
  // with no reason is the one outcome a trust-path gate must never
  // produce, and this is the path that reaches it in silence.
  SDL_Log("net_signal_selftest: timed out after %d ms waiting for the relay",
          ms);
  std::cout << "net_signal_selftest: timed out after " << ms
            << " ms waiting for the relay" << std::endl;
  return false;
}
}  // namespace

static bool signal_selftest_run(bool leave_open) {
  std::string url = net_signal_url();
  SDL_Log("net_signal_selftest: relay %s", url.c_str());

  NetSignal *host = NetSignal::create();
  NetSignal *join = NetSignal::create();
  if (!host || !join) { delete host; delete join; return false; }

  bool ok = false;
  NetSignal::Event ev;
  do {
    host->connect_host(url);
    if (!wait_event(host, NetSignal::Event::Room, ev, 10000)) break;
    std::string code = ev.text;
    SDL_Log("net_signal_selftest: room %s", code.c_str());

    join->connect_join(url, code, false);
    if (!wait_event(join, NetSignal::Event::Joined, ev, 10000)) break;

    host->send_offer("SELFTEST-OFFER\r\nv=0");
    if (!wait_event(join, NetSignal::Event::Offer, ev, 10000)) break;
    if (ev.text != "SELFTEST-OFFER\r\nv=0") break;

    join->send_answer("SELFTEST-ANSWER\r\nv=0");
    if (!wait_event(host, NetSignal::Event::Answer, ev, 10000)) break;
    if (ev.text != "SELFTEST-ANSWER\r\nv=0") break;

    ok = true;
  } while (0);

  SDL_Log("net_signal_selftest: %s", ok ? "PASS" : "FAIL");
  if (leave_open) {
    // Neither socket is closed or deleted: the library has to stop under
    // them, as it does when the window is closed in a room.
    net_selftest_shutdown("the relay sockets");
    return ok;
  }
  host->close();
  join->close();
  delete host;
  delete join;
  return ok;
}

bool net_signal_selftest() { return signal_selftest_run(false); }
bool net_signal_selftest_quit() { return signal_selftest_run(true); }

#else

bool net_signal_selftest() { return false; }
bool net_signal_selftest_quit() { return false; }

#endif

// ---- factory ---------------------------------------------------------------

#if defined(NEWTONIA_NET_DISABLED)
// Force-disabled build (public web deploys): never opens a signal socket.
NetSignal *NetSignal::create() { return nullptr; }
#elif defined(NEWTONIA_NET_RTC)
NetSignal *net_signal_create_rtc();
NetSignal *NetSignal::create() { return net_signal_create_rtc(); }
#elif defined(__EMSCRIPTEN__)
NetSignal *net_signal_create_web();
NetSignal *NetSignal::create() { return net_signal_create_web(); }
#else
NetSignal *NetSignal::create() { return nullptr; }
#endif
