#ifndef NET_POLICY_H
#define NET_POLICY_H

// Netplay permission policy — platform-neutral seam following the
// presence/invites/identity pattern: the default backend allows everything,
// so no platform's behavior changes by shipping this. A platform whose
// policy can forbid online play or cross-network communication replaces the
// backend behind its own build flag (the Xbox fork's private backend
// implements XUserCheckPrivilege — multiplayer sessions privilege 254,
// cross-network communication privilege 185, both from the public GDK
// docs — behind this seam; upstream ships the seam only).

#include "net_identity.h"

// BACKEND CONTRACT — these are HOT-PATH calls. net_online_play_allowed()
// runs several times per frame from the menu's draw/nav paths
// (Menu::show_online_row and friends), and net_comms_allowed_with() runs
// inside the handshake pump. A backend must answer from a cached snapshot
// of the platform's state (refresh it out-of-band: on sign-in, on the
// platform's privilege-change event, or on a timer) — never a blocking
// system/service query per call. The same rule the presence seam applies
// in the other direction (presence.cpp dedupes so backends only hear real
// changes).

// May this player go online at all? Gates the lobby's HOST/JOIN commit
// paths (including the rejoin/invite-accept constructor), the menu's
// online-resume offer and the leaderboard upload. The menu's ONLINE row
// stays visible on a capable build either way: a refusal has to be
// explained where the player asked for the feature, not hidden.
bool net_online_play_allowed();

// The platform's chance to explain a refusal and let the player fix it.
// Called once each time a lobby commit is refused by
// net_online_play_allowed(), beside the lobby's own "ONLINE PLAY NOT
// ALLOWED" screen. A backend whose platform has a system dialog for this
// (an account that lacks a membership or needs a parent's approval) opens
// it here, asynchronously, and refreshes its cached answer when the dialog
// closes; the player then backs out and tries again. Must not block. The
// default backend does nothing.
void net_online_play_explain();

// Why net_online_play_allowed() is false, so the lobby's refusal screen can
// say what the player should do instead of one catch-all line. Only read
// while online play is refused; cached like the rest (it is read every
// lobby tick while the refusal screen is up, and may change while it is:
// the explain dialog above may sign a player in, and the lobby then goes
// back to the HOST/JOIN chooser by itself). The default backend never
// refuses, so it never answers anything but ACCOUNT.
//   ACCOUNT       the signed-in account may not play online.
//   SIGN_IN       nobody is signed in; signing in fixes it.
//   OTHER_PLAYER  a different player signed in after this one signed out;
//                 the game has to restart to play as them.
enum NetOnlineRefusal {
  NET_ONLINE_REFUSED_ACCOUNT,
  NET_ONLINE_REFUSED_SIGN_IN,
  NET_ONLINE_REFUSED_OTHER_PLAYER
};
NetOnlineRefusal net_online_play_refusal();

// May this player play with THIS peer? Enforced at the single chokepoint
// where the peer's identity becomes known — inside NetSession's handshake
// (net_session.cpp): the host checks between parsing the HELLO identity
// and sending WELCOME (refusal = MSG_REJECT RejectNotAllowed, so the peer
// is told honestly); the client checks the WELCOME identity and goes
// Rejected locally. Session adopters (lobby, mid-game rejoin) just see
// Phase Rejected — no per-adopter checks to forget.
bool net_comms_allowed_with(const NetIdentity &peer);

// May this player play with this peer, now that the WORKER has said who
// the peer is? net_comms_allowed_with() above only sees the peer's own
// claim; a platform that checks its player's block list and privacy
// settings against a specific account needs the worker's attestation,
// which arrives on the signalling channel, asynchronously, often after
// the p2p handshake (attested.platform_account carries the account id
// where the worker sends one — net_identity.h).
//   ALLOW   play.
//   WAIT    the answer isn't known yet (the attestation hasn't landed, or
//           the platform's own check is still running): ask again shortly.
//           Waiting too long refuses the peer as not allowed.
//   REFUSE  refused by the platform's policy for this peer.
// Asked by the host at both of its doors, inside the handshake (the lobby's
// waiting room and the mid-game rejoin door: NetLobby::admit_verdict, re-
// asked each tick while the WELCOME is held; refusal = MSG_REJECT
// RejectNotAllowed), and by a joining client before it enters the host's
// game (NetLobby's Connected screen) — about the host, and in a 3-4 player
// room about every other joiner the host seated with it (MSG_ROOM_MEMBERS;
// for those `claimed` is the joiner's own claim as the worker relayed it).
// Same hot-path rule: answer from a cache, start any service check out of
// band. The default allows.
enum NetPeerVerdict { NET_PEER_ALLOW, NET_PEER_WAIT, NET_PEER_REFUSE };
NetPeerVerdict net_peer_verdict(const NetIdentity &claimed,
                                const NetIdentity &attested);

// This player now plays with this peer: the host's admission check let them
// in (the WELCOME is going out, at the waiting room or the mid-game rejoin
// door), or a joining client is entering the host's game (said for the host
// and for each other joiner the host seated with it). Said once per
// admission, never for a peer net_peer_verdict allowed but the room then
// refused (the ban list, the anonymous-players setting). For a platform that
// records who was played with (the Xbox fork reports the player's recent
// players); `attested` is the worker's attestation as above. Main thread,
// must not block. The default does nothing but log.
void net_peer_admitted(const NetIdentity &attested);

// Can the platform show this player's profile, and does it expect the game
// to offer that wherever the player is listed? `who` is a peer's identity
// with the worker's attestation folded in (net_apply_attested), so it
// carries the account id where the worker sent one (net_identity.h
// platform_account). A console platform requires a way to its own profile
// card for every player of that platform met in the game, even one the
// game shows by a role label instead of a name; the Xbox fork's backend
// answers true for a verified Xbox player whose user id arrived. True adds
// a PROFILE action beside that player's row on the lists the cursor can
// reach: the host's waiting room and the joiner's, the players list behind
// the pause menu and the game over screen, and the leaderboard.
// Same hot-path rule as the calls above: answered from `who` and cached
// state, never a service call (the lists ask per row, per frame). The
// default backend answers false, so no screen changes on any other build.
bool net_peer_profile_available(const NetIdentity &who);

// Show that player's profile: the platform's own card, drawn by the system
// over the game. Called from the main thread when the player picks the
// PROFILE action; must not block, and may do nothing (nobody signed in,
// the card already open). Only for an identity the call above allowed. The
// default backend only logs.
void net_peer_show_profile(const NetIdentity &who);

// True on a platform whose profile of a LEADERBOARD row is reached through
// that row's platform account. The leaderboard screen then proves who is
// asking (this platform's verification credential, once per board socket),
// and the worker adds the account to the rows of the asker's own platform,
// for a verified asker only (board/src/worker.js, the `top` handler). A row
// that arrives with one is offered to net_peer_profile_available like any
// peer. Default false: the list is asked for as it always was, with no
// credential, and no row carries an account.
bool net_profile_accounts_wanted();

// The platform's own name for another of its players, where the platform
// can look one up from the account the worker verified (who.platform_account,
// net_identity.h) and requires the game to show it. A console platform
// wants its players named by their platform name on its own devices, and
// its service will say what that name is for a verified account, which the
// workers cannot (they prove the account, not a name). Every place that
// draws a peer's name asks through net_identity_name_or / net_identity_badge
// (net_identity.h) when no name of the peer's own renders, so the answer
// shows on the waiting room rows, the HUD rows, the banners, the players
// list and the leaderboard without those screens knowing about it.
// The answer must be a name the game's font draws in full, exactly as the
// platform spells it: net_sanitize_name still runs over it (the boundary
// every drawn name crosses), so a backend must return "" rather than a name
// that would lose a character there. "" also means not known yet: the
// caller draws its role label and asks again on the next frame.
// Same hot-path rule as the calls above: asked per row, per frame, answered
// from a cache; the backend starts its lookup out of band. Never sent to a
// peer or a worker, never stored. The default backend answers "".
std::string net_peer_platform_name(const NetIdentity &who);

// The same for the player on this device, for their own rows (the HUD's
// local badge): the name the platform shows them as. Not sent anywhere:
// net_local_identity() (the wire's name) is unchanged by it. "" = none.
std::string net_local_platform_name();

// May this device draw `name`, the name a player of `platform` goes by on
// that platform: a peer's attested name, a leaderboard row's, a recorded
// run's? A platform's rules can count another network's player names as
// text it has to check before its own players see it, and a console
// backend then answers from its platform's text filter (the Xbox fork asks
// its string verification service). False draws that row's role label
// ("PLAYER 2", "PLAYER" on the leaderboard), exactly as a nameless player
// has always drawn, and false is also the answer while a check is still
// out: the caller asks again on the next frame.
// `name` is the string that would be drawn, already through
// net_sanitize_name. Display only: the identity, the wire, bans and the
// anonymous-players rule never see the answer, and the platform's own name
// for one of its players (net_peer_platform_name above) is not asked about.
// Same hot-path rule as the calls above: per row, per frame, answered from
// a cache, the check itself started out of band. The default backend
// answers true.
bool net_peer_name_shown(uint8_t platform, const std::string &name);

// The badge this device draws beside a player for their platform: the
// label (net_identity.h net_platform_label), or "" for none. A platform
// may not want other platforms named on its own devices while still
// requiring its own players to be marked; its backend then answers its own
// label for its own tag and "" for the rest, and those rows draw the name
// alone. Logs keep net_platform_label. A string literal, never freed. The
// default backend answers net_platform_label(platform).
const char *net_platform_badge(uint8_t platform);

#endif /* NET_POLICY_H */
