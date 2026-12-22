// Native netplay backend over the libdatachannel C API (rtc/rtc.h).
// The whole file compiles away unless NEWTONIA_NET_RTC is defined, which
// only xbox/CMakeLists.txt does (NEWTONIA_NET=ON) — every other build glob
// picks this file up as an empty translation unit.
//
// Threading model: libdatachannel fires all callbacks on its own worker
// threads. Callbacks only enqueue into a mutex-guarded deque or flip
// atomic flags; the game consumes everything from the main thread via
// poll()/the const accessors. No rtc call ever blocks the game loop.
//
// Signaling is non-trickle: local_description_ready() only flips once ICE
// gathering completes, so local_description() returns the full SDP with
// every candidate embedded — ready for the clipboard copy-paste flow.

#ifdef NEWTONIA_NET_RTC

#include "net_transport.h"
#include "net_protocol.h"  // NET_LOG
#include "net_rtc_handles.h"

#include <rtc/rtc.h>
#include <SDL.h>  // SDL_Log / SDL_GetTicks for net_shutdown

#include <chrono>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <map>
#include <set>

namespace {

// The platform's preferred UDP port (net_preferred_udp_port) is one socket
// per port number: the ports transports currently hold, so a connection
// still on an old preferred port doesn't keep a new one from being used
// after the platform changes it.
std::mutex s_port_mutex;
std::set<unsigned short> s_ports_held;

// Self-test override for net_preferred_udp_port() (-1 = off), so the
// changed-port case can be driven in one process: net_selftest_ports().
std::atomic<int> s_test_port(-1);

unsigned short preferred_port() {
  int t = s_test_port.load();
  return t >= 0 ? (unsigned short)t : net_preferred_udp_port();
}

bool reserve_port(unsigned short port) {
  std::lock_guard<std::mutex> lock(s_port_mutex);
  return s_ports_held.insert(port).second;
}

void release_reserved_port(unsigned short port) {
  std::lock_guard<std::mutex> lock(s_port_mutex);
  s_ports_held.erase(port);
}

// A preferred port whose connection finished gathering with TURN servers
// configured and no relay candidate. The usual cause is a TURN allocation
// this address still holds from a game that was killed (a crash, the
// system ending a suspended game): a TURN server allows one allocation
// per client address, a dead process cannot release its own, and a new
// one cannot release it either (the credentials differ), so the port gets
// error 437 until the old allocation expires - ten minutes by default
// (field, 2026-12-13). Connections made meanwhile leave from an ephemeral
// port, whose address is new to the TURN server, so a peer that needs the
// relay gets in on its retry.
const int PORT_NO_RELAY_MS = 10 * 60 * 1000;
// NEWTONIA_NET_TEST_PORT_NO_RELAY_MS shortens it for the self-test.
int port_no_relay_ms() {
  static const int ms = []() {
    const char *e = std::getenv("NEWTONIA_NET_TEST_PORT_NO_RELAY_MS");
    int v = e ? std::atoi(e) : 0;
    return v > 0 ? v : PORT_NO_RELAY_MS;
  }();
  return ms;
}
std::map<unsigned short, std::chrono::steady_clock::time_point>
    s_ports_no_relay;

void mark_port_no_relay(unsigned short port) {
  std::lock_guard<std::mutex> lock(s_port_mutex);
  s_ports_no_relay[port] = std::chrono::steady_clock::now();
}

// Milliseconds since the port last came up without a relay, -1 when it
// has not inside PORT_NO_RELAY_MS.
int port_no_relay_age(unsigned short port) {
  std::lock_guard<std::mutex> lock(s_port_mutex);
  std::map<unsigned short, std::chrono::steady_clock::time_point>::iterator
      it = s_ports_no_relay.find(port);
  if (it == s_ports_no_relay.end()) return -1;
  int age = (int)std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - it->second).count();
  if (age >= port_no_relay_ms()) {
    s_ports_no_relay.erase(it);
    return -1;
  }
  return age;
}

const char *STUN_SERVER = "stun:stun.l.google.com:19302";

class RtcTransport : public NetTransport {
public:
  void set_ice_servers(const std::vector<std::string> &servers) override {
    // Each entry is "urls\nusername\ncredential" (Cloudflare Calls TURN via
    // the signal relay). libdatachannel takes credentials embedded in the
    // URL: turn:USER:PASS@host:port?transport=udp
    ice_extra_.clear();
    // A/B test hook (stall diagnosis): NEWTONIA_NET_TURN="urls|user|cred"
    // REPLACES the relay-minted TURN server, so a session can run against
    // a different provider — stalls that vanish indict the usual one,
    // stalls that persist indict our stack. Combine with force-relay.
    if (const char *ov = std::getenv("NEWTONIA_NET_TURN")) {
      std::string s(ov);
      size_t a = s.find('|');
      size_t b = a == std::string::npos ? std::string::npos : s.find('|', a + 1);
      std::string urls = s.substr(0, a);
      size_t scheme = urls.find(':');
      if (a != std::string::npos && b != std::string::npos &&
          scheme != std::string::npos) {
        std::string user = s.substr(a + 1, b - a - 1);
        std::string cred = s.substr(b + 1);
        ice_extra_.push_back(urls.substr(0, scheme + 1) + user + ":" + cred +
                             "@" + urls.substr(scheme + 1));
      } else {
        ice_extra_.push_back(urls);
      }
      NET_LOG("net: TURN override active (%s)\n", urls.c_str());
      return;
    }
    for (size_t i = 0; i < servers.size(); i++) {
      const std::string &s = servers[i];
      size_t a = s.find('\n');
      if (a == std::string::npos) { ice_extra_.push_back(s); continue; }
      size_t b = s.find('\n', a + 1);
      std::string urls = s.substr(0, a);
      std::string user = s.substr(a + 1, b == std::string::npos ? std::string::npos : b - a - 1);
      std::string cred = b == std::string::npos ? "" : s.substr(b + 1);
      size_t scheme = urls.find(':');
      if (scheme == std::string::npos || user.empty()) {
        ice_extra_.push_back(urls);
      } else {
        ice_extra_.push_back(urls.substr(0, scheme + 1) + user + ":" + cred +
                             "@" + urls.substr(scheme + 1));
      }
    }
  }

  RtcTransport()
      : pc_(-1), dc_rel_(-1), dc_unrel_(-1),
        rel_open_(false), unrel_open_(false),
        desc_ready_(false), failed_(false), closed_(false) {}

  ~RtcTransport() { close(); }

  void start_host() override {
    open_peer();
    if (pc_ < 0) return;

    // Creating the first channel kicks off negotiation; the second one is
    // negotiated in-band over the same SCTP association.
    dc_rel_ = rtcCreateDataChannel(pc_, "rel");
    if (dc_rel_ < 0 && retry_without_port()) {
      if (pc_ < 0) return;
      dc_rel_ = rtcCreateDataChannel(pc_, "rel");
    }

    rtcDataChannelInit init;
    std::memset(&init, 0, sizeof(init));
    init.reliability.unordered = true;
    init.reliability.unreliable = true;
    init.reliability.maxRetransmits = 0;
    dc_unrel_ = rtcCreateDataChannelEx(pc_, "unrel", &init);

    if (dc_rel_ < 0 || dc_unrel_ < 0) {
      failed_ = true;
      return;
    }
    adopt_channel(dc_rel_, true);
    adopt_channel(dc_unrel_, false);
    gather_start_ = std::chrono::steady_clock::now();
    gather_started_ = true;
  }

  void start_join(const std::string &remote_offer) override {
    open_peer();
    if (pc_ < 0) return;
    // The answer is generated automatically; channels arrive through
    // on_data_channel once the connection establishes.
    int rc = rtcSetRemoteDescription(pc_, remote_offer.c_str(), "offer");
    if (rc < 0 && retry_without_port()) {
      if (pc_ < 0) return;
      rc = rtcSetRemoteDescription(pc_, remote_offer.c_str(), "offer");
    }
    if (rc < 0) {
      failed_ = true;
      return;
    }
    gather_start_ = std::chrono::steady_clock::now();
    gather_started_ = true;
  }

  void set_force_relay(bool on) override { relay_only_ = on; }

  void set_lan_only(bool on) override { lan_only_ = on; }

  // ---- trickle ICE (M3-2b) ----
  void set_trickle(bool on) override { trickle_ = on; }

  bool poll_local_candidate(std::string &out) override {
    std::lock_guard<std::mutex> lock(cand_mutex_);
    if (cand_out_.empty()) return false;
    out = cand_out_.front();
    cand_out_.pop_front();
    return true;
  }

  void add_remote_candidate(const std::string &mid,
                            const std::string &cand) override {
    if (pc_ < 0) return;
    // Relay-only must also filter REMOTE candidates: libdatachannel's
    // iceTransportPolicy only stops non-relay candidates being SIGNALED —
    // the agent still fires connectivity checks from its own host sockets
    // at whatever peer addresses it learns, so a one-sided force happily
    // connected host/host straight across the LAN (Glenn caught it: the
    // policy-ACTIVE log line followed by "ice path host/host"). With only
    // the peer's relay endpoint known, every pair must traverse TURN.
    // (Room flow always trickles; the manual clipboard flow isn't a
    // force-relay test path.)
    if (relay_policy() && cand_type(cand.c_str()) != "relay") {
      NET_LOG("net: relay-only - dropped remote %s candidate\n",
              cand_type(cand.c_str()).c_str());
      return;
    }
    // Test hook (test/e2e/relay_retry.sh mode 6): hold every remote
    // candidate for N ms, on both ends, so a loopback pair stays
    // unconnected long enough for something to happen meanwhile.
    static int cand_hold = -1;
    if (cand_hold < 0) {
      const char *e = std::getenv("NEWTONIA_NET_TEST_CAND_HOLD_MS");
      cand_hold = (e && e[0]) ? std::atoi(e) : 0;
    }
    if (cand_hold > 0) {
      std::lock_guard<std::mutex> lock(held_mutex_);
      if (held_cands_.empty())
        held_until_ = std::chrono::steady_clock::now() +
                      std::chrono::milliseconds(cand_hold);
      held_cands_.push_back(std::make_pair(mid, cand));
      return;
    }
    rtcAddRemoteCandidate(pc_, cand.c_str(), mid.c_str());
  }

  bool local_description_ready() const override {
    if (desc_ready_) return true;
    // Mirror of the web backend's descTimeoutMs fallback: slow or filtered
    // STUN (e.g. a Windows firewall quietly eating UDP) can stall gathering
    // for tens of seconds before it reports complete. After 8 s, snapshot
    // the SDP with whatever candidates exist — host candidates gather
    // instantly and are enough for LAN/same-machine play; the completed
    // description still replaces this one if gathering finishes later.
    if (gather_started_ && pc_ >= 0 &&
        std::chrono::steady_clock::now() - gather_start_ >
            std::chrono::seconds(8)) {
      char buffer[8192];
      int size = rtcGetLocalDescription(pc_, buffer, (int)sizeof(buffer));
      if (size > 0) {
        std::lock_guard<std::mutex> lock(desc_mutex_);
        local_desc_.assign(buffer);
        desc_ready_ = true;
      }
    }
    return desc_ready_;
  }

  std::string local_description() const override {
    std::lock_guard<std::mutex> lock(desc_mutex_);
    return local_desc_;
  }

  void set_remote_answer(const std::string &remote_answer) override {
    if (pc_ < 0) return;
    if (rtcSetRemoteDescription(pc_, remote_answer.c_str(), "answer") < 0)
      failed_ = true;
  }

  bool connected() const override {
    release_held_candidates();
    return rel_open_ && unrel_open_;
  }
  // NEWTONIA_NET_TEST_CAND_HOLD_MS: apply the held candidates once due.
  // Here because both ends ask connected() every tick while pairing.
  void release_held_candidates() const {
    std::lock_guard<std::mutex> lock(held_mutex_);
    if (held_cands_.empty() || pc_ < 0 ||
        std::chrono::steady_clock::now() < held_until_)
      return;
    for (size_t i = 0; i < held_cands_.size(); i++)
      rtcAddRemoteCandidate(pc_, held_cands_[i].second.c_str(),
                            held_cands_[i].first.c_str());
    held_cands_.clear();
  }
  bool failed() const override { return failed_ || relay_unavailable(); }

  // Relay-only and no TURN relay candidate yet, past the point where one
  // could still arrive. A healthy allocation answers in well under a
  // second; libjuice's own verdict comes only after its whole Allocate
  // retransmission ladder (~23.5 s), and the ICE agent then sits out its
  // connectivity timer as well, so a dead allocation used to cost a joiner
  // a full minute before "COULD NOT CONNECT". Field, Xbox dev kit
  // 2026-11-02: one join's Allocates to turn.cloudflare.com went
  // unanswered for all 23.5 s while the SAME socket's STUN bindings to
  // stun.cloudflare.com kept succeeding, and a fresh join seconds later
  // allocated at once (with the very same credentials) - so the remedy
  // is a fresh transport, not waiting longer. RELAY_WAIT_MS leaves room
  // for four Allocate retransmissions on a lossy path.
  static const int RELAY_WAIT_MS = 10000;
  bool relay_unavailable() const override {
    if (!gather_started_ || pc_ < 0 || relay_seen_ || !relay_policy())
      return false;
    if (rel_open_ || unrel_open_) return false;
    int waited = (int)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - gather_start_).count();
    if (!gather_done_ && waited < RELAY_WAIT_MS) return false;
    if (!relay_fail_logged_.exchange(true))
      NET_LOG("net: relay-only - no TURN relay after %d ms (%s, %d TURN"
              " server(s)) - this transport cannot connect\n",
              waited, gather_done_ ? "gathering ended" : "still waiting",
              (int)ice_extra_.size());
    return true;
  }

  int buffered_amount() const override {
    int total = 0, b;
    if (dc_rel_ >= 0 && (b = rtcGetBufferedAmount(dc_rel_)) > 0) total += b;
    if (dc_unrel_ >= 0 && (b = rtcGetBufferedAmount(dc_unrel_)) > 0) total += b;
    return total;
  }

  void send_reliable(const void *data, size_t size) override {
    if (rel_open_)
      rtcSendMessage(dc_rel_, (const char *)data, (int)size);
  }

  void send_unreliable(const void *data, size_t size) override {
    if (unrel_open_)
      rtcSendMessage(dc_unrel_, (const char *)data, (int)size);
  }

  bool poll(std::vector<unsigned char> &out) override {
    std::lock_guard<std::mutex> lock(inbox_mutex_);
    if (inbox_.empty()) return false;
    // Test hook: NEWTONIA_NET_TEST_RX_DELAY_MS holds every received
    // message for N ms — RTT-realistic staleness on a loopback pair
    // (the container has no netem; TESTING.md's iptables rig covers
    // loss, this covers latency).
    static int rx_delay = -1;
    if (rx_delay < 0) {
      const char *e = std::getenv("NEWTONIA_NET_TEST_RX_DELAY_MS");
      rx_delay = (e && e[0]) ? std::atoi(e) : 0;
    }
    if (rx_delay > 0) {
      uint64_t now = (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count();
      if (inbox_t_.front() + (uint64_t)rx_delay > now) return false;
    }
    out.swap(inbox_.front());
    inbox_.pop_front();
    if (!inbox_t_.empty()) inbox_t_.pop_front();
    return true;
  }

  std::string connection_info() const override {
    if (pc_ < 0 || !connected()) return std::string();
    char local[512], remote[512];
    if (rtcGetSelectedCandidatePair(pc_, local, (int)sizeof(local), remote,
                                    (int)sizeof(remote)) < 0)
      return std::string();
    return cand_type(local) + "/" + cand_type(remote);
  }

  void close() override {
    if (closed_) return;
    closed_ = true;
    if (dc_rel_ >= 0) {
      rtcDeleteDataChannel(dc_rel_);
      rtc_handle_closed(dc_rel_);
      dc_rel_ = -1;
    }
    if (dc_unrel_ >= 0) {
      rtcDeleteDataChannel(dc_unrel_);
      rtc_handle_closed(dc_unrel_);
      dc_unrel_ = -1;
    }
    if (pc_ >= 0) {
      rtcDeletePeerConnection(pc_);
      rtc_handle_closed(pc_);
      pc_ = -1;
    }
    note_relay_missing();
    release_port();
    rel_open_ = false;
    unrel_open_ = false;
  }

private:
  // The platform's preferred UDP port (net_preferred_udp_port) is one
  // socket, so at most one transport in the process may hold it.
  void release_port() {
    if (port_ == 0) return;
    release_reserved_port(port_);
    port_ = 0;
  }

  // Closing a connection that sat on the preferred port, asked TURN and
  // has no relay candidate RELAY_MISS_MS on: set the port aside now
  // (s_ports_no_relay). The mark at the end of gathering is not enough by
  // itself: gathering ends only when every server has answered or timed
  // out, and with a silent STUN server that is some 23 s, past the
  // lobby's 10 s relay-only and 15 s connect deadlines. The caller's
  // retry would re-pin the same port before the mark existed and be
  // refused again. A healthy allocation answers well inside a second and
  // the 437 retries give up after about four, so five is no relay.
  static const int RELAY_MISS_MS = 5000;
  void note_relay_missing() {
    const unsigned short pinned = port_;
    if (!pinned || !peer_turn_ || !gather_started_ || relay_seen_) return;
    // A peer whose gathering ended was dealt with there. Marking again
    // here would restart the ten minutes at the end of a long direct
    // session, long after the old allocation had expired, and cost the
    // next game its preferred port for nothing.
    if (gather_done_) return;
    int waited = (int)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - gather_start_).count();
    if (waited < RELAY_MISS_MS || waited >= port_no_relay_ms() ||
        port_no_relay_age(pinned) >= 0)
      return;
    mark_port_no_relay(pinned);
    NET_LOG("net: closed with no TURN relay on preferred UDP port %u after"
            " %d ms - later connections use an ephemeral port for %d min\n",
            (unsigned)pinned, waited, port_no_relay_ms() / 60000);
  }

  // The ICE agent binds its socket when negotiation starts (the host's
  // first channel, the joiner's remote offer), so a pinned port that is
  // busy surfaces there as a failed call. Rebuild the peer connection on
  // an ephemeral port and let the caller try again; false when no port
  // was pinned, so the failure is a real one.
  bool retry_without_port() {
    if (port_ == 0) return false;
    NET_LOG("net: could not bind UDP port %u - using an ephemeral port\n",
            (unsigned)port_);
    if (pc_ >= 0) {
      // Quiesce the failed peer before it goes: detach every callback, so
      // nothing it publishes while closing (its CLOSED state, a stray
      // description or candidate) reaches the replacement's state.
      rtcSetLocalDescriptionCallback(pc_, nullptr);
      rtcSetLocalCandidateCallback(pc_, nullptr);
      rtcSetStateChangeCallback(pc_, nullptr);
      rtcSetGatheringStateChangeCallback(pc_, nullptr);
      rtcSetDataChannelCallback(pc_, nullptr);
      rtcDeletePeerConnection(pc_);
      rtc_handle_closed(pc_);
      pc_ = -1;
    }
    dc_rel_ = dc_unrel_ = -1;
    release_port();
    // Nothing of the failed negotiation may leak into the new one: its
    // ICE credentials differ, so an old SDP or candidate would be wrong.
    {
      std::lock_guard<std::mutex> lock(desc_mutex_);
      local_desc_.clear();
    }
    {
      std::lock_guard<std::mutex> lock(cand_mutex_);
      cand_out_.clear();
    }
    desc_ready_ = false;
    gather_done_ = false;
    relay_seen_ = false;
    relay_fail_logged_ = false;
    rel_open_ = unrel_open_ = false;
    no_port_ = true;
    failed_ = false;
    open_peer();
    return true;
  }

  // The token after " typ " in a candidate line (host/srflx/prflx/relay).
  static std::string cand_type(const char *cand) {
    const char *t = std::strstr(cand, " typ ");
    if (!t) return "?";
    t += 5;
    const char *e = t;
    while (*e && *e != ' ') e++;
    return std::string(t, (size_t)(e - t));
  }

  // NEWTONIA_NET_FORCE_RELAY=1: relay-only ICE for TURN testing — a
  // loopback/LAN pair would otherwise always pick the direct path and
  // the relay (and its credential lifetime) would go unexercised.
  static bool force_relay() {
    static int on = -1;
    if (on < 0) {
      const char *e = std::getenv("NEWTONIA_NET_FORCE_RELAY");
      on = (e && e[0] && e[0] != '0') ? 1 : 0;
    }
    return on != 0;
  }

  // NEWTONIA_NET_RELAY_ONLY (a build define, set by ports whose platform
  // asks that players' IP addresses stay hidden): every internet pairing is
  // relay-only, so the other player only ever sees the TURN server's address
  // for this one. That needs the libjuice hunks in
  // patches/libdatachannel-ws-ca-cert.patch: the stock ICE agent also sent
  // checks from its own socket to the peer's relay, whose TURN server passes
  // the sender's address on. The same define flags the signalling socket
  // (net_signal_rtc.cpp), and the worker then strips the other player's
  // direct candidates before they reach this side too. LAN pairings
  // are exempt: they carry no ICE servers at all, so they have no relay to
  // use, and a local address is no exposure.
  bool relay_policy() const {
#if defined(NEWTONIA_NET_RELAY_ONLY)
    if (!lan_only_) return true;
#endif
    return force_relay() || relay_only_;
  }

  void open_peer() {
    // Deep-diagnosis tap (stall hunt): NEWTONIA_NET_RTC_LOG=warn|info|
    // debug|verbose forwards libdatachannel/libjuice's own logger to
    // stdout — ICE checks, TURN allocation/permission/channel-bind
    // traffic and SCTP state changes, timestamped like every NET_LOG
    // line so they land on the same timeline as the gap forensics.
    // Opt-in; debug+ is very chatty.
    static bool rtc_log_inited = false;
    if (!rtc_log_inited) {
      rtc_log_inited = true;
      const char *lv = std::getenv("NEWTONIA_NET_RTC_LOG");
#if defined(NEWTONIA_GDK_CONSOLE)
      if (!lv && Net::net_console_rtc_log()) lv = "info";
#endif
      if (lv) {
        rtcLogLevel level = RTC_LOG_INFO;
        if (!std::strcmp(lv, "warn")) level = RTC_LOG_WARNING;
        else if (!std::strcmp(lv, "debug")) level = RTC_LOG_DEBUG;
        else if (!std::strcmp(lv, "verbose")) level = RTC_LOG_VERBOSE;
        rtcInitLogger(level, [](rtcLogLevel l, const char *m) {
#if defined(NEWTONIA_GDK_CONSOLE)
          char line[1024];
          std::snprintf(line, sizeof line, "%s%9.3f rtc[%d]: %s\n",
                        Net::net_log_role(), Net::net_log_secs(), (int)l,
                        m ? m : "");
          Net::net_console_log(line);
#else
          std::printf("%s%9.3f rtc[%d]: %s\n", Net::net_log_role(),
                      Net::net_log_secs(), (int)l, m ? m : "");
          std::fflush(stdout);
#endif
        });
      }
    }

    // SCTP tuning for sparse real-time game traffic (global; applies to
    // peer connections created after it). Every DataChannel — the
    // "unreliable" one included — rides ONE SCTP association, and with
    // only ~10 small messages a second in flight a lost packet rarely
    // gathers the 3 duplicate SACKs fast-retransmit needs: recovery
    // waits for the retransmission timeout, and the stock ~1 s RTO froze
    // the whole association (measured: 0.6-1.7 s input blackouts on a
    // relay path whose ICMP ping was clean). Tighter RTO bounds cut such
    // stalls to ~200-500 ms; the 10 ms SACK delay speeds the peer's loss
    // reports the same way. Browsers expose no equivalent, so web
    // clients keep the stock behaviour.
    static bool sctp_tuned = false;
    if (!sctp_tuned) {
      sctp_tuned = true;
      rtcSctpSettings s;
      std::memset(&s, 0, sizeof(s));  // 0 = library default elsewhere
      s.minRetransmitTimeoutMs = 200;
      s.initialRetransmitTimeoutMs = 500;
      s.maxRetransmitTimeoutMs = 1500;
      s.delayedSackTimeMs = 10;
      // The RTO cap has a side effect: the association's retransmit
      // budget (stock ~10 attempts) burns through in ~12 s of continuous
      // loss instead of the stock ~minute, killing the session into the
      // pause/rejoin cycle on outages it used to just freeze through.
      // More attempts restore long-outage tolerance (~45 s) while keeping
      // the fast per-packet recovery the tight RTOs buy.
      s.maxRetransmitAttempts = 30;
      // The 10.000 s stall metronome: libdatachannel enables SCTP
      // HEARTBEATs at a 10 s default, and on relay paths every heartbeat
      // coincided with a 0.4-1.7 s bidirectional stall of the whole
      // association — Glenn's gap starts sat on an exact 10.000 s grid
      // (49.998 s across five periods) while ICMP on the same link ran
      // clean, and nothing else in the stack ticks at 10 s (juice: 15 s
      // keepalive, 4-6 s jittered consent, 540 s TURN refresh). With
      // 10-125 Hz of data flowing both ways plus the app-level RX
      // watchdogs, heartbeats buy us nothing — push them out to once an
      // hour. NEWTONIA_NET_SCTP_HB_MS overrides for A/B conviction
      // (7000 must move the metronome to 7 s; 0 = library default 10 s).
      s.heartbeatIntervalMs = 3600000;
      if (const char *hb = std::getenv("NEWTONIA_NET_SCTP_HB_MS")) {
        int v = std::atoi(hb);
        s.heartbeatIntervalMs = v > 0 ? v : 0;  // 0 = library default
      }
      rtcSetSctpSettings(&s);
    }

    rtcConfiguration config;
    std::memset(&config, 0, sizeof(config));
    ice_ptrs_.clear();
    if (!lan_only_) {
      // NEWTONIA_NET_TEST_STUN: another STUN server for a test, e.g. a
      // silent address, which keeps gathering open for its full timeout.
      const char *stun = std::getenv("NEWTONIA_NET_TEST_STUN");
      ice_ptrs_.push_back(stun && *stun ? stun : STUN_SERVER);
      for (size_t i = 0; i < ice_extra_.size(); i++)
        ice_ptrs_.push_back(ice_extra_[i].c_str());
    }
    // What THIS peer was configured with, for its callbacks: ice_extra_
    // can be refilled on the game thread while the peer is gathering
    // (fresh credentials during a room reclaim), which the library's
    // thread must not read, and servers that arrive after the peer was
    // made were never asked for a relay.
    peer_turn_ = !lan_only_ && !ice_extra_.empty();
    // LAN pairing: zero ICE servers — host candidates gather instantly
    // (no offline-unreachable STUN query to wait out) and are all a
    // local network needs.
    config.iceServers = ice_ptrs_.empty() ? nullptr : &ice_ptrs_[0];
    config.iceServersCount = (int)ice_ptrs_.size();
    if (relay_policy()) {
      config.iceTransportPolicy = RTC_TRANSPORT_POLICY_RELAY;
      // The overlay proves it worked (local candidate reads "relay/");
      // this line proves the INTENT arrived — a shell export does not
      // reach a mac .app launched by double-click/open, and that failure
      // was silent ("my mac client says HOST/HOST" with the var set).
      NET_LOG("net: relay-only ICE policy ACTIVE (%s)\n",
              relay_only_ ? "0-prefix join"
              : force_relay() ? "NEWTONIA_NET_FORCE_RELAY"
                              : "relay-only build");
    } else if (std::getenv("NEWTONIA_NET_FORCE_RELAY")) {
      NET_LOG("net: NEWTONIA_NET_FORCE_RELAY present but value is '0'/off\n");
    }

    // The platform's multiplayer port, when it has one: the port its NAT
    // setup (UPnP, router forwarding, the player's own port choice) favours
    // for inbound peer traffic. LAN pairings stay on an ephemeral port;
    // they never cross a NAT. Port ranges below 1025 are ignored by
    // libdatachannel, so such a port is not worth claiming.
    if (!lan_only_ && !no_port_ && port_ == 0) {
      unsigned short want = preferred_port();
      int stale = want > 1024 ? port_no_relay_age(want) : -1;
      if (stale >= 0) {
        NET_LOG("net: preferred UDP port %u got no TURN relay %d s ago"
                " - using an ephemeral port\n", (unsigned)want, stale / 1000);
      } else if (want > 1024) {
        if (reserve_port(want)) {
          port_ = want;
          NET_LOG("net: ICE pinned to preferred UDP port %u\n",
                  (unsigned)port_);
        } else {
          NET_LOG("net: preferred UDP port %u held by another connection"
                  " - using an ephemeral port\n", (unsigned)want);
        }
      }
    }
    config.portRangeBegin = port_;
    config.portRangeEnd = port_;

    pc_ = rtcCreatePeerConnection(&config);
    if (pc_ < 0) {
      failed_ = true;
      return;
    }
    rtc_handle_opened(pc_, RTC_HANDLE_PEER);
    rtcSetUserPointer(pc_, this);
    rtcSetStateChangeCallback(pc_, &RtcTransport::on_state_change);
    rtcSetGatheringStateChangeCallback(pc_, &RtcTransport::on_gathering_state);
    rtcSetDataChannelCallback(pc_, &RtcTransport::on_data_channel);
    if (trickle_) {
      // Trickle (M3-2b): the SDP is usable the moment it exists — no
      // gathering wait; candidates stream separately via the signal relay.
      rtcSetLocalDescriptionCallback(pc_, &RtcTransport::on_local_description);
      rtcSetLocalCandidateCallback(pc_, &RtcTransport::on_local_candidate);
    }
  }

  static void RTC_API on_local_description(int, const char *sdp, const char *,
                                           void *ptr) {
    RtcTransport *self = (RtcTransport *)ptr;
    if (!sdp) return;
    std::lock_guard<std::mutex> lock(self->desc_mutex_);
    self->local_desc_.assign(sdp);
    self->desc_ready_ = true;
  }

  static void RTC_API on_local_candidate(int, const char *cand,
                                         const char *mid, void *ptr) {
    RtcTransport *self = (RtcTransport *)ptr;
    if (!cand || !cand[0]) return;  // end-of-candidates marker
    if (cand_type(cand) == "relay") self->relay_seen_ = true;
    std::lock_guard<std::mutex> lock(self->cand_mutex_);
    self->cand_out_.push_back(std::string(mid ? mid : "0") + "\n" + cand);
  }

  // Wire a channel (created locally or received remotely) into this
  // transport. Channel ids are stored before callbacks are attached, so
  // the open callback can tell rel from unrel by id.
  void adopt_channel(int dc, bool reliable) {
    if (reliable) dc_rel_ = dc; else dc_unrel_ = dc;
    rtc_handle_opened(dc, RTC_HANDLE_CHANNEL);
    rtcSetUserPointer(dc, this);
    rtcSetOpenCallback(dc, &RtcTransport::on_channel_open);
    rtcSetClosedCallback(dc, &RtcTransport::on_channel_closed);
    rtcSetMessageCallback(dc, &RtcTransport::on_message);
    // The open event may have fired before the callback was attached (the
    // join side adopts channels from on_data_channel, which can lose that
    // race) — rtcSetOpenCallback does not retro-fire, so check directly.
    if (rtcIsOpen(dc)) {
      if (reliable) rel_open_ = true; else unrel_open_ = true;
    }
  }

  // --- libdatachannel worker-thread callbacks: enqueue/flag only --------

  static void RTC_API on_state_change(int, rtcState state, void *ptr) {
    RtcTransport *self = (RtcTransport *)ptr;
    // DISCONNECTED is deliberately not fatal: it is transient per the
    // WebRTC spec and fires spuriously during slow ICE (e.g. while STUN
    // requests are still timing out). True losses surface as FAILED, a
    // channel close, or the Phase 8 dead-man switch.
    if (state == RTC_FAILED || state == RTC_CLOSED)
      self->failed_ = true;
  }

  static void RTC_API on_gathering_state(int pc, rtcGatheringState state,
                                         void *ptr) {
    RtcTransport *self = (RtcTransport *)ptr;
    if (state != RTC_GATHERING_COMPLETE) return;
    char buffer[8192];
    int size = rtcGetLocalDescription(pc, buffer, (int)sizeof(buffer));
    if (size < 0) {
      self->failed_ = true;
      return;
    }
    {
      std::lock_guard<std::mutex> lock(self->desc_mutex_);
      self->local_desc_.assign(buffer);
    }
    // Non-trickle flows never see on_local_candidate; the full SDP lists
    // the same candidates.
    if (std::strstr(buffer, " typ relay")) self->relay_seen_ = true;
    // Gathering is over, TURN was asked and gave nothing, on the
    // preferred port: see s_ports_no_relay.
    const unsigned short pinned = self->port_;
    if (pinned && !self->relay_seen_ && self->peer_turn_) {
      mark_port_no_relay(pinned);
      NET_LOG("net: no TURN relay on preferred UDP port %u - later"
              " connections use an ephemeral port for %d min\n",
              (unsigned)pinned, port_no_relay_ms() / 60000);
    }
    self->gather_done_ = true;
    self->desc_ready_ = true;
  }

  static void RTC_API on_data_channel(int, int dc, void *ptr) {
    RtcTransport *self = (RtcTransport *)ptr;
    char label[32] = {0};
    if (rtcGetDataChannelLabel(dc, label, (int)sizeof(label)) < 0) return;
    self->adopt_channel(dc, std::strcmp(label, "rel") == 0);
  }

  static void RTC_API on_channel_open(int dc, void *ptr) {
    RtcTransport *self = (RtcTransport *)ptr;
    if (dc == self->dc_rel_) self->rel_open_ = true;
    if (dc == self->dc_unrel_) self->unrel_open_ = true;
  }

  static void RTC_API on_channel_closed(int, void *ptr) {
    RtcTransport *self = (RtcTransport *)ptr;
    // Either channel closing mid-session means the peer is gone.
    if (self->rel_open_ || self->unrel_open_) self->failed_ = true;
  }

  static void RTC_API on_message(int, const char *message, int size,
                                 void *ptr) {
    RtcTransport *self = (RtcTransport *)ptr;
    // Negative size flags a string message; the protocol is binary-only,
    // but store it faithfully rather than dropping it.
    size_t n = size >= 0 ? (size_t)size : std::strlen(message);
    std::vector<unsigned char> bytes((const unsigned char *)message,
                                     (const unsigned char *)message + n);
    std::lock_guard<std::mutex> lock(self->inbox_mutex_);
    self->inbox_.push_back(std::vector<unsigned char>());
    self->inbox_.back().swap(bytes);
    self->inbox_t_.push_back((uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
  }

  int pc_;
  int dc_rel_, dc_unrel_;
  std::vector<std::string> ice_extra_;   // composed turn: URLs
  std::vector<const char *> ice_ptrs_;
  bool relay_only_ = false;              // set_force_relay (lobby test hook)
  bool lan_only_ = false;                // set_lan_only (net_lan pairing)
  // Preferred UDP port held, 0 = none. Read by the gathering callback.
  std::atomic<unsigned short> port_{0};
  std::atomic<bool> peer_turn_{false};   // this peer was given TURN servers
  bool no_port_ = false;                 // its bind failed: ephemeral from now

  std::atomic<bool> rel_open_, unrel_open_;
  mutable std::atomic<bool> desc_ready_;
  bool trickle_ = false;
  std::mutex cand_mutex_;
  std::deque<std::string> cand_out_;  // gathered local candidates, "mid\ncand"
  std::atomic<bool> failed_;
  bool closed_;
  bool gather_started_ = false;
  std::atomic<bool> relay_seen_{false};    // a local relay candidate exists
  std::atomic<bool> gather_done_{false};   // ICE gathering reported complete
  mutable std::atomic<bool> relay_fail_logged_{false};
  std::chrono::steady_clock::time_point gather_start_;

  mutable std::mutex desc_mutex_;
  mutable std::string local_desc_;

  std::mutex inbox_mutex_;
  std::deque<std::vector<unsigned char> > inbox_;
  std::deque<uint64_t> inbox_t_;  // arrival stamps (RX-delay test hook)
  // NEWTONIA_NET_TEST_CAND_HOLD_MS: remote candidates not applied yet
  // (applied from connected()).
  mutable std::mutex held_mutex_;
  mutable std::vector<std::pair<std::string, std::string> > held_cands_;
  std::chrono::steady_clock::time_point held_until_;
};

// net_rtc_handles.h: what is open, for net_shutdown().
std::mutex s_handles_mutex;
std::map<int, RtcHandleKind> s_handles;

// Deletes every handle still open: channels, then their connections, then
// sockets, the order RtcTransport::close() uses. A deleted handle's
// callbacks no longer reach the object that owned it (the library drops
// the user pointer first), and those objects are never used again: the
// process is on its way out.
int delete_open_handles() {
  static const RtcHandleKind ORDER[] = {RTC_HANDLE_CHANNEL, RTC_HANDLE_PEER,
                                        RTC_HANDLE_SOCKET};
  int deleted = 0;
  // More than one pass: a joiner's channels are adopted on a library thread
  // (on_data_channel), and one that was already being delivered when its
  // connection was deleted registers after the first pass took the list.
  for (int pass = 0; pass < 3; pass++) {
    std::map<int, RtcHandleKind> open;
    {
      std::lock_guard<std::mutex> lock(s_handles_mutex);
      open.swap(s_handles);
    }
    if (open.empty()) break;
    for (size_t k = 0; k < sizeof(ORDER) / sizeof(ORDER[0]); k++) {
      std::map<int, RtcHandleKind>::const_iterator it;
      for (it = open.begin(); it != open.end(); ++it) {
        if (it->second != ORDER[k]) continue;
        if (ORDER[k] == RTC_HANDLE_CHANNEL) rtcDeleteDataChannel(it->first);
        else if (ORDER[k] == RTC_HANDLE_PEER) rtcDeletePeerConnection(it->first);
        else rtcDeleteWebSocket(it->first);
        deleted++;
      }
    }
  }
  return deleted;
}

}  // namespace

void rtc_handle_opened(int id, RtcHandleKind kind) {
  if (id < 0) return;
  std::lock_guard<std::mutex> lock(s_handles_mutex);
  s_handles[id] = kind;
}

void rtc_handle_closed(int id) {
  std::lock_guard<std::mutex> lock(s_handles_mutex);
  s_handles.erase(id);
}

// True while a transport holds this port with its ICE socket bound (a
// failed bind releases it): the self-test's evidence that the pinning took
// effect, not just that the pair connected.
void rtc_set_test_port(int port) { s_test_port.store(port); }

bool rtc_port_held(unsigned short port) {
  std::lock_guard<std::mutex> lock(s_port_mutex);
  return s_ports_held.count(port) != 0;
}

// True while the port is set aside for having come up without a TURN
// relay (s_ports_no_relay): the self-test's cue that gathering has ended.
bool rtc_port_no_relay(unsigned short port) {
  return port_no_relay_age(port) >= 0;
}

NetTransport *create_rtc_transport() {
  return new RtcTransport();
}

// rtcCleanup joins the worker pool, the WebSocket poll service and the
// SCTP/DTLS globals; it gives up by itself after 10 s and is a no-op when
// the library never started. It must not run on one of the library's
// callback threads. It would also destroy whatever handles are still open,
// but it deadlocks doing that (net_rtc_handles.h), so they are deleted
// here first: a quit through the window's close button gets here with the
// room, join or game it interrupted still open.
void net_shutdown() {
  const Uint32 t0 = SDL_GetTicks();
  const int open = delete_open_handles();
  rtcCleanup();
  SDL_Log("net: shutdown, transport threads stopped (%u ms, %d open "
          "handle%s closed first)", (unsigned)(SDL_GetTicks() - t0), open,
          open == 1 ? "" : "s");
}

#endif /* NEWTONIA_NET_RTC */
