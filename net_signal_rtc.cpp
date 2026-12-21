// Native signaling backend: libdatachannel's built-in WebSocket client
// (TLS via the same MbedTLS as the data channels). Compiled only with
// NEWTONIA_NET_RTC — an empty translation unit everywhere else.
//
// Threading model matches net_transport_rtc.cpp: callbacks fire on the
// library's worker threads and only enqueue raw frames or flip flags;
// poll() parses on the main thread.

#ifdef NEWTONIA_NET_RTC

#include "net_signal.h"
#include "net_tls.h"
#include "net_rtc_handles.h"

#include <rtc/rtc.h>

#include <atomic>
#include <cstring>
#include <deque>
#include <mutex>

namespace {

// A relay-only build (NEWTONIA_NET_RELAY_ONLY, net_transport_rtc.cpp) flags
// its signalling socket so the worker strips direct addresses from what it
// relays to and from this player: the transport hides this player's IP,
// and the worker keeps the other player's IP from reaching this one.
#if defined(NEWTONIA_NET_RELAY_ONLY)
const char *const kRelayOnlyParam = "&ro=1";
#else
const char *const kRelayOnlyParam = "";
#endif

class RtcSignal : public NetSignal {
public:
  RtcSignal() : ws_(-1), closed_flag_(false) {}
  ~RtcSignal() { close(); }

  void connect_host(const std::string &url) override {
    open(url + "?role=host" + kRelayOnlyParam);
  }

  void connect_host_reclaim(const std::string &url, const std::string &code,
                            const std::string &token) override {
    open(url + "?role=host&code=" + code + "&token=" + token +
         kRelayOnlyParam);
  }

  void connect_join(const std::string &url, const std::string &code,
                    bool rejoin,
                    const std::string &rejoin_token = "") override {
    open(url + NetSig::join_query(code, rejoin, rejoin_token) +
         kRelayOnlyParam);
  }

  void send_offer(const std::string &sdp, const std::string &to) override {
    send_frame(NetSig::offer_frame(sdp, to));
  }

  void send_answer(const std::string &sdp) override {
    send_frame(NetSig::answer_frame(sdp));
  }

  void send_cand(const std::string &mid, const std::string &cand,
                 const std::string &to) override {
    send_frame(NetSig::cand_frame(mid, cand, to));
  }

  void send_close() override { send_frame("{\"t\":\"close\"}"); }

  void send_identity(uint8_t platform, const std::string &name,
                     const std::string &cred) override {
    send_frame(NetSig::identity_frame(platform, name, cred));
  }

  void send_seats(int free, const std::string &jids = "") override {
    send_frame(NetSig::seats_frame(free, jids));
  }
  void connect_lookup(const std::string &url,
                      const std::string &code) override {
    std::string upper;
    for (size_t i = 0; i < code.size(); i++) {
      char c = code[i];
      if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
      upper += c;
    }
    open(url + "?role=look&code=" + upper);
  }
  void send_lookup(const std::string &jids) override {
    send_frame(NetSig::lookup_frame(jids));
  }

  bool poll(Event &ev) override {
    // Reset up front so the SYNTHESIZED Closed event below can't carry a
    // prior parsed frame's identity fields (parse_frame resets again for
    // parsed frames — cheap, and either site alone covers its own path).
    ev = Event();
    {
      std::lock_guard<std::mutex> lock(mutex_);
      while (!inbox_.empty()) {
        std::string frame = inbox_.front();
        inbox_.pop_front();
        if (NetSig::parse_frame(frame, ev)) return true;
        // Unknown frame: skip and keep draining.
      }
    }
    if (closed_flag_.exchange(false)) {
      ev.kind = Event::Closed;
      // Carry libdatachannel's reason if it gave one. Without this every
      // transport failure is an indistinguishable "closed" — and the one
      // that matters most, a CA bundle that cannot verify the relay, is a
      // transport failure (TESTING.md's per-platform TLS pass, whose CI
      // gates read exactly this line).
      {
        std::lock_guard<std::mutex> lock(mutex_);
        ev.text = last_error_;
        last_error_.clear();
      }
      return true;
    }
    return false;
  }

  void close() override {
    if (ws_ >= 0) {
      rtcDeleteWebSocket(ws_);
      rtc_handle_closed(ws_);
      ws_ = -1;
    }
  }

private:
  void open(const std::string &full_url) {
    close();
    net_tls_log_state();
    // Verify the relay's certificate against our own roots (net_tls.h): the
    // game channel is authenticated by the DTLS/SDP fingerprints and needs
    // nothing from this socket, but the identity announcement rides it —
    // a Steam ticket / Play Games code / Game Center signature — and an
    // on-path attacker who captures one can attest as that player on the
    // leaderboard. libdatachannel reaches no OS trust store through MbedTLS
    // (nor through OpenSSL on Windows), which is why the bundle is carried
    // rather than borrowed.
    NetTlsWsPolicy tls;
    const bool can_verify = net_tls_ws_policy(tls);
    rtcWsConfiguration cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.disableTlsVerification = tls.disable_verification;
    cfg.caCertificatePemFile = tls.ca_file;
    // A fresh socket starts clean: these members outlive the previous
    // one (GLGame and NetLobby reconnect on the SAME NetSignal), so a
    // stale flag would fire a spurious Closed here and a stale reason
    // would describe the wrong socket — a diagnostic worse than none.
    {
      std::lock_guard<std::mutex> lock(mutex_);
      last_error_.clear();
      // The inbox too, and this one is not just cosmetic: a frame the dead
      // socket queued would be parsed against the NEW room — a stale `err`
      // condemning a code that is fine, or a stale `room` overwriting the
      // code and token the reconnect just obtained. net_signal_web.cpp
      // already resets on reopen; this is the RTC backend catching up.
      inbox_.clear();
    }
    closed_flag_ = false;
    if (!can_verify) {
      // This build cannot verify (Windows, no bundle): refuse, surfacing
      // the same Closed-with-reason a failed handshake produces on the
      // MbedTLS platforms, rather than an unverified socket. The lobby's
      // existing handling takes it from there (manual code entry / LAN).
      {
        std::lock_guard<std::mutex> lock(mutex_);
        last_error_ = "no CA bundle on disk; refusing an unverified connection";
      }
      closed_flag_ = true;
      return;
    }
    ws_ = rtcCreateWebSocketEx(full_url.c_str(), &cfg);
    if (ws_ < 0) {
      closed_flag_ = true;
      return;
    }
    rtc_handle_opened(ws_, RTC_HANDLE_SOCKET);
    rtcSetUserPointer(ws_, this);
    rtcSetMessageCallback(ws_, &RtcSignal::on_message);
    rtcSetClosedCallback(ws_, &RtcSignal::on_closed);
    rtcSetErrorCallback(ws_, &RtcSignal::on_error);
  }

  void send_frame(const std::string &json) {
    if (ws_ >= 0) rtcSendMessage(ws_, json.c_str(), -1);  // -1 = text frame
  }

  static void RTC_API on_message(int, const char *message, int size, void *p) {
    RtcSignal *self = (RtcSignal *)p;
    // Text frames arrive with a negative size (null-terminated).
    std::string frame = size >= 0 ? std::string(message, (size_t)size)
                                  : std::string(message);
    std::lock_guard<std::mutex> lock(self->mutex_);
    self->inbox_.push_back(frame);
  }

  static void RTC_API on_closed(int, void *p) {
    ((RtcSignal *)p)->closed_flag_ = true;
  }

  static void RTC_API on_error(int, const char *message, void *p) {
    RtcSignal *self = (RtcSignal *)p;
    if (message && *message) {
      std::lock_guard<std::mutex> lock(self->mutex_);
      self->last_error_ = message;
    }
    self->closed_flag_ = true;
  }

  int ws_;
  std::atomic<bool> closed_flag_;
  std::mutex mutex_;
  std::deque<std::string> inbox_;
  std::string last_error_;  // guarded by mutex_; drained by poll()
};

}  // namespace

NetSignal *net_signal_create_rtc() { return new RtcSignal(); }

#endif /* NEWTONIA_NET_RTC */
