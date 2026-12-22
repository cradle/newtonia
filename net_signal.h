#ifndef NET_SIGNAL_H
#define NET_SIGNAL_H

// Netplay signaling seam — see NETPLAY.md (Milestone 2).
//
// Thin WebSocket client for the room-code flow against the signal worker
// (signal/): the host connects and is assigned a 4-letter room code; the
// joiner connects with that code; the worker relays the non-trickle
// offer/answer between them. Replaces the Milestone 1 clipboard ferry as
// the primary path (the clipboard flow stays as a fallback).
//
//   host:   connect_host(url) -> Room{code} -> send_offer(sdp)
//           -> Answer{sdp} (PeerJoin/PeerLeave arrive as they happen)
//   joiner: connect_join(url, code) -> Joined -> Offer{sdp}
//           -> send_answer(sdp)
//
// Backends mirror the transport seam: native = libdatachannel's built-in
// WebSocket (net_signal_rtc.cpp, NEWTONIA_NET_RTC), web = browser
// WebSocket (net_signal_web.cpp, __EMSCRIPTEN__); create() returns
// nullptr everywhere else. Callbacks enqueue raw frames; poll() parses on
// the main thread.

#include <stdint.h>

#include <string>

class NetSignal {
public:
  struct Event {
    enum Kind {
      Room,       // text = room code, text2 = reclaim token (host)
      Joined,     // join accepted; text2 = rejoin token (joiner)
      Offer,      // text = offer SDP (joiner)
      Answer,     // text = answer SDP (host)
      PeerJoin,   // a joiner entered the room (host)
      PeerWaiting,  // a joiner already in the room when ours was reclaimed
      HostBack,   // the host reclaimed the room after a drop (joiner)
      PeerLeave,  // the joiner left the room (host)
      Ice,        // text = "urls\nusername\ncredential" (one per server)
      Cand,       // trickle ICE: text = candidate line, text2 = mid
      Identity,   // worker peer attestation (NETPLAY.md V0): text = attested
                  // display name, text2 = role ("host"/"joiner"), platform +
                  // verified in the fields below
      Error,      // text = reason ("no-such-room", "room-full", "expired")
      Closed,     // socket closed / connect failed
      LookReady,  // a lookup socket is up (connect_lookup): send the
                  // identity, then send_lookup()
      Looked,     // the lookup's answer: text = the joiner ids now settled
                  // (each described by an Identity event just before, when
                  // the worker had something to say), text2 = the ones
                  // still pending (ask again), verified = whether this
                  // player may be told anything (a verified Xbox player)
    };
    Kind kind;
    std::string text;
    std::string text2;   // secondary field (Room: the reclaim token)
    uint8_t platform = 0;  // Identity: NetPlatform tag the worker attested
    bool verified = false; // Identity: true = worker-attested, false = claim
    // Identity: the worker's room-scoped ban token for the attested account
    // (net_identity.h NetIdentity::ban_token); "" = none / an old worker.
    std::string key;
    // Identity: the peer's platform account id, sent only between players
    // verified on a platform that checks block lists by it (Xbox user ids
    // between Xboxes); "" otherwise (net_identity.h platform_account).
    std::string account;
    // PB-D5 (multi-join worker): the joiner id this event concerns, from
    // the frame's "from" stamp — Answer/Cand/PeerJoin/PeerLeave/Identity
    // on the host side. Empty for host-role events and legacy frames.
    std::string peer;
    bool rejoin = false;   // PeerJoin: the knock flagged itself a rejoin
  };

  virtual ~NetSignal() {}

  virtual void connect_host(const std::string &url) = 0;
  // M3-1 host reclaim: reattach to an existing room after a signal drop,
  // proving ownership with the token from the original Room frame. The
  // worker replies with the same Room frame; the host then re-offers.
  virtual void connect_host_reclaim(const std::string &url,
                                    const std::string &code,
                                    const std::string &token) = 0;
  // `rejoin`: this is the client's auto-reconnect to a room it was seated
  // in (NetLobby's rejoin ctor + retry loop). The worker exempts such a
  // join from the host's reported seat count, since the host frees a lost
  // seat only once its own watchdog notices — a fresh join (JOIN screen,
  // clipboard, invite/deep link) passes false and is refused "room-full"
  // when the host says every seat is taken.
  virtual void connect_join(const std::string &url,
                            const std::string &code, bool rejoin,
                            const std::string &rejoin_token = "") = 0;

  // Host side, `to` (PB-D5) addresses a specific joiner id (an Event.peer
  // value); "" keeps the legacy unaddressed single-pair semantics — the
  // worker routes it to the oldest connected joiner. Joiners always pass "".
  virtual void send_offer(const std::string &sdp,
                          const std::string &to = "") = 0;
  virtual void send_answer(const std::string &sdp) = 0;
  // Trickle ICE (M3-2b): one gathered candidate, relayed to the peer.
  // `to` as send_offer.
  virtual void send_cand(const std::string &mid, const std::string &cand,
                         const std::string &to = "") = 0;
  // Announce this side's identity to the worker (NETPLAY.md V0/V1): the
  // claimed platform tag + display name, plus an optional verification
  // credential (Steam Web-API ticket hex, "" when none) for the worker to
  // attest. The worker verifies and broadcasts the result to the peer as an
  // Identity event. Sent once the socket is up (Room/Joined received).
  virtual void send_identity(uint8_t platform, const std::string &name,
                             const std::string &cred) = 0;
  // Host only, deliberate teardown (quit to menu, game over): tells the
  // relay to kill the room NOW instead of holding the reclaim grace open
  // for a host that isn't coming back.
  virtual void send_close() = 0;
  // Host only: how many seats this host would still OFFER a new joiner
  // (waiting-room free seats; in game, parked seats awaiting a rejoin or a
  // replacement). Seated joiners close their relay socket once WebRTC is
  // up, so without this a running game with every seat taken read as an
  // empty room at the relay and admitted a fifth player into a wait that
  // nothing could end (field, 2026-09-15). Sent whenever the count changes
  // and again on every Room frame (a reclaim forgets it).
  virtual void send_seats(int free, const std::string &jids = "") = 0;
  // A short-lived LOOKUP socket (3-4 player rooms; NetRoomLookup): asks
  // the room's worker who some of its joiners are, by the ids the host
  // named. It pairs with nobody and the room never sees it. Answers
  // LookReady, then (after send_identity + send_lookup) Identity events
  // and one Looked.
  virtual void connect_lookup(const std::string &url,
                              const std::string &code) = 0;
  // `jids`: comma-separated joiner ids (Event.peer values).
  virtual void send_lookup(const std::string &jids) = 0;

  // Pops one event (main thread only); false when nothing is pending.
  virtual bool poll(Event &ev) = 0;

  virtual void close() = 0;

  // Platform backend, or nullptr where netplay is unavailable. Caller
  // owns the result.
  static NetSignal *create();
};

// Signal server URL: NEWTONIA_SIGNAL_URL env var when set, otherwise the
// baked-in production worker (placeholder until M2-3 deploys it).
std::string net_signal_url();

// The universal co-op join link for a room code:
// https://newtonia.metonymous.com/join?code=<CODE>. One link works on every
// platform — the recipient's device resolves it at tap time (installed
// iOS/Android apps auto-open via Universal/App Links; Steam desktop gets a
// steam:// button; everything else falls through to the browser game, which
// reads ?code=). Shared by the lobby's SHARE band (invites.h). Room codes use
// a URL-safe alphabet, so no percent-encoding is needed.
std::string net_join_url(const std::string &room_code);

// The room code alphabet (shared with signal/src/worker.js): 5 chars,
// no 0/O/1/I/5/S (confusable in the game font) or F (fullscreen key).
// Used by the lobby's code-entry screen and its controller picker.
extern const char *NET_ROOM_CODE_ALPHABET;
bool net_room_code_char_ok(char c);
const int NET_ROOM_CODE_LEN = 5;

// ---- tiny JSON helpers (shared by both backends) ------------------------
// Only what the signal protocol needs: escape a string value for
// embedding, and pull one string field out of a flat JSON object frame.
namespace NetSig {
std::string json_escape(const std::string &s);
// Offer/answer frames stamped with the sender's PROTO_VERSION ("pv", a
// string) so the peer fails fast on a mismatch BEFORE ICE starts —
// covers old builds whose connection recipe differs (the transports
// never connect, so the session-level HELLO check can't run). Old
// builds don't send the field; its absence identifies them.
std::string offer_frame(const std::string &sdp, const std::string &to = "");
std::string answer_frame(const std::string &sdp);
// Trickle candidate frame; `to` addresses a joiner (host side, PB-D5).
std::string cand_frame(const std::string &mid, const std::string &cand,
                       const std::string &to = "");
// The client->worker identity announcement (NETPLAY.md V0/V1): platform tag,
// display name, and an optional verification credential (Steam Web-API ticket
// hex; omitted when empty). The worker stamps the role and verifies.
std::string identity_frame(uint8_t platform, const std::string &name,
                           const std::string &cred);
// Query string for a joiner WebSocket URL (`?role=join&code=...`).
std::string join_query(const std::string &code, bool rejoin,
                       const std::string &rejoin_token = "");
// The host->worker seat report (NetSignal::send_seats).
std::string seats_frame(int free, const std::string &jids = "");
// The lookup socket's request (NetSignal::send_lookup).
std::string lookup_frame(const std::string &jids);
// Extracts "key":"value" from a one-level object; false if absent.
bool json_field(const std::string &json, const char *key, std::string &out);
// Extracts a bare numeric ("key":123) or boolean ("key":true) value from a
// one-level object — the worker's identity broadcast sends platform/verified
// as JSON scalars, not strings. False if absent or unparseable.
bool json_uint_field(const std::string &json, const char *key, unsigned &out);
bool json_bool_field(const std::string &json, const char *key, bool &out);
// Parses one raw frame from the worker into an Event; false = unknown.
bool parse_frame(const std::string &frame, NetSignal::Event &ev);
}  // namespace NetSig

// In-process self-test against a live relay (wrangler dev or production):
// host+join sockets, code round-trip, offer/answer relay. Blocks up to
// ~20 s. Wired to NEWTONIA_SIGNAL_SELFTEST=1 (uses net_signal_url()).
bool net_signal_selftest();
// The same test for an entry point that exits when it is done: both sockets
// are left open and the transport library is shut down under them
// (net_selftest_shutdown in net_transport.h), as when the window is closed
// in a room.
bool net_signal_selftest_quit();

#endif /* NET_SIGNAL_H */
