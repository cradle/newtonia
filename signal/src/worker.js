// Newtonia netplay signaling — room codes + WebRTC offer/answer relay.
// See NETPLAY.md (Milestone 2). One Durable Object instance per room code;
// the worker only mints codes and routes WebSocket upgrades to the room.
//
// Wire protocol (JSON text frames, all fields lowercase):
//   host  -> /ws?role=host            {t:"room", code}        assigned code
//   join  -> /ws?role=join&code=ABCDE {t:"joined", token}     or {t:"err",reason}
//            (&rt=1 on initial join, &rejoin=1&rt=<token> on seat-bound rejoin)
//   host  -> {t:"offer", sdp[, to]}   addressed (`to` = joiner id) offers go
//                                     to that joiner and are stored per-jid;
//                                     an UNADDRESSED offer keeps the legacy
//                                     single-pair semantics — it goes to the
//                                     oldest connected joiner, or is stored
//                                     and replayed once to the next arrival
//   join  -> {t:"answer", sdp}        relayed to the host, stamped {from: jid}
//   both  -> {t:"cand", mid, cand[, to]}  trickle ICE, same addressing rules;
//                                     joiner->host cands are stamped {from}
//   host  <- {t:"peer", ev:"join"|"leave", from}   (join: rejoin:true when the
//                                                  knock was flagged a rejoin)
//   host  <- {t:"peer", ev:"waiting", from}  on a token reclaim, one per
//                                     joiner still on the room (reclaim_host)
//   join  <- {t:"peer", ev:"host-lost"|"host-back"}   (broadcast to all)
//   host  -> {t:"seats", free[, jids]} how many seats the host would still
//                                     OFFER, plus confirmed seated jids for
//                                     rejoin-token auth (see room_full below);
//                                     additive, legacy hosts omit jids / frame
//   look  -> /ws?role=look&code=ABCDE {t:"lookready"}           or {t:"err",reason}
//   look  -> {t:"identity", ...}      as a joiner's, so the worker knows who
//                                     is asking (see accept_look)
//   look  -> {t:"lookup", jids:"3,5"} who are these joiners?
//   look  <- {t:"identity", role:"joiner", from, ...} per settled joiner,
//            {t:"looked", jids, pending, ok}  then the socket's job is done
//   any   <- {t:"err", reason:"no-such-room"|"room-full"|"expired"}
//
// Relay-only privacy: a socket opened with `&ro=1` (a build that must hide
// player addresses, NEWTONIA_NET_RELAY_ONLY) makes every pairing it is part
// of private. For a private pairing the worker strips direct addresses from
// what it relays BOTH ways: only `typ relay` candidates pass, and an SDP
// loses its other a=candidate lines and its default c=/m= address. Neither
// player then learns the other's IP from signalling (see relay_private).
//
// Rooms hold one host and up to MAX_JOINERS joiners (FOURPLAYER.md PB-D5).
// Each joiner socket is tagged ["joiner", "j:<n>"] with a monotonically
// increasing per-room id — tags are the only per-socket state that survives
// DO hibernation, so the jid lives there and is never reused, which is what
// keeps the late-verify race (attest_identity) simple. A joiner's slot
// reopens when its socket disconnects; the room dies when the host
// disconnects past its grace or after ROOM_TTL_MS.

import { verifySteamTicket } from "./steam_verify.js";
import { verifyPlayGamesCode } from "./play_games_verify.js";
import { verifyGameCenterCred } from "./game_center_verify.js";
import { verifyXboxToken } from "./xbox_verify.js";

const CODE_ALPHABET = "ABCDEGHJKLMNPQRTUVWXYZ2346789"; // no 0/O/1/I/5/S (confusable in the game font) or F (game fullscreen key)
const CODE_LEN = 5;
// Counted from room CREATION even while the host socket is live, so it
// must outlive any real co-op session: at the old 2 h a long game
// silently lost its rejoin room mid-session — the host kept showing
// ROOM <code> (expiry is lazy, the host is never told) while every
// join got no-such-room (Glenn, 2026-07-20). Abandoned rooms are
// reaped by host-disconnect + HOST_GRACE_MS regardless, so this TTL
// only backstops leaked-but-connected sockets.
const ROOM_TTL_MS = 24 * 60 * 60 * 1000;

// Per-IP rate limits (fixed window). Host-creates farm rooms + TURN
// credentials; join-attempts can brute-force the 4-letter code space.
const RATE_WINDOW_MS = 10 * 60 * 1000;

// M3-1: when the HOST's socket drops (mobile app backgrounded, wifi blip)
// the room survives for a grace period instead of dying; the host reclaims
// its slot with the token minted at room creation.
const HOST_GRACE_MS = 2 * 60 * 1000;
// Env-overridable (RATE_HOST_LIMIT / RATE_JOIN_LIMIT) so the wrangler-dev
// protocol tests — ten-plus rooms and dozens of joins in one window from
// one IP — can raise them without touching production defaults.
const HOST_LIMIT = 10;
const JOIN_LIMIT = 30;

// PB-D5: joiners per room (host + 3 = the 4-player ceiling). The GAME's own
// seat cap (NET_PLAYER_CAP) stays authoritative below this — a 2-player
// build's host simply never offers to a third joiner, which then waits and
// backs out on its own lobby timeout.
const MAX_JOINERS = 3;
// Lookup sockets (Room.accept_look): open at once per room, joiner ids per
// request, and how long after a joiner's platform verify started it still
// counts as in flight (well past every verifier's own timeout).
const MAX_LOOKS = 8;
const MAX_LOOKUP_JIDS = 8;
const LOOK_VERIFY_WINDOW_MS = 15000;

// SDP frames are relayed verbatim into DO memory; cap them so a peer can't
// pin unbounded memory or flood the relay. Oversized frames are dropped.
const MAX_SDP_LEN = 16384;
// Trickle ICE candidate lines (M3-2b): one line each, and a session
// produces a handful — the caps bound a flooding peer.
const MAX_CAND_LEN = 512;
const MAX_CANDS = 32;
// Whole-frame bound, checked on the raw text BEFORE JSON.parse. The
// per-field caps above bound what gets STORED or RELAYED, but the parse
// itself ran on whatever arrived (the platform accepts 32 MiB WebSocket
// messages), and an offer/answer used to be forwarded as the parsed OBJECT
// — so an extra field of any size rode through to the peer untouched
// (Workers review 2026-09-08, F4). The largest legitimate frame is an offer
// at MAX_SDP_LEN plus a few short fields; identity creds cap at 8 KB.
const MAX_FRAME_LEN = 24 * 1024;
// `mid` is persisted inside buffered host candidates (host_cands), and the
// room record is one storage value with a 2 MB cap — an unbounded mid was a
// way to push the record past it and brick every later save() of the room.
// Real mids are "0"/"1" or a short media-section id.
const MAX_MID_LEN = 64;
// Per-socket frame budget (fixed window). Connection limits bound NEW
// sockets; nothing bounded the frame COUNT or byte volume on an established
// one. A 4P host at game start legitimately sends ~3 offers + a few dozen
// candidates + identity within seconds, so the ceilings sit well above
// that. In-memory per socket (a hibernation eviction resets it — a
// flooder keeps the object awake, so it never gets that reset).
const FRAME_WINDOW_MS = 10 * 1000;
const FRAME_LIMIT = 300;
const FRAME_BYTES_LIMIT = 1024 * 1024;

// Peer identity attestation (NETPLAY.md V0/V1). Each side announces its
// claimed platform + display name (and, on Steam, a Web-API auth ticket) with
// an {t:"identity"} frame; the worker verifies the credential against the
// platform backend and broadcasts an {t:"identity", role, platform, name,
// verified} frame to the peer. The display-name cap mirrors the game's
// NET_IDENTITY_NAME_MAX so a truncation can't disagree across the wire.
const MAX_IDENTITY_NAME = 24;
// Credential (Steam ticket hex) cap — see steam_verify.MAX_TICKET_HEX; bound
// here too so an oversized frame is dropped before any verification work.
const MAX_IDENTITY_CRED = 8192;
// Min interval between Valve verifications for a given role (denial-of-wallet
// guard — see attest_identity). Well under any legitimate re-verify cadence
// (join, rejoin, host reclaim — attestation is one-shot per session, the
// periodic heartbeat being declined in NETPLAY.md V1.5), so it only trims
// floods.
const VERIFY_MIN_INTERVAL_MS = 3000;

// Ban token (FOURPLAYER.md O3): an opaque, room-scoped digest of the
// VERIFIED account id, attached to the identity broadcast so the host can
// key a kick-ban on the account instead of the display name — a rename
// stops evading the ban, and an iOS pilot (account attested, alias never)
// becomes bannable at all. The salt is the room's ban_salt: random,
// persisted for the room's whole life including host reclaim, and sent to
// NOBODY — deliberately not host_token, which the host holds as its
// reclaim credential: with salt + token in hand a modified host build
// could offline-enumerate a SteamID (a dense ~2^33 space) out of a
// joiner's token, exactly the account-id leak XR-014 forbids. With a
// worker-only salt no peer can precompute, invert, or link tokens across
// rooms. Bans die with the room (hosting anew clears the list), which is
// exactly the token's scope; a room persisted from before ban_salt existed
// mints no tokens (mint_ban_key's empty-salt guard) and degrades to the
// name bans.
// An identity the worker verified as an Xbox player, with its user id.
function is_xbox_verified(id) {
  return !!id && id.verified === true && id.platform === 6 && !!id.xuid;
}

async function mint_ban_key(salt, platform, acct) {
  if (!salt || !acct) return "";
  const data = new TextEncoder().encode(`${salt}:${platform}:${acct}`);
  const digest = await crypto.subtle.digest("SHA-256", data);
  return [...new Uint8Array(digest)].slice(0, 16)
      .map((b) => b.toString(16).padStart(2, "0")).join("");
}

// Browser origins allowed to open a signaling socket. Browsers always send an
// Origin header on the WebSocket handshake and cannot forge it, so this stops
// an unrelated web page a player visits from opening role=host in their
// browser and reading the minted TURN credentials off the {t:"ice"} frames
// (denial-of-wallet at scale). Non-browser callers (the native game client)
// send no Origin and were never bound by it — they use their own IP under the
// per-IP mint caps — so a missing Origin is allowed. Entries beginning with a
// dot match that host or any subdomain; others match the full origin exactly.
// Override with the ALLOWED_ORIGINS secret (comma-separated) without a
// redeploy. Origin never carries a path, so path-scoped deploys (…/play/) are
// covered by their bare origin.
const DEFAULT_ALLOWED_ORIGINS = [
  "https://newtonia.metonymous.com", // GitHub Pages web build (served at /play/)
  "https://metonymous.itch.io",      // itch.io project page
  ".itch.zone",                      // itch.io HTML5 game iframe (rotating CDN host)
  ".hwcdn.net",                      // itch.io CDN origin
  ".localhost",                      // wrangler dev + local browser test
  ".127.0.0.1",
];

// Rate-limit key from the client IP. IPv6 users get a whole /64 (or more)
// to rotate through for free, which would bypass a per-address limit — so
// collapse v6 to its /64 prefix; v4 addresses key whole. Exported for the
// unit test.
export function rate_key(ip) {
  if (ip.includes(":")) {
    // Expand :: then keep the first 4 hextets (the routable /64).
    const parts = ip.split("::");
    let head = parts[0] ? parts[0].split(":") : [];
    let tail = parts.length > 1 && parts[1] ? parts[1].split(":") : [];
    const fill = 8 - head.length - tail.length;
    const full = head.concat(Array(Math.max(0, fill)).fill("0"), tail);
    return "v6:" + full.slice(0, 4).join(":");
  }
  return "v4:" + ip;
}

// Is the request's Origin permitted to open a signaling socket? See
// DEFAULT_ALLOWED_ORIGINS. Exported for the unit test.
export function origin_allowed(env, origin) {
  if (!origin) return true; // native client / non-browser caller
  const list = (env.ALLOWED_ORIGINS
      ? env.ALLOWED_ORIGINS.split(",")
      : DEFAULT_ALLOWED_ORIGINS).map((s) => s.trim()).filter(Boolean);
  let hostname;
  try { hostname = new URL(origin).hostname; } catch (e) { return false; }
  return list.some((e) => e.startsWith(".")
      ? (hostname === e.slice(1) || hostname.endsWith(e))
      : origin === e);
}

function random_code() {
  // Rejection sampling for a uniform code: a plain `byte % 28` biases the
  // first 256 % 28 = 4 letters (A-D), since 28 doesn't divide 256. Discard
  // bytes at or above the largest multiple of the alphabet length so every
  // letter is equally likely.
  const n = CODE_ALPHABET.length;
  const limit = Math.floor(256 / n) * n; // 252 for n = 28
  let code = "";
  while (code.length < CODE_LEN) {
    for (const b of crypto.getRandomValues(new Uint8Array(CODE_LEN))) {
      if (b >= limit) continue; // in the biased tail — draw again
      code += CODE_ALPHABET[b % n];
      if (code.length === CODE_LEN) break;
    }
  }
  return code;
}

function turn_ttl(env) {
  return Math.min(Math.max(Number(env.TURN_TTL) || 4 * 60 * 60, 30),
                  48 * 60 * 60);
}

// ---- TURN monthly egress budget ------------------------------------------
// The issuance budget the mint comment always promised: stop minting TURN
// credentials once the account's REAL month-to-date TURN egress (read from
// the GraphQL Analytics API) crosses the budget, so the free account can
// never be billed no matter what any population does. Sessions degrade to
// STUN-only past the cap — direct pairs (the vast majority) are unaffected;
// only the CGNAT relay fallback pauses until the month rolls over.
//
// Default 900 GB = 90% of the Realtime free tier's 1,000 GB/month; override
// with `wrangler secret put TURN_BUDGET_GB`. Needs two extra secrets:
// CF_ACCOUNT_ID (the account tag) and CF_ANALYTICS_TOKEN (an API token with
// Account Analytics: Read). Without them the budget can't be measured and
// minting stays open — the budget is a COST CAP, not an auth gate, and the
// per-IP mint limits still apply.
//
// The reading is cached ~15 min per isolate; a failed refresh keeps the
// last reading (a tripped budget stays tripped, an open one stays open) and
// retries in a minute. Analytics lag + the refresh window bound the
// overshoot past the trip point; the 100 GB of headroom under the free
// tier absorbs it.
const TURN_BUDGET_GB_DEFAULT = 900;
const TURN_BUDGET_RECHECK_MS = 15 * 60 * 1000;
const TURN_BUDGET_RETRY_MS = 60 * 1000;

// Neither Cloudflare call on the way to TURN credentials (the budget
// reading here, the mint in turn_ice_servers) may hold a room up. Both are
// awaited before every host's room and every join that gets TURN, and a
// fetch has no time limit of its own: when a service neither answered nor
// failed, the worker waited until the game gave up (12 s) and the player
// got no room at all, only the manual codes, or COULD NOT REACH THE ROOM
// SERVER on a build without them (production, 2026-12-27: four of five
// hosts inside six minutes; also 2026-12-21 and twice on 2026-12-24).
// Past the limit each call counts as failed, which already had an answer:
// the budget keeps its last reading and the mint yields no TURN, so the
// room opens without the relay candidates instead of not opening. The mint
// gets a second try; the reading and both tries back to back (7.5 s) stay
// inside the game's 12 s.
const TURN_UPSTREAM_TIMEOUT_MS = 2500;
const TURN_MINT_TRIES = 2;

// Runs work(signal) and rejects once `ms` have passed. The signal aborts a
// fetch that honours it; the race also covers one that does not, and a
// body that stalls after its headers arrived.
export function within_ms(ms, work) {
  const ctl = new AbortController();
  let timer;
  const limit = new Promise((_, reject) => {
    timer = setTimeout(() => {
      ctl.abort();
      reject(new Error(`no answer in ${ms} ms`));
    }, ms);
  });
  return Promise.race([work(ctl.signal), limit])
      .finally(() => clearTimeout(timer));
}

export function turn_budget_gb(env) {
  const v = Number(env.TURN_BUDGET_GB);
  return Number.isFinite(v) && v > 0 ? v : TURN_BUDGET_GB_DEFAULT;
}

// Month-to-date TURN egress in bytes via the GraphQL Analytics API
// (callsTurnUsageAdaptiveGroups, summed over the current UTC month for our
// key). Returns null when unconfigured, unreachable, or unparseable.
export async function turn_egress_month_bytes(
    env, fetcher = fetch, now = new Date(),
    timeout_ms = TURN_UPSTREAM_TIMEOUT_MS) {
  if (!env.CF_ACCOUNT_ID || !env.CF_ANALYTICS_TOKEN || !env.TURN_KEY_ID)
    return null;
  const y = now.getUTCFullYear();
  const m = String(now.getUTCMonth() + 1).padStart(2, "0");
  const from = `${y}-${m}-01`;
  const to = now.toISOString().slice(0, 10);
  // Values are interpolated inline (none are user input) so the query needs
  // no variable declarations — the Date scalar coerces from the strings.
  const query = `query { viewer { accounts(filter: {accountTag: "${env.CF_ACCOUNT_ID}"}) {
    callsTurnUsageAdaptiveGroups(limit: 100, filter: {
      keyId: "${env.TURN_KEY_ID}", date_geq: "${from}", date_leq: "${to}"
    }) { sum { egressBytes } } } } }`;
  try {
    return await within_ms(timeout_ms, async (signal) => {
      const resp = await fetcher("https://api.cloudflare.com/client/v4/graphql", {
        method: "POST",
        headers: {
          Authorization: `Bearer ${env.CF_ANALYTICS_TOKEN}`,
          "Content-Type": "application/json",
        },
        body: JSON.stringify({ query }),
        signal,
      });
      if (!resp.ok) {
        // An answer that is a refusal: logged with its status, so a tail
        // shows it apart from a call that did not answer.
        console.log(`turn budget reading refused: http ${resp.status}`);
        return null;
      }
      const data = await resp.json();
      const accounts = data && data.data && data.data.viewer &&
                       data.data.viewer.accounts;
      const groups = accounts && accounts[0] &&
                     accounts[0].callsTurnUsageAdaptiveGroups;
      if (!Array.isArray(groups)) return null;
      let bytes = 0;
      for (const g of groups) bytes += Number(g && g.sum && g.sum.egressBytes) || 0;
      return bytes;
    });
  } catch (e) {
    // Visible in `npx wrangler tail`: says WHICH of the two calls did not
    // answer (the mint logs its own line).
    console.log(`turn budget reading failed: ${e && e.message}`);
    return null;
  }
}

// Per-isolate cache of the last reading. Cross-isolate durability is not
// needed: every isolate re-derives the same verdict from the same source of
// truth within one recheck window.
let turn_budget_cache = { bytes: null, at: 0 };
export function turn_budget_cache_reset() {   // tests only
  turn_budget_cache = { bytes: null, at: 0 };
}

export async function turn_budget_ok(env, fetcher = fetch,
                                     now_ms = Date.now(),
                                     timeout_ms = TURN_UPSTREAM_TIMEOUT_MS) {
  if (now_ms - turn_budget_cache.at > TURN_BUDGET_RECHECK_MS) {
    // Keep the last reading and retry soon rather than in a full window.
    // Marked BEFORE the wait: requests that arrive while this reading is
    // still out, or after its request was cancelled part way, go by the
    // last reading instead of each waiting on the same slow call.
    turn_budget_cache.at = now_ms - TURN_BUDGET_RECHECK_MS + TURN_BUDGET_RETRY_MS;
    const bytes = await turn_egress_month_bytes(env, fetcher, new Date(),
                                                timeout_ms);
    if (bytes !== null) turn_budget_cache = { bytes, at: now_ms };
  }
  if (turn_budget_cache.bytes === null) return true; // never measured: stay open
  return turn_budget_cache.bytes < turn_budget_gb(env) * 1e9;
}

// Should a join get TURN credentials? Only when there is a room worth
// joining: a live host with a free slot — or, for a REJOIN, a host in its
// reclaim grace. A host that drops its socket (a console suspending, a phone
// backgrounded) is exactly when its peer auto-rejoins, and that rejoin waits
// in the room for the host to come back. Minting nothing then left the
// rejoiner STUN-only for the whole attempt: a relay-only or hard-NAT client
// could never connect and sat out a 40 s ICE timeout before its next join
// (Xbox dev kit, 2026-10-20). A fresh (non-rejoin) join to a host-less room
// still mints nothing.
export function join_should_mint(st, rejoin) {
  if (!st || st.full) return false;
  const rj = !!rejoin && st.rejoin_ok !== false;
  return !!st.host || (rj && !!st.grace);
}

// Short-lived Cloudflare Calls TURN credentials, minted per connection.
// Configured via secrets (wrangler secret put TURN_KEY_ID / TURN_API_TOKEN);
// without them this returns [] and the game stays STUN-only.
export async function turn_ice_servers(
    env, fetcher = fetch, timeout_ms = TURN_UPSTREAM_TIMEOUT_MS) {
  // TURN kill switch: `wrangler secret put TURN_OFF` cuts the metered relay
  // bandwidth (STUN-only) while signaling keeps working. Delete to restore.
  if (env.TURN_OFF) return [];
  // Dev/test hook (a wrangler dev --var, like FAKE_VERIFY; never set on a
  // deployed worker): mint a placeholder server so the protocol tests can
  // see WHICH joins get TURN without contacting Cloudflare.
  if (env.FAKE_TURN === "1")
    return [{ urls: "turn:fake.invalid:3478", username: "fake",
              credential: "fake" }];
  if (!env.TURN_KEY_ID || !env.TURN_API_TOKEN) return [];
  // Automatic monthly budget (see turn_budget_ok above): past the cap the
  // free account must not mint. Same STUN-only degradation as TURN_OFF.
  if (!(await turn_budget_ok(env, fetcher, Date.now(), timeout_ms))) {
    console.log("turn budget tripped — minting paused (STUN-only)");
    return [];
  }
  // A try that fails or runs past its limit gets one more: the hangs seen
  // in production were single calls, with the next one answering in a
  // second (see TURN_UPSTREAM_TIMEOUT_MS). A 5xx answer counts as a failed
  // try (turn_mint_once throws on it); a 4xx is the service refusing us and
  // gets no second try. After that the room opens without TURN for this
  // connection.
  for (let attempt = 1; attempt <= TURN_MINT_TRIES; attempt++) {
    try {
      return await within_ms(timeout_ms,
                             (signal) => turn_mint_once(env, fetcher, signal));
    } catch (e) {
      // Visible in `npx wrangler tail`: WHICH call did not answer.
      console.log(`turn mint try ${attempt} failed: ${e && e.message}`);
    }
  }
  return [];
}

async function turn_mint_once(env, fetcher, signal) {
  const resp = await fetcher(
      `https://rtc.live.cloudflare.com/v1/turn/keys/${env.TURN_KEY_ID}/credentials/generate`,
      {
        method: "POST",
        headers: {
          Authorization: `Bearer ${env.TURN_API_TOKEN}`,
          "Content-Type": "application/json",
        },
        // TTL must OUTLIVE the session, not just connection setup: TURN
        // allocations stay alive through periodic Refresh requests, and
        // refreshes authenticate with this credential — when it expires,
        // a relayed session dies within one allocation lifetime
        // (~15-25 min at the old 15-min TTL; the auto-pause/rejoin
        // machinery healed it, but as a mystery hiccup for exactly the
        // players on the worst networks). Neither peer can renew
        // mid-session: libdatachannel has no ICE restart, so renewal
        // would mean a full make-before-break transport swap. 4 h
        // covers any plausible sitting; the harvested-credential risk
        // this lengthens is already bounded by per-IP mint rate limits
        // (and an issuance budget, when added). Cloudflare's cap: 48 h.
        // `wrangler secret put TURN_TTL` overrides (seconds, clamped to
        // Cloudflare's 48 h cap) — for expiry testing with a tiny TTL;
        // delete the secret to restore the default.
        body: JSON.stringify({ ttl: turn_ttl(env) }),
        signal,
      });
  // A server-side failure (502/503/504 ...) is worth the second try; the
  // caller logs it as a failed try with this status.
  if (resp.status >= 500) throw new Error(`http ${resp.status}`);
  if (!resp.ok) {
    // 4xx: our key, token or request was refused. Asking again changes
    // nothing, so this is the answer.
    console.log(`turn mint refused: http ${resp.status}`);
    return [];
  }
  const data = await resp.json();
  const s = data && data.iceServers;
  if (!s || !s.urls) {
    console.log("turn mint answer held no servers");
    return [];
  }
  // Visible in `npx wrangler tail` — the only way to confirm a TURN_TTL
  // override actually took effect for a given mint (the credential
  // itself never exposes its expiry to the game). Logged only once the
  // whole answer has been read: a body that stalls after its headers is a
  // failed try, not a mint.
  console.log(`turn creds minted, ttl=${turn_ttl(env)}s`);
  const urls = Array.isArray(s.urls) ? s.urls : [s.urls];
  return urls.map((u) => ({
    urls: u, username: s.username, credential: s.credential,
  }));
}

// One cheap Limiter-DO round-trip per /ws request: it both counts and
// verdicts the attempt. Returns true when the attempt is within budget.
async function within_limit(env, ip, action) {
  const limiter = env.LIMITS.get(env.LIMITS.idFromName(ip));
  const resp = await limiter.fetch(`https://limiter/hit?action=${action}`);
  try {
    const data = await resp.json();
    return !!data.allowed;
  } catch (e) {
    return true; // never let a limiter hiccup lock everyone out
  }
}

// Rate-limit / policy refusal at the worker level. The upgrade is already
// confirmed a websocket by the time we reach these, so we complete it and
// hand back a readable {t:"err"} frame (same pattern as Room.reject_ws);
// a plain 429 is the fallback if somehow there is no upgrade.
function reject_ws(request, reason) {
  if (request.headers.get("Upgrade") !== "websocket")
    return new Response(reason, { status: 429 });
  const pair = new WebSocketPair();
  pair[1].accept();
  pair[1].send(JSON.stringify({ t: "err", reason }));
  pair[1].close(1000);
  return new Response(null, { status: 101, webSocket: pair[0] });
}

export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    if (url.pathname !== "/ws")
      return new Response("newtonia-signal", { status: 200 });
    if (request.headers.get("Upgrade") !== "websocket")
      return new Response("expected websocket", { status: 426 });

    // Reject cross-site browser callers before spending a limiter round-trip
    // or minting TURN. A blocked page gets a readable {t:"err"} frame.
    if (!origin_allowed(env, request.headers.get("Origin")))
      return reject_ws(request, "forbidden-origin");

    // CF-Connecting-IP may be absent under miniflare (wrangler dev --local);
    // a fixed fallback key still lets the limiter exercise end to end.
    const ip = rate_key(request.headers.get("CF-Connecting-IP") || "local");
    const role = url.searchParams.get("role");
    // Relay-only privacy flag (header), passed through to the room.
    const ro = url.searchParams.get("ro") === "1" ? "&ro=1" : "";

    // Master kill switch: `wrangler secret put DISABLED` (any value) refuses
    // all rooms without a redeploy; `wrangler secret delete DISABLED` restores.
    // A refused host gets an error frame and drops to the manual clipboard
    // code flow (net_lobby fall_back_to_manual), so friends can still play.
    // No TURN is minted on a refused request. Checked before the limiter and
    // before turn_ice_servers so a disabled worker mints nothing and spends
    // no Limiter-DO round-trips.
    if (env.DISABLED)
      return reject_ws(request, role === "join" ? "no-such-room" : "disabled");

    if (role === "host") {
      if (!(await within_limit(env, ip, "host")))
        return reject_ws(request, "rate-limited");
      // Host RECLAIM (M3-1): a disconnected host returning within the
      // grace window proves ownership with the token from its room frame.
      // Validate the code shape, then confirm the token against the room
      // BEFORE minting TURN — a garbage or wrong-token reclaim shouldn't
      // cost a credential (mirrors the /exists pre-check on the join path).
      const token = url.searchParams.get("token");
      if (token) {
        const code = (url.searchParams.get("code") || "").toUpperCase();
        if (code.length !== CODE_LEN ||
            [...code].some((c) => !CODE_ALPHABET.includes(c)))
          return new Response("bad code", { status: 400 });
        const room = env.ROOMS.get(env.ROOMS.idFromName(code));
        let ice = [];
        try {
          const pre = await room.fetch(new Request(
              `https://room/reclaim-check?token=${encodeURIComponent(token)}`));
          const st = await pre.json();
          if (st.ok) ice = await turn_ice_servers(env);
        } catch (e) {}
        return room.fetch(new Request(
            `https://room/reclaim?code=${code}&token=${encodeURIComponent(token)}&ice=${encodeURIComponent(JSON.stringify(ice))}${ro}`,
            request));
      }
      // Fresh host: passing the limiter is the authorization for this
      // attempt. Missing TURN secrets still yield [] (STUN-only).
      const ice = await turn_ice_servers(env);
      // Mint an unused code: a fresh Room accepts a host only if it has
      // none; collisions (live room with that code) refuse and we retry.
      for (let attempt = 0; attempt < 8; attempt++) {
        const code = random_code();
        const room = env.ROOMS.get(env.ROOMS.idFromName(code));
        const resp = await room.fetch(
            new Request(`https://room/host?code=${code}&ice=${encodeURIComponent(JSON.stringify(ice))}${ro}`, request));
        if (resp.status !== 409) return resp;
      }
      return new Response("no free room codes", { status: 503 });
    }

    if (role === "join") {
      const code = (url.searchParams.get("code") || "").toUpperCase();
      if (code.length !== CODE_LEN ||
          [...code].some((c) => !CODE_ALPHABET.includes(c)))
        return new Response("bad code", { status: 400 });
      if (!(await within_limit(env, ip, "join")))
        return reject_ws(request, "rate-limited");
      const room = env.ROOMS.get(env.ROOMS.idFromName(code));
      // The client's auto-rejoin flags itself so the room's host-reported
      // seat count doesn't refuse a pilot whose seat the host hasn't yet
      // noticed is free (Room.room_full).
      const is_rejoin = url.searchParams.get("rejoin") === "1";
      const rejoin = is_rejoin ? "&rejoin=1" : "";
      const raw_rt = url.searchParams.get("rt");
      const rt_q = typeof raw_rt === "string" && raw_rt.length > 0 &&
                   raw_rt.length <= 64
          ? `&rt=${encodeURIComponent(raw_rt)}` : "";
      // Lightweight pre-check so credentials are minted only when there is
      // actually an open room to join (join_should_mint). A miss falls
      // through to the real /join, which emits the proper error.
      let ice = [];
      try {
        // The rejoin flag + token ride the probe too, so `full` and `rejoin_ok`
        // evaluate identically to /join: a live host still reporting 0 free
        // seats hasn't noticed the loss yet, while an unauthenticated ?rejoin=1
        // against a token-aware host is refused without minting TURN (W-02).
        const pre_qs = is_rejoin
            ? `?rejoin=1${rt_q}`
            : (rt_q ? `?${rt_q.slice(1)}` : "");
        const pre = await room.fetch(new Request(
            "https://room/exists" + pre_qs));
        const st = await pre.json();
        if (join_should_mint(st, is_rejoin)) ice = await turn_ice_servers(env);
      } catch (e) {}
      return room.fetch(new Request(
          `https://room/join?code=${code}&ice=${encodeURIComponent(JSON.stringify(ice))}${rejoin}${rt_q}${ro}`, request));
    }

    if (role === "look") {
      // A seated player asking who the room's joiners are (accept_look).
      // No TURN: it pairs with nobody. Counted as a join attempt, since
      // it needs the room code just the same.
      const code = (url.searchParams.get("code") || "").toUpperCase();
      if (code.length !== CODE_LEN ||
          [...code].some((c) => !CODE_ALPHABET.includes(c)))
        return new Response("bad code", { status: 400 });
      if (!(await within_limit(env, ip, "join")))
        return reject_ws(request, "rate-limited");
      const room = env.ROOMS.get(env.ROOMS.idFromName(code));
      return room.fetch(new Request(`https://room/look?code=${code}`, request));
    }

    return new Response("bad role", { status: 400 });
  },
};

// Per-IP fixed-window rate limiter. One instance per client IP (keyed by
// idFromName), counting host-creates and join-attempts separately.
export class Limiter {
  constructor(state, env) {
    this.state = state;
    this.env = env;  // test-only limit overrides (see HOST_LIMIT)
    // The window counters MUST survive DO eviction. An idle Durable Object
    // is evicted and its constructor re-runs on the next request; if these
    // lived only in memory (as they used to), that reset the fixed window
    // and let a client pacing just slower than the eviction interval mint
    // TURN credentials without bound — the cap this DO exists to enforce.
    // So persist to storage and reload here, mirroring the Room DO.
    this.l = { windowStart: 0, hostCount: 0, joinCount: 0 };
    state.blockConcurrencyWhile(async () => {
      const stored = await state.storage.get("limits");
      if (stored) this.l = stored;
    });
  }

  async fetch(request) {
    const action = new URL(request.url).searchParams.get("action");
    const now = Date.now();
    if (now - this.l.windowStart > RATE_WINDOW_MS) {
      this.l.windowStart = now;
      this.l.hostCount = 0;
      this.l.joinCount = 0;
    }
    const host_limit = Number(this.env && this.env.RATE_HOST_LIMIT) || HOST_LIMIT;
    const join_limit = Number(this.env && this.env.RATE_JOIN_LIMIT) || JOIN_LIMIT;
    let allowed;
    if (action === "host") allowed = ++this.l.hostCount <= host_limit;
    else allowed = ++this.l.joinCount <= join_limit;
    await this.state.storage.put("limits", this.l);
    // Self-clean: once a full window elapses with no further hits the stored
    // count is meaningless, so free it via the alarm rather than leaving one
    // storage row per IP ever seen (unbounded growth = its own abuse vector).
    await this.state.storage.setAlarm(now + RATE_WINDOW_MS + 1000);
    return new Response(JSON.stringify({ allowed }),
                        { headers: { "Content-Type": "application/json" } });
  }

  async alarm() {
    if (Date.now() - this.l.windowStart > RATE_WINDOW_MS)
      await this.state.storage.deleteAll();
  }
}

// Is this socket still OPEN? Hibernation-API sockets report readyState
// (1 = OPEN); a socket whose close() is in flight reads CLOSING and must
// not count as a present peer. A socket that reports no readyState at all
// (a test fake) is taken as open.
function ws_open(ws) {
  const rs = ws && ws.readyState;
  return rs === undefined || rs === null || rs === 1;
}

// Bounded `mid` for a relayed/buffered candidate frame (see MAX_MID_LEN).
// Numbers are accepted (some stacks send the media-section index bare);
// anything else, or an over-long string, collapses to "0".
function mid_of(msg) {
  const m = msg.mid;
  if (typeof m === "number" && Number.isFinite(m)) return String(m);
  if (typeof m === "string" && m.length > 0 && m.length <= MAX_MID_LEN) return m;
  return "0";
}

// Relay-only privacy filters (header). A candidate passes only if it is a
// relayed one: its " typ " token says so. Anything unparseable is dropped,
// since a candidate we cannot read is a candidate we cannot vouch for.
export function cand_is_relay(cand) {
  const m = / typ ([a-z]+)/.exec(cand);
  return !!m && m[1] === "relay";
}

// A relay candidate's related address (raddr) is the sender's own mapped
// address. libjuice and browsers already send 0.0.0.0 there; mask it anyway,
// so no other stack's choice can carry the address through.
export function mask_related(cand) {
  return cand.replace(/ raddr \S+ rport \d+/, " raddr 0.0.0.0 rport 0");
}

// The same rule over a whole SDP: keep relay a=candidate lines, drop the
// rest, and blank the default connection address (c=, and the m= port that
// goes with it), which libdatachannel fills from the default candidate —
// the host or srflx address on a gathered offer. ICE reads the candidates,
// never the default, so 0.0.0.0:9 (what a trickle offer already carries)
// costs nothing.
export function strip_direct_sdp(sdp) {
  const eol = sdp.includes("\r\n") ? "\r\n" : "\n";
  const out = [];
  for (const line of sdp.split(/\r?\n/)) {
    if (line.startsWith("a=candidate:")) {
      if (cand_is_relay(line)) out.push(mask_related(line));
    } else if (line.startsWith("c=IN ")) {
      out.push("c=IN IP4 0.0.0.0");
    } else if (line.startsWith("m=")) {
      out.push(line.replace(/^(m=\S+ )\d+/, "$19"));
    } else {
      out.push(line);
    }
  }
  return out.join(eol);
}

// Per-socket frame budget state (Room.over_budget). Keyed by the socket
// object, so it dies with the socket.
const frame_budget = new WeakMap();

function tok_eq(a, b) {
  if (typeof a !== "string" || typeof b !== "string" || a.length !== b.length)
    return false;
  let d = 0;
  for (let i = 0; i < a.length; i++) d |= a.charCodeAt(i) ^ b.charCodeAt(i);
  return d === 0;
}

// One Durable Object per room code. Uses the WebSocket HIBERNATION API:
// after the handshake burst the signaling socket sits idle for the whole
// game session (traffic is peer-to-peer over WebRTC), so the DO evicts
// between messages and stops billing wall-clock for idle held sockets.
//
// Because the DO can be evicted, in-memory fields don't survive — room
// state (offer/token/grace/closed) lives in DO storage (this.r, loaded in
// the constructor), and the host/joiner sockets are recovered by tag via
// getWebSockets(). Timers are a single storage alarm (grace/TTL cleanup);
// correctness still rides the lazy expiry checks in fetch().
export class Room {
  constructor(state, env) {
    this.state = state;
    this.env = env;  // for the identity verifier's platform API key / dev flag
    this.r = { offer: null, host_cands: [], host_token: null,
               host_lost_at: 0, created: 0, closed: false,
               // The host's last attested identity, kept for replay to a
               // joiner that arrives after attestation.
               host_identity: null,
               seats_free: null, seated_jids: null, seated_before: null,
               // PB-D5 per-joiner state. next_jid is the monotonic id mint
               // (never reused — see the module header); jids[jid] holds
               // {identity, verify_at, claim_at, epoch} and outlives its
               // socket when a VERIFIED identity was attested (a host
               // reclaim replays it — socket closed != player gone, the
               // game rides the independent WebRTC transport; unverified
               // claims are reaped so a claim flood can't grow the record
               // past the DO storage value cap). Addressed offers/cands
               // are relay-only — a jid's socket is connected for its
               // whole life, so there is nothing to buffer for it; the
               // legacy offer/host_cands slot above keeps the unaddressed
               // 2P semantics.
               next_jid: 1, jids: {},
               // Lookup sockets (accept_look), keyed by their own id from
               // the same mint: the same bookkeeping as a jid plus the
               // pending request. Deleted with the socket.
               looks: {} };
    state.blockConcurrencyWhile(async () => {
      const stored = await state.storage.get("room");
      // Spread over the defaults: a room stored by the pre-multi-join
      // worker lacks the per-jid fields and must not resurrect undefined.
      if (stored) this.r = { seats_free: null, seated_jids: null, seated_before: null,
                             next_jid: 1, jids: {}, looks: {}, ...stored };
    });
  }

  async save() { await this.state.storage.put("room", this.r); }

  // Live sockets by tag (hibernation-safe — survives DO eviction). Every
  // joiner carries BOTH the generic "joiner" tag (dispatch) and its own
  // "j:<n>" tag (addressing).
  //
  // getWebSockets() can still return a socket in CLOSING state after
  // ws.close() (Cloudflare docs) — so every liveness read filters on
  // readyState (ws_open), and alive() additionally requires the ROOM to be
  // live (host_token set). Without both, the alarm's TTL cleanup left a
  // window (the close completing) where the closing host still counted as
  // present, `created` was already 0 (so the lazy TTL check was off),
  // /exists reported a host and /join seated a player into an expired room
  // with no usable host or offer (review of PR #527).
  hostWs()   { return this.state.getWebSockets("host").find(ws_open) || null; }
  joinerWss() { return this.state.getWebSockets("joiner").filter(ws_open); }
  joinerWsById(jid) {
    return this.state.getWebSockets("j:" + jid).find(ws_open) || null;
  }
  // The oldest connected joiner — the unaddressed-frame target (legacy 2P
  // hosts know only one peer). Jids are monotonic, so oldest = smallest; a
  // socket accepted by the PRE-multi-join worker carries no jid tag
  // (deploy-moment survivor) and counts as oldest of all.
  oldestJoinerWs() {
    let best = null, best_jid = Infinity;
    for (const ws of this.joinerWss()) {
      const jid = this.jidOf(ws);
      const k = jid === null ? 0 : jid;
      if (k < best_jid) { best_jid = k; best = ws; }
    }
    return best;
  }
  // A pairing is private when either end opened its socket with ro=1
  // (header). The host's flag also lives in the room record, so replays
  // to a late joiner and frames sent while the host is in grace still
  // know it.
  is_ro(ws) { return !!ws && this.state.getTags(ws).includes("ro"); }
  relay_private(jws) { return !!this.r.host_ro || this.is_ro(jws); }
  cand_frame_for(jws, frame) {
    if (!this.relay_private(jws)) return frame;
    if (!cand_is_relay(frame.cand)) return null;
    return { ...frame, cand: mask_related(frame.cand) };
  }
  sdp_for(jws, sdp) {
    return this.relay_private(jws) ? strip_direct_sdp(sdp) : sdp;
  }

  jidOf(ws) {
    for (const tag of this.state.getTags(ws))
      if (tag.startsWith("j:")) return Number(tag.slice(2));
    return null;
  }

  safeSend(ws, obj) { try { ws.send(JSON.stringify(obj)); } catch (e) {} }

  // The room is "held" while a disconnected host may still reclaim it.
  in_grace(now) {
    return !this.hostWs() && this.r.host_token &&
           this.r.host_lost_at && now - this.r.host_lost_at < HOST_GRACE_MS;
  }
  // A room is alive only while it HAS a host token (accept_host mints it,
  // expiry clears it) — a lingering closing socket never revives a room.
  alive(now) {
    return !!this.r.host_token && (!!this.hostWs() || this.in_grace(now));
  }

  // Is there a seat for a NEW joiner? Two sources, either refuses:
  //  - the socket count (MAX_JOINERS open joiner sockets) — the only
  //    signal a legacy host gives, and the one the waiting room fills;
  //  - the host's own {t:"seats", free} report, because seated joiners
  //    CLOSE their relay socket once their WebRTC session is up, so a
  //    running game with every seat taken counted as an EMPTY room here:
  //    the fifth player was admitted into it and sat on "JOINING THE ROOM"
  //    until a client-side timeout, since the host never offers a seat it
  //    doesn't have (field, 2026-09-15). Enforced only while the host
  //    socket is OPEN — in grace the host can't refresh the count, and the
  //    stale one must not shut the door on a rejoiner.
  //  A REJOIN (?rejoin=1, the client's auto-reconnect) is exempt from the
  //  host's count when authorized (W-02): against a token-aware host
  //  (seated_jids !== null) the joiner must present the worker-minted token
  //  (`rt`) of a jid the host confirmed as seated (with a fallback when a
  //  seated jid joined from an older token-unaware client build). A token
  //  counts for the whole chain of rejoins it belongs to: the host lists the
  //  jid the pilot LAST came back on, while a retry's token descends from
  //  their first one, so the two are matched by root (roots_of). Legacy
  //  hosts that omit `jids` from {t:"seats"} keep the pre-token exemption.
  token_holder_jid(rt) {
    if (typeof rt !== "string" || rt.length < 16 || rt.length > 64) return null;
    for (const k of Object.keys(this.r.jids)) {
      const e = this.r.jids[k];
      if (e && typeof e.token === "string" && tok_eq(e.token, rt)) return k;
    }
    return null;
  }

  // The jid a rejoin chain started from (its own jid for a fresh join, or
  // once the entry is gone).
  root_of(jid) {
    const e = this.r.jids[jid];
    return String((e && e.root_jid) || jid);
  }

  // The chains a list of seated jids belongs to.
  roots_of(jids) {
    return new Set(jids.map((j) => this.root_of(j)));
  }

  rejoin_exempt(rejoin, rt = null) {
    if (!rejoin) return false;
    if (!Array.isArray(this.r.seated_jids)) return true;
    const holder = this.token_holder_jid(rt);
    if (holder !== null && this.roots_of(this.r.seated_jids).has(this.root_of(holder)))
      return true;
    for (const sj of this.r.seated_jids) {
      const e = this.r.jids[sj];
      if (e && !e.rt_cap) return true;
    }
    return false;
  }

  room_full(rejoin, rt = null) {
    if (this.joinerWss().length >= MAX_JOINERS) return true;
    if (this.rejoin_exempt(rejoin, rt)) return false;
    return this.r.seats_free === 0 && !!this.hostWs();
  }

  async fetch(request) {
    const url = new URL(request.url);
    const code = url.searchParams.get("code");
    let ice = [];
    try { ice = JSON.parse(url.searchParams.get("ice") || "[]"); } catch (e) {}
    const ro = url.searchParams.get("ro") === "1";
    const now = Date.now();

    // Same boundary rule as alarm(): the room is over AT the deadline.
    if (this.alive(now) && this.r.created && now - this.r.created >= ROOM_TTL_MS)
      await this.expire();
    // Grace elapsed with no reclaim: the room is finished.
    if (!this.hostWs() && this.r.host_token && !this.in_grace(now))
      await this.expire();

    if (url.pathname === "/exists") {
      // Worker's pre-mint probe: is there an open slot worth minting for?
      // `joiner` (any-connected) kept for shape compatibility; the worker
      // reads `full` since multi-join.
      const is_rejoin = url.searchParams.get("rejoin") === "1";
      const rt = url.searchParams.get("rt");
      const n = this.joinerWss().length;
      const body = { host: !!this.r.host_token && !!this.hostWs(),
                     grace: !!this.in_grace(now),
                     joiner: n > 0,
                     joiners: n,
                     full: this.room_full(is_rejoin, rt) };
      if (is_rejoin) body.rejoin_ok = this.rejoin_exempt(true, rt);
      return new Response(JSON.stringify(body),
                          { headers: { "Content-Type": "application/json" } });
    }

    if (url.pathname === "/host") {
      // In-grace rooms still own their code — a fresh host must not
      // squat a room whose original host may return.
      if (this.alive(now))
        return new Response("room in use", { status: 409 });
      const pair = new WebSocketPair();
      await this.accept_host(pair[1], code, now, ice, ro);
      return new Response(null, { status: 101, webSocket: pair[0] });
    }

    if (url.pathname === "/reclaim-check") {
      // Worker's pre-mint probe: would this token actually reclaim the room?
      // Same predicate as /reclaim below, minus the socket upgrade, so TURN
      // is minted only for a reclaim that will succeed. The real /reclaim
      // re-checks, so a state change in the gap is refused there (no leak).
      // A lingering host socket (abrupt drop, close not yet detected) still
      // yields ok: the reclaim below evicts it, so TURN must be minted.
      const token = url.searchParams.get("token");
      const ok = this.r.host_token && token === this.r.host_token &&
                 (this.hostWs() || this.in_grace(now));
      return new Response(JSON.stringify({ ok: !!ok }),
                          { headers: { "Content-Type": "application/json" } });
    }

    if (url.pathname === "/reclaim") {
      const token = url.searchParams.get("token");
      // A valid host token proves ownership. A host returning after an
      // ABRUPT drop (wifi off, laptop sleep) routinely finds its OLD socket
      // still registered — the DO hasn't seen the TCP close yet — so
      // hostWs() is truthy and grace never started. Rejecting that as
      // "room-in-use" stranded the rightful host on CONNECTION LOST (Glenn:
      // reclaim after wifi-off). Accept whenever the token matches and the
      // room isn't truly gone (a live-or-stale host socket, or still in
      // grace); reclaim_host evicts any lingering socket.
      if (!this.r.host_token || token !== this.r.host_token)
        return this.reject_ws("no-such-room");
      if (!this.hostWs() && !this.in_grace(now))
        return this.reject_ws("no-such-room");
      const pair = new WebSocketPair();
      await this.reclaim_host(pair[1], code, ice, ro);
      return new Response(null, { status: 101, webSocket: pair[0] });
    }

    if (url.pathname === "/join") {
      // Joining is allowed while the host is in grace too: the joiner
      // waits and the reclaimed host's fresh offer is relayed on arrival.
      //
      // Tombstone FIRST, before any socket-liveness heuristic: ws.close()
      // is async, so the host socket expire("host-closed") just closed can
      // linger in getWebSockets() for a beat — alive() then read a
      // deliberately closed room as live and ACCEPTED the joiner into it,
      // where they sat in silence (no host, no offer, and no err ever
      // sent). The host said it left; no lingering socket outranks that.
      // A fresh /host on the code resets closed, so this refuses nothing
      // legitimately re-hosted. Caught by host_close_broadcast_test.mjs's
      // late join, which lost this race twice in five runs on the loaded
      // CI runners (2026-08-14) while passing everywhere locally.
      if (this.r.closed || !this.alive(now))
        return this.reject_ws(this.r.closed ? "host-closed" : "no-such-room");
      const is_rejoin = url.searchParams.get("rejoin") === "1";
      const rt = url.searchParams.get("rt");
      if (this.room_full(is_rejoin, rt))
        return this.reject_ws("room-full");
      const pair = new WebSocketPair();
      await this.accept_joiner(pair[1], ice, ro, is_rejoin, rt);
      return new Response(null, { status: 101, webSocket: pair[0] });
    }

    if (url.pathname === "/look") {
      if (this.r.closed || !this.alive(now))
        return this.reject_ws(this.r.closed ? "host-closed" : "no-such-room");
      // A handful at a time is plenty (one per seated player asking); the
      // cap keeps a flood from growing the room record.
      if (this.state.getWebSockets("look").filter(ws_open).length >= MAX_LOOKS)
        return this.reject_ws("room-full");
      const pair = new WebSocketPair();
      await this.accept_look(pair[1]);
      return new Response(null, { status: 101, webSocket: pair[0] });
    }

    return new Response("not found", { status: 404 });
  }

  // Refusals still complete the WS upgrade so the client gets a readable
  // {t:"err"} frame. Ephemeral socket, closed at once — not hibernated.
  reject_ws(reason) {
    const pair = new WebSocketPair();
    pair[1].accept();
    pair[1].send(JSON.stringify({ t: "err", reason }));
    pair[1].close(1000);
    return new Response(null, { status: 101, webSocket: pair[0] });
  }

  send_ice(ws, ice) {
    // One flat frame per server: the game's JSON parser is flat-object only.
    for (const s of ice)
      this.safeSend(ws, { t: "ice", urls: s.urls,
                          username: s.username, credential: s.credential });
  }

  // Per-jid identity bookkeeping (identity/verify_at/claim_at/epoch).
  // Created on first touch; identity-BEARING entries outlive their socket
  // (reclaim replay), identity-less disconnected ones are pruned on the
  // next accept_joiner so a churny room can't grow the record unbounded.
  jid_entry(jid) {
    if (!this.r.jids[jid])
      this.r.jids[jid] = { identity: null, verify_at: 0, claim_at: 0, epoch: 0 };
    return this.r.jids[jid];
  }
  // The same bookkeeping for whichever role announced: a joiner's, or a
  // lookup socket's (this.r.looks, see accept_look).
  id_entry(role, jid) {
    if (role !== "look") return this.jid_entry(jid);
    if (!this.r.looks[jid])
      this.r.looks[jid] = { identity: null, verify_at: 0, claim_at: 0, epoch: 0 };
    return this.r.looks[jid];
  }

  // ---- peer identity attestation (NETPLAY.md V0/V1) ----------------------
  // A client announced {t:"identity", platform, name, cred?}. Bound the
  // claimed fields, verify the credential against the platform backend, store
  // the attested result for replay, and push it to the peers. Verification
  // NEVER rejects the room: a failure attests nothing (verified:false) and
  // the peers render a role label. `jid` names the announcing joiner (null
  // for the host); all its bookkeeping lives in this.r.jids[jid].
  async attest_identity(role, msg, jid) {
    // A lookup socket's own bookkeeping lives apart from the joiners' (see
    // accept_look): nothing that walks the room's joiners can reach it.
    const store = role === "look" ? this.r.looks : this.r.jids;
    let platform = Number(msg.platform);
    if (!Number.isInteger(platform) || platform < 0 || platform > 255)
      platform = 0;
    const name = typeof msg.name === "string"
        ? msg.name.slice(0, MAX_IDENTITY_NAME) : "";
    const cred = typeof msg.cred === "string" &&
                 msg.cred.length <= MAX_IDENTITY_CRED ? msg.cred : "";

    let attested = { platform, name, verified: false };
    // The verified stable account id each platform backend proves — the ban
    // token's input (never forwarded raw, except an Xbox user id to the
    // room's other Xbox players — see identity_frame). "" = none proven.
    let acct = "";
    const fake = this.env && this.env.FAKE_VERIFY === "1";
    const fake_slow = fake && /^SLOW(FAIL)?:\d+(:[A-Za-z0-9]+)?$/.test(cred);
    if (fake && !fake_slow) {
      // Dev/e2e shortcut (wrangler dev only): attest the claim without
      // contacting any platform backend. NEVER set in production. Compared
      // to "1" exactly (the value every harness passes): a plain truthiness
      // test made FAKE_VERIFY=0 ENABLE the fake — the footgun class where
      // setting a flag "off" turns it on.
      attested = { platform, name, verified: true };
      // Fake "account": the cred verbatim (nseat_ban_token.sh joins twice
      // under one cred and different names), else the name, so the plain
      // e2e pilots get stable tokens too. Nameless + credless mints none —
      // the anonymous pilot stays tokenless, like a failed real verify.
      acct = cred || name;
    } else if (cred) {
      // Per-platform verifier: each proves the account against the platform's
      // own backend and returns the display NAME to attest (the wire name is
      // never trusted). An unknown/unverifiable platform has no verifier and
      // stays a claim.
      //   Steam   (2): Web-API auth ticket -> AuthenticateUserTicket + persona.
      //   iOS     (4): Game Center id signature -> Apple cert verify (account
      //                only; Apple exposes no server-side alias lookup, so the
      //                attested name is always empty — see game_center_verify.js).
      //   Android (5): Play Games server auth code -> token exchange + player.
      //   Xbox    (6): Xbox token for PlayFab -> LoginWithXbox (account only;
      //                PlayFab exposes no gamertag, so name ABSENT like iOS).
      let verify = null;
      if (fake_slow)
        // Dev/e2e slow-verify hook (FAKE_VERIFY-gated like the fast path,
        // so it can never run in production): a cred of "SLOW:<ms>" /
        // "SLOWFAIL:<ms>" runs the FULL async verify machinery — throttle,
        // epoch capture, the vacant-slot late path — with an injected delay
        // standing in for the platform round-trip, succeeding/failing the
        // verify respectively. identity_test.js races it against a socket
        // close. An optional third field names the fake account
        // ("SLOW:<ms>:<acct>"), so a slow verify can land a banned account's
        // token late (test/e2e/door_hold_ban.sh); without it the account
        // is the name, as before.
        verify = async () => {
          const parts = cred.split(":");
          const delay_ms = Math.min(Number(parts[1]) || 0, 5000);
          await new Promise((res) => setTimeout(res, delay_ms));
          return cred.startsWith("SLOWFAIL") ? null
                                             : { name, acct: parts[2] || name };
        };
      else if (platform === 2 /* NET_PLATFORM_STEAM */)
        verify = async () => {
          const v = await verifySteamTicket(this.env, cred);
          return v ? { name: v.persona || "", acct: v.steamid } : null;
        };
      else if (platform === 4 /* NET_PLATFORM_IOS */)
        verify = async () => {
          const v = await verifyGameCenterCred(this.env, cred);
          // Log WHICH (identifier, digest) Apple actually signed — the device
          // test's answer to the open M3-4 question (greppable in wrangler tail).
          if (v) console.log(`game center verified idKind=${v.idKind} hash=${v.hash}`);
          // Account proven, name unavailable from Apple: attest the empty name
          // (platform ATTESTED, name ABSENT -> peer renders "PLAYER N - IOS").
          // The proven scoped id still mints a ban token — the one identity
          // an iOS pilot has, and what makes the row bannable at all.
          return v ? { name: "", acct: v.identifier } : null;
        };
      else if (platform === 5 /* NET_PLATFORM_ANDROID */)
        verify = async () => {
          const v = await verifyPlayGamesCode(this.env, cred);
          return v ? { name: v.name || "", acct: v.playerId } : null;
        };
      else if (platform === 6 /* NET_PLATFORM_XBOX */)
        verify = async () => {
          const v = await verifyXboxToken(this.env, cred);
          if (v) console.log(`xbox verified sandbox=${v.sandbox}`);
          // Account proven, no alias from PlayFab: platform ATTESTED, name
          // ABSENT ("PLAYER N - XBOX"), ban token from the Xbox user id.
          return v ? { name: "", acct: v.xuid } : null;
        };
      if (verify) {
        // Denial-of-wallet guard: every verify is a round-trip against the
        // platform backend's budget/quota. The per-IP connect limiter bounds
        // NEW sockets but not per-message floods over an already-open one, and
        // WS frames never pass through the fetch-handler Limiter — so throttle
        // the backend call per role here. Legit re-verifies (host reclaim, a
        // client rejoin) are seconds-to-minutes apart; only a flood is
        // dropped, and a dropped frame KEEPS the last attestation (no demote).
        const now = Date.now();
        const jent = role !== "host" ? this.id_entry(role, jid) : null;
        const at = jent ? jent.verify_at : this.r.host_verify_at || 0;
        if (at && now - at < VERIFY_MIN_INTERVAL_MS)
          return;  // flooded: keep the prior attestation, spend no backend call
        // PERSIST the throttle stamp BEFORE the backend call: this DO hibernates
        // between idle messages, and an unpersisted stamp would reset on
        // eviction — a peer pacing frames across evictions could then defeat
        // the guard. Saving first makes it durable.
        if (jent) jent.verify_at = now; else this.r.host_verify_at = now;
        await this.save();
        // Occupancy epoch, captured before the verify: the input gate is
        // open across the non-storage await, so the announcing socket can
        // drop while the platform round-trip is in flight. drop_joiner/
        // drop_host bump the epoch. For the HOST role a mismatch means the
        // socket flapped — the reclaimed socket re-announces anyway, so a
        // cross-flap verify is discarded. For a JOINER the jid makes this
        // simple (PB-D5): jids are never reused, so a bumped epoch can only
        // mean the announcer ITSELF departed — never a replacement in its
        // slot — and the account just proven is still the player the peers
        // are mid-game with over the (independent) WebRTC transport (the
        // field-hit fast-ICE case, 2026-08-07). Store the attestation (a
        // host reclaim replays it) and push it to the peers now.
        const epoch = jent ? jent.epoch : this.r.host_id_epoch || 0;
        // Room GENERATION, captured beside the epoch: host_token is minted
        // once per accept_host and cleared by expire, so it names this room
        // lifetime exactly. Without it a verify outstanding across an
        // expiry + a fresh host on the SAME code (jids restart at 1) would
        // land the old pilot's attestation on the new room's joiner 1 —
        // the epoch alone cannot tell the two rooms apart (Workers review
        // 2026-09-08, F9). Re-checked after EVERY non-storage await below.
        const gen = this.r.host_token;
        const v = await verify();
        // The room can be torn down (host `close`, TTL/grace expiry) while the
        // verify fetch is in flight — the input gate is open across a non-storage
        // await. Don't write identity back onto a dead/tombstoned room, and
        // never onto a DIFFERENT room that took the code since.
        if (this.r.closed || !this.r.host_token || this.r.host_token !== gen) return;
        const jent2 = role !== "host" ? store[jid] : null;
        const epoch_now = role !== "host" ? (jent2 ? jent2.epoch : -1)
                                            : this.r.host_id_epoch || 0;
        if (epoch_now !== epoch) {
          if (role === "host" || !v || !jent2) {
            console.log(`identity ${role} verify discarded (announcer gone ` +
                        `mid-verify)`);
            return;
          }
          const late = { platform, name: v.name || "", verified: true };
          const lkey = await mint_ban_key(this.r.ban_salt, platform,
                                          v.acct || "");
          if (lkey) late.key = lkey;
          if (platform === 6 /* NET_PLATFORM_XBOX */ && v.acct) late.xuid = v.acct;
          // The digest is a non-storage await too: re-check the generation
          // before writing, and write to the entry as it is NOW.
          if (this.r.host_token !== gen || !store[jid]) return;
          store[jid].identity = late;
          await this.save();
          this.broadcast_identity(role, jid);
          console.log(`identity joiner j:${jid} late verify attested after ` +
                      `announcer closed mid-verify`);
          return;
        }
        if (v) {
          // Attested name comes from the platform, not the wire (a lying name
          // field stops mattering); the account proven is enough to badge.
          attested = { platform, name: v.name || "", verified: true };
          acct = v.acct || "";
        }
        // Verify failed (bad/expired/reused credential, backend down): fall
        // through to the never-demote guard below, which keeps the badge.
      }
    }

    // Never demote a verified badge. An unverified re-announce reaches here
    // three ways — a failed backend verify, a no-verifier platform, and a
    // credential-LESS frame (a host reclaim re-announces its identity, and
    // the warmed single-use credential may be gone by then) — and none of
    // them may overwrite verified:true with verified:false: keep the stored
    // attestation and re-push it so a reclaimed peer still hears it.
    const ent = role !== "host" ? this.id_entry(role, jid) : null;
    const prev = ent ? ent.identity : this.r.host_identity;
    if (!attested.verified && prev && prev.verified) {
      // Rate-limited on the claim stamp: the re-push exists for a
      // reclaimed peer's credential-less re-announce, which happens once —
      // an unthrottled repeat was a free relay-amplification lever.
      const rnow = Date.now();
      const rat = ent ? ent.claim_at : this.r.host_claim_at || 0;
      if (rat && rnow - rat < VERIFY_MIN_INTERVAL_MS) return;
      if (ent) ent.claim_at = rnow; else this.r.host_claim_at = rnow;
      await this.save();
      this.broadcast_identity(role, jid);
      console.log(`identity ${role} kept verified attestation ` +
                  `(unverified re-announce, credlen=${cred.length})`);
      return;
    }
    if (!attested.verified) {
      // Unverified claims bypass the backend-verify throttle above but
      // still cost a billed storage put (the whole room record) plus a
      // relay per frame — the same per-message flood gap the verify
      // throttle was added for. An identical repeat claim is free to drop
      // (nothing to store, the peers already heard it / replay covers late
      // joiners); a CHANGED claim is rate-limited per announcer on its own
      // stamp, so a claim flood can't meter-spin storage writes while a
      // later credentialed verify (separate stamp) is unaffected.
      if (prev && !prev.verified && prev.platform === attested.platform &&
          prev.name === attested.name)
        return;
      const cnow = Date.now();
      const cat = ent ? ent.claim_at : this.r.host_claim_at || 0;
      if (cat && cnow - cat < VERIFY_MIN_INTERVAL_MS)
        return;  // flooded: keep the prior claim, spend no storage write
      if (ent) ent.claim_at = cnow; else this.r.host_claim_at = cnow;
    }
    // Mint the ban token from the proven account (attested only — a bare
    // claim proves no account, so it gets none and stays unbannable-by-id).
    if (attested.verified) {
      const gen = this.r.host_token;
      const key = await mint_ban_key(this.r.ban_salt, platform, acct);
      if (key) attested.key = key;
      // The Xbox user id, kept for the room's lifetime so it can go to the
      // room's OTHER Xbox players (identity_frame) — the one exception to
      // "the raw account never leaves the worker". An Xbox console must
      // check its player's block list and privacy settings against each
      // Xbox player it plays with, which takes that player's id; the PC,
      // phone and web players in the room never receive it.
      if (platform === 6 /* NET_PLATFORM_XBOX */ && acct) attested.xuid = acct;
      // Non-storage await (F9): the room may have been replaced meanwhile.
      if (this.r.host_token !== gen) return;
    }
    if (ent) ent.identity = attested; else this.r.host_identity = attested;
    await this.save();
    this.broadcast_identity(role, jid);
    // credlen distinguishes "client sent no credential" (credlen=0 — e.g. the
    // iOS simulator not issuing an identity-verification signature) from
    // "credential sent but rejected" (credlen>0 with verified=false — a real
    // verifier/data issue worth debugging).
    console.log(`identity ${role} platform=${attested.platform} ` +
                `verified=${attested.verified} credlen=${cred.length}`);
  }

  // PB-D5 identity fan-out. The host's attestation goes to every joiner; a
  // joiner's goes to the HOST, stamped with its jid ({from}) since
  // "joiner" alone no longer identifies who, and to the other joiners only
  // when they are Xbox-verified (broadcast_identity: their block-list
  // check). Other joiners never hear it — the oldest 2P clients apply
  // identity frames role-blind, so another joiner's badge would overwrite
  // the host's on their screen. No-op for peers not connected yet — the
  // stored copy is replayed on join/reclaim instead.
  //
  // `to` is the RECIPIENT's stored identity: an Xbox-verified subject's
  // user id ({xuid}) rides the frame only when the recipient is an
  // Xbox-verified player too (the console's block-list check; see
  // attest_identity). Everyone else gets the frame without it.
  identity_frame(role, jid, to) {
    const id = role === "host" ? this.r.host_identity
                               : (this.r.jids[jid] || {}).identity;
    if (!id) return null;
    const frame = { t: "identity", role, platform: id.platform,
                    name: id.name, verified: id.verified };
    // The room-scoped ban token (see mint_ban_key). Old game builds ignore
    // the extra field; old workers simply never send it — either direction
    // degrades to the name+platform ban keys.
    if (id.key) frame.key = id.key;
    if (is_xbox_verified(id) && is_xbox_verified(to)) frame.xuid = id.xuid;
    if (role === "joiner") frame.from = String(jid);
    return frame;
  }

  // The stored identity of whoever holds this socket (host or joiner).
  identity_of(ws) {
    if (this.state.getTags(ws).includes("host")) return this.r.host_identity;
    const jid = this.jidOf(ws);
    return jid === null ? null : (this.r.jids[jid] || {}).identity || null;
  }

  broadcast_identity(role, jid) {
    // A lookup socket's identity goes to nobody: it only unlocks the answer.
    if (role === "look") { this.answer_lookup(jid); return; }
    const subject = role === "host" ? this.r.host_identity
                                    : (this.r.jids[jid] || {}).identity;
    if (role === "host") {
      for (const j of this.joinerWss()) {
        const frame = this.identity_frame(role, jid, this.identity_of(j));
        if (frame) this.safeSend(j, frame);
      }
    } else {
      const h = this.hostWs();
      const frame = this.identity_frame(role, jid, this.r.host_identity);
      if (h && frame) this.safeSend(h, frame);
      // The other joiners hear it too when they are Xbox-verified (3-4
      // player rooms): an Xbox console checks its player's block list and
      // privacy settings against everyone it plays with, not only the
      // host, and a claimed Xbox player still mid-verify is one to wait
      // for. Nobody else gets this leg (see identity_frame).
      for (const j of this.joinerWss()) {
        if (String(this.jidOf(j)) === String(jid)) continue;
        const to = this.identity_of(j);
        if (!is_xbox_verified(to)) continue;
        const f = this.identity_frame(role, jid, to);
        if (f) this.safeSend(j, f);
      }
    }
    // The subject just became an Xbox player its counterparts can be told
    // about — and that they can be told about in turn: the frames it heard
    // before it was verified carried no ids, so send the Xbox ones again.
    if (!is_xbox_verified(subject)) return;
    if (role === "host") {
      const h = this.hostWs();
      if (!h) return;
      for (const k of Object.keys(this.r.jids))
        if (is_xbox_verified(this.r.jids[k].identity))
          this.replay_identity(h, "joiner", k);
    } else {
      const j = this.joinerWsById(jid);
      if (!j) return;
      if (is_xbox_verified(this.r.host_identity))
        this.replay_identity(j, "host");
      // Every other joiner still in the room, whatever its platform: until
      // now this joiner heard none of them (see above).
      for (const k of Object.keys(this.r.jids))
        if (String(k) !== String(jid) && this.joinerWsById(k))
          this.replay_identity(j, "joiner", k);
    }
  }

  // Replay one stored attestation to a socket that just (re)joined.
  replay_identity(ws, role, jid) {
    const frame = this.identity_frame(role, jid, this.identity_of(ws));
    if (frame) this.safeSend(ws, frame);
  }

  async accept_host(ws, code, now, ice, ro = false) {
    this.state.acceptWebSocket(ws, ro ? ["host", "ro"] : ["host"]);
    this.r = { offer: null, offer_pv: null, host_cands: [], host_ro: ro,
               host_token: crypto.randomUUID(),
               // Worker-only ban-token salt — never sent to anyone (see
               // mint_ban_key; host_token goes to the host, so it can't be
               // the salt).
               ban_salt: crypto.randomUUID(),
               host_lost_at: 0, created: now, closed: false,
               host_identity: null, seats_free: null, seated_jids: null, seated_before: null,
               next_jid: 1, jids: {}, looks: {} };
    await this.save();
    await this.state.storage.setAlarm(now + ROOM_TTL_MS);
    this.send_ice(ws, ice);
    this.safeSend(ws, { t: "room", code, token: this.r.host_token });
  }

  // Reclaim: same room, same token, fresh socket. The old offer is stale
  // (its transport died with the old socket); the host re-offers.
  async reclaim_host(ws, code, ice, ro = false) {
    // Evict any lingering host socket first: an abrupt drop can leave the
    // old one registered (its TCP close undetected) until now. The valid
    // token that got us here proves this new socket is the rightful owner.
    // The old socket's later webSocketClose is a no-op — drop_host sees this
    // fresh socket and bails as "superseded".
    for (const old of this.state.getWebSockets("host")) {
      try { old.close(1000); } catch (e) {}
    }
    this.state.acceptWebSocket(ws, ro ? ["host", "ro"] : ["host"]);
    // The reclaimed socket's own flag decides from here (the same build
    // reclaims, so in practice it never changes).
    this.r.host_ro = ro;
    // The stored offer belonged to the dead socket's transports; the
    // host re-offers on the fresh one.
    this.r.offer = null;
    this.r.offer_pv = null;
    this.r.host_cands = [];
    this.r.host_lost_at = 0;
    // The seat count belonged to the dead socket's host too: it re-sends
    // on the fresh Room frame, and until then the socket count decides.
    this.r.seats_free = null;
    // The seat list goes with it, but the prune in accept_joiner still needs
    // to know whose entries matter if someone joins before the re-send.
    this.r.seated_before = this.r.seated_jids || this.r.seated_before || null;
    this.r.seated_jids = null;
    await this.save();
    this.send_ice(ws, ice);
    this.safeSend(ws, { t: "room", code, token: this.r.host_token });
    for (const j of this.joinerWss())
      this.safeSend(j, { t: "peer", ev: "host-back" });
    // The reclaimed host missed any identity the joiners sent while it was
    // gone; replay every jid's (including late-attested departed ones — the
    // player is still mid-game over WebRTC). The host re-announces its own
    // on the fresh Room frame.
    for (const jid of Object.keys(this.r.jids))
      this.replay_identity(ws, "joiner", jid);
    // Name every joiner still on the room to the fresh host socket: one
    // who knocked while the host was away got no join event (it went
    // nowhere), and a waiting-room host offers only to jids it has heard
    // of, so it would sit unoffered for good. A distinct event, not a
    // replayed "join": an in-game host reads "join" as a seated peer's
    // loss, and old builds skip unknown peer events.
    for (const j of this.joinerWss()) {
      const jid = this.jidOf(j);
      if (jid !== null) this.safeSend(ws, { t: "peer", ev: "waiting", from: String(jid) });
    }
  }

  async accept_joiner(ws, ice, ro = false, rejoin = false, rt = null) {
    const auth_rejoin = this.rejoin_exempt(rejoin, rt);
    const prev_holder = rejoin ? this.token_holder_jid(rt) : null;
    // Mint the jid and carry it in the socket's tags — the only per-socket
    // state that survives hibernation. Never reused (see the header), which
    // is what keeps the late-verify race one-sided: a fresh player can
    // never inherit a departed jid's badge.
    const jid = this.r.next_jid;
    this.r.next_jid = jid + 1;
    this.state.acceptWebSocket(ws, ro ? ["joiner", "j:" + jid, "ro"]
                                      : ["joiner", "j:" + jid]);
    const ent = this.jid_entry(jid);
    const rejoin_token = crypto.randomUUID();
    ent.token = rejoin_token;
    ent.rt_cap = typeof rt === "string" && rt.length > 0;
    const prev_ent = prev_holder !== null ? this.r.jids[prev_holder] : null;
    ent.root_jid = prev_ent ? String(prev_ent.root_jid || prev_holder)
                            : String(jid);
    // Prune entries whose socket is gone and whose identity isn't a
    // VERIFIED attestation: keeps the room record bounded under churn — an
    // unverified claim costs nothing to mint, so claim-then-leave loops
    // must not accrete storage toward the DO's per-value cap. Verified
    // entries stay for the reclaim replay, a recent verify_at stays for an
    // in-flight platform round-trip, and bounded token-bearing entries for
    // seated jids stay so unverified (desktop/web) seated pilots can
    // authenticate a rejoin after closing their signaling socket (W-02).
    // A seated jid's own entry always stays: it is what ties the rest of
    // its chain to the seat. Between a host reclaim and the host's next
    // seats report the list is the one from before the reclaim, for this
    // prune only (it authorizes nobody).
    const prune_now = Date.now();
    const keep_tokens = new Set();
    const seat_list = this.r.seated_jids || this.r.seated_before;
    if (Array.isArray(seat_list)) {
      const seated = new Set(seat_list.map(String));
      const roots = this.roots_of(seat_list);
      const by_root = {};
      for (const k of Object.keys(this.r.jids).sort((a, b) => Number(b) - Number(a))) {
        const root = this.root_of(k);
        if (!roots.has(root)) continue;
        by_root[root] = (by_root[root] || 0) + 1;
        if (by_root[root] <= 4 || seated.has(k)) keep_tokens.add(k);
      }
    }
    if (!Array.isArray(this.r.seated_jids)) {
      for (const k of Object.keys(this.r.jids).sort((a, b) => Number(b) - Number(a)).slice(0, 8))
        keep_tokens.add(k);
    }
    for (const k of Object.keys(this.r.jids)) {
      const e = this.r.jids[k];
      if ((!e.identity || !e.identity.verified) && Number(k) !== jid &&
          !keep_tokens.has(k) && !this.joinerWsById(k) &&
          (!e.verify_at || prune_now - e.verify_at > 15000))
        delete this.r.jids[k];
    }
    await this.save();
    this.send_ice(ws, ice);
    this.safeSend(ws, { t: "joined", token: rejoin_token });
    const h = this.hostWs();
    // `rejoin` tells the host this knock flagged itself an authorized rejoin
    // (the client's auto-reconnect or its retry of a failed attempt) and so
    // was let past the host's free-seat count; a join without it is a fresh
    // one, which a host holding a rejoin attempt must not mistake for that
    // attempt's own pilot. Old builds ignore the field.
    if (h) this.safeSend(h, auth_rejoin
        ? { t: "peer", ev: "join", from: String(jid), rejoin: true }
        : { t: "peer", ev: "join", from: String(jid) });
    // Replay the legacy unaddressed offer slot — CONSUMED on delivery: the
    // SDP is single-use, so a second joiner must never receive the same
    // one. (Addressed offers are relay-only; a fresh jid can't have one.)
    if (this.r.offer) {
      const replay = { t: "offer", sdp: this.sdp_for(ws, this.r.offer) };
      if (this.r.offer_pv) replay.pv = this.r.offer_pv;
      this.safeSend(ws, replay);
      // Trickle: candidates the host gathered before this joiner arrived.
      // Stored raw; the privacy filter applies per receiving joiner.
      for (const c of this.r.host_cands) {
        const f = this.cand_frame_for(ws, c);
        if (f) this.safeSend(ws, f);
      }
      this.r.offer = null;
      this.r.offer_pv = null;
      this.r.host_cands = [];
      await this.save();
    }
    // Replay the host's attested identity ONLY. Joiner badges are not
    // fanned to other joiners yet: today's 2P clients apply identity
    // frames role-blind (the single attested_peer_ slot), so a replayed
    // joiner badge — including a rejoiner's OWN — would overwrite the
    // host's on their screen. B4's lobby roster adds the per-jid consumer
    // and the fan-out with it.
    this.replay_identity(ws, "host");
  }

  // ---- joiner lookups (3-4 player rooms) ---------------------------------
  // A seated Xbox player asks who the room's joiners are whenever its host
  // names one it has never heard described — someone taking a free seat
  // mid-game, or a joiner whose socket had closed before this player was
  // verified. An Xbox console checks its player's block list and privacy
  // settings against everyone it plays with (net_policy.h), and the
  // joiners' attestations outlive their sockets here (jids), so the answer
  // never depends on having been connected at the right moment. A lookup
  // socket pairs with nobody and is invisible to the room: the host is not
  // told about it, it is not a joiner (no offer, no capacity, no fan-out),
  // and its own identity is used only to decide what it may be told — an
  // Xbox user id goes only to a verified Xbox player, as in identity_frame,
  // and nothing at all to anyone else.
  async accept_look(ws) {
    const id = this.r.next_jid;
    this.r.next_jid = id + 1;
    this.state.acceptWebSocket(ws, ["look", "l:" + id]);
    this.id_entry("look", id);
    await this.save();
    this.safeSend(ws, { t: "lookready" });
  }

  lookIdOf(ws) {
    for (const tag of this.state.getTags(ws))
      if (tag.startsWith("l:")) return Number(tag.slice(2));
    return null;
  }

  async from_look(msg, id, ws) {
    if (id === null || !this.r.looks[id]) return;
    if (msg.t === "identity") { await this.attest_identity("look", msg, id); return; }
    if (msg.t === "lookup" && typeof msg.jids === "string" &&
        msg.jids.length <= 128) {
      const ent = this.r.looks[id];
      ent.want = msg.jids.split(",").filter((k) => /^[0-9]{1,9}$/.test(k))
                         .slice(0, MAX_LOOKUP_JIDS);
      // Answered once the asker's own attestation has landed (it decides
      // what the asker may hear); immediately when it already has.
      if (ent.identity) this.answer_lookup(id, ws);
      else await this.save();
    }
  }

  // Answers a lookup socket's pending request. A joiner whose description
  // may still change — no frame yet while its socket is open, or a
  // platform verify in flight, or an Xbox claim whose socket may yet
  // verify it — is listed `pending`, for the asker to ask again; everyone
  // else is settled, described by an identity frame when the worker has
  // one (an unverified claim dies with its socket: such a joiner is simply
  // not described).
  answer_lookup(id, ws = null) {
    const ent = this.r.looks[id];
    if (!ent || !ent.want) return;
    if (!ws) ws = this.state.getWebSockets("l:" + id).find(ws_open) || null;
    if (!ws) return;
    const want = ent.want;
    ent.want = null;
    const ok = is_xbox_verified(ent.identity);
    const done = [], pending = [];
    const now = Date.now();
    for (const k of want) {
      const e = ok ? this.r.jids[k] : null;
      if (!e) { done.push(k); continue; }
      const id_now = e.identity;
      const live = !!this.joinerWsById(k);
      const verifying = !!e.verify_at && now - e.verify_at < LOOK_VERIFY_WINDOW_MS;
      // A verify in flight keeps the joiner pending even once its socket
      // has closed (drop_joiner clears the claim, not the verify): the
      // attestation still lands in r.jids, and the asker has no socket to
      // hear it on later.
      const unsettled = !id_now ? live || verifying
          : !id_now.verified && (verifying || (live && id_now.platform === 6));
      if (unsettled) { pending.push(k); continue; }
      done.push(k);
      const f = this.identity_frame("joiner", k, ent.identity);
      if (f) this.safeSend(ws, f);
    }
    this.safeSend(ws, { t: "looked", jids: done.join(","),
                        pending: pending.join(","), ok });
  }

  async drop_look(ws) {
    const id = this.lookIdOf(ws);
    if (id === null || !this.r.looks[id]) return;
    delete this.r.looks[id];
    await this.save();
  }

  // ---- hibernation event handlers ----------------------------------------

  // Per-socket frame budget (see FRAME_LIMIT). Returns true when the
  // socket just blew its budget — it has been closed, drop the frame.
  over_budget(ws, bytes) {
    const now = Date.now();
    let b = frame_budget.get(ws);
    if (!b || now - b.start >= FRAME_WINDOW_MS) {
      b = { start: now, n: 0, bytes: 0 };
      frame_budget.set(ws, b);
    }
    b.n++;
    b.bytes += bytes;
    if (b.n <= FRAME_LIMIT && b.bytes <= FRAME_BYTES_LIMIT) return false;
    console.log(`frame budget exceeded (${b.n} frames, ${b.bytes} bytes) — closing`);
    try { ws.close(1008, "flood"); } catch (e) {}
    return true;
  }

  async webSocketMessage(ws, message) {
    const bytes = typeof message === "string"
        ? message.length : (message && message.byteLength) || 0;
    if (this.over_budget(ws, bytes)) return;
    if (typeof message !== "string") return;  // frames are JSON text
    // Bound the WHOLE frame before parsing it (F4): the field caps below
    // only ever looked at the fields they relay or store.
    if (message.length > MAX_FRAME_LEN) return;
    let msg;
    try { msg = JSON.parse(message); } catch (e) { return; }
    // A valid-JSON but non-object frame ("null", "5", "\"x\"") would make the
    // handlers read `.t` off a non-object — `null.t` throws. Only dispatch
    // real objects; everything else is an ill-formed frame, dropped.
    if (!msg || typeof msg !== "object") return;
    const tags = this.state.getTags(ws);
    if (tags.includes("host")) await this.from_host(msg);
    else if (tags.includes("joiner")) await this.from_joiner(msg, this.jidOf(ws), ws);
    else if (tags.includes("look")) await this.from_look(msg, this.lookIdOf(ws), ws);
  }

  async webSocketClose(ws) { await this.drop(ws); }
  async webSocketError(ws) { await this.drop(ws); }

  async drop(ws) {
    const tags = this.state.getTags(ws);
    if (tags.includes("host")) await this.drop_host(ws);
    else if (tags.includes("joiner")) await this.drop_joiner(ws);
    else if (tags.includes("look")) await this.drop_look(ws);
  }

  async from_host(msg) {
    // Deliberate host teardown (quit to menu, game over): the room dies
    // NOW — no reclaim grace, no joiners left waiting on a host that told
    // us it isn't coming back. Crashes send nothing, so grace still
    // covers real drops.
    if (msg.t === "close") { await this.expire("host-closed"); return; }
    if (msg.t === "identity") { await this.attest_identity("host", msg); return; }
    if (msg.t === "seats") {
      // Host-authoritative capacity (room_full): a non-negative integer
      // count of seats the host would still offer, plus optional comma-listed
      // seated jids (`jids`) so ?rejoin=1 only exempts confirmed pilots (W-02).
      if (Number.isInteger(msg.free) && msg.free >= 0) {
        const free = Math.min(msg.free, MAX_JOINERS);
        let next_jids = this.r.seated_jids === undefined ? null : this.r.seated_jids;
        if (typeof msg.jids === "string" && msg.jids.length <= 128) {
          next_jids = msg.jids === ""
              ? []
              : msg.jids.split(",").filter((s) => /^\d{1,9}$/.test(s)).slice(0, 16);
        }
        const same_jids = next_jids === this.r.seated_jids ||
            (Array.isArray(next_jids) && Array.isArray(this.r.seated_jids) &&
             next_jids.length === this.r.seated_jids.length &&
             next_jids.every((v, i) => v === this.r.seated_jids[i]));
        if (this.r.seats_free !== free || !same_jids) {
          this.r.seats_free = free;
          this.r.seated_jids = next_jids;
          if (next_jids) this.r.seated_before = null;
          await this.save();
        }
      }
      return;
    }
    // A well-formed addressed frame carries to:"<digits>" (PB-D5); anything
    // else is the legacy unaddressed form.
    const to = typeof msg.to === "string" && /^\d{1,6}$/.test(msg.to)
        ? Number(msg.to) : null;
    if (msg.t === "offer" && typeof msg.sdp === "string" &&
        msg.sdp.length <= MAX_SDP_LEN) {
      // Version stamp (pv): stored with the offer so the replay to a
      // late-arriving joiner carries it too — the game fails fast on a
      // mismatch before ICE. Old games send no pv.
      const pv = typeof msg.pv === "string" && msg.pv.length <= 8 ? msg.pv : null;
      // Forward a frame REBUILT from the allowlisted fields, never the
      // parsed object: anything else the host put in the frame (any size
      // up to the frame cap) used to ride through to the joiner verbatim.
      const fwd = { t: "offer", sdp: msg.sdp };
      if (pv) fwd.pv = pv;
      // Privacy filter per receiving joiner (relay_private); the stored
      // legacy slot keeps the raw SDP and is filtered at replay.
      const fwd_for = (j) => ({ ...fwd, sdp: this.sdp_for(j, msg.sdp) });
      if (to !== null) {
        // Addressed (per-jid) offer: relay-only. A jid's socket is
        // connected for its whole life (the host can only learn a jid
        // from its join event), so a disconnected target means the jid
        // departed — the offer is stale by definition and storing it
        // would only grow the room record (a host re-offers to the
        // REPLACEMENT jid on its join event).
        const j = this.joinerWsById(to);
        if (j) this.safeSend(j, fwd_for(j));
      } else {
        // Legacy unaddressed offer (2P hosts): to the oldest connected
        // joiner NOW — consumed, not stored, since an SDP is single-use —
        // or stored for a one-shot replay to the next arrival.
        const j = this.oldestJoinerWs();
        if (j) {
          this.safeSend(j, fwd_for(j));
          if (this.r.offer) {
            this.r.offer = null;
            this.r.offer_pv = null;
            this.r.host_cands = [];
            await this.save();
          }
        } else {
          this.r.offer = msg.sdp;
          this.r.offer_pv = pv;
          this.r.host_cands = [];
          await this.save();
        }
      }
    }
    // Trickle ICE (M3-2b): relay candidates. Only BUFFER (persist) them
    // when the target isn't connected yet — the buffer exists solely to
    // replay to a joiner arriving mid-gather, so once it is present each
    // candidate is relayed live and persisting it is pure cost (it was
    // re-serializing the whole room record, offer SDP included, per
    // candidate). Candidates after the target arrives don't touch storage.
    if (msg.t === "cand" && typeof msg.cand === "string" &&
        msg.cand.length <= MAX_CAND_LEN) {
      const frame = { t: "cand", mid: mid_of(msg), cand: msg.cand };
      if (to !== null) {
        // Relay-only, like the addressed offer above.
        const j = this.joinerWsById(to);
        const f = j && this.cand_frame_for(j, frame);
        if (f) this.safeSend(j, f);
      } else {
        const j = this.oldestJoinerWs();
        if (j) {
          const f = this.cand_frame_for(j, frame);
          if (f) this.safeSend(j, f);
        } else if (this.r.host_cands.length < MAX_CANDS) {
          this.r.host_cands.push(frame);
          await this.save();
        }
      }
    }
  }

  async from_joiner(msg, jid, ws = null) {
    if (msg.t === "identity") {
      // jid null = a pre-multi-join socket surviving the deploy; its
      // announce would key the map under "null" — skip (the badge falls
      // to the role label for that bounded transition window).
      if (jid !== null) await this.attest_identity("joiner", msg, jid);
      return;
    }
    // Joiner frames are stamped {from: jid} for the host (PB-D5) — the
    // joiner itself never learns its jid; the worker derives it from the
    // socket's tag, so old joiners need no change. A null jid (pre-deploy
    // socket) forwards unstamped, exactly the old frames.
    if (msg.t === "answer" && typeof msg.sdp === "string" &&
        msg.sdp.length <= MAX_SDP_LEN) {
      const h = this.hostWs();
      if (h) {
        // Rebuilt from the allowlisted fields, like the host's offer (F4).
        const fwd = { t: "answer", sdp: this.sdp_for(ws, msg.sdp) };
        if (typeof msg.pv === "string" && msg.pv.length <= 8) fwd.pv = msg.pv;
        if (jid !== null) fwd.from = String(jid);
        this.safeSend(h, fwd);
      }
    }
    if (msg.t === "cand" && typeof msg.cand === "string" &&
        msg.cand.length <= MAX_CAND_LEN) {
      // No buffering: the host is connected whenever a joiner exists (or
      // in grace, when its dead transport couldn't use them anyway).
      const h = this.hostWs();
      if (h) {
        const frame = { t: "cand", mid: mid_of(msg), cand: msg.cand };
        if (jid !== null) frame.from = String(jid);
        const f = this.cand_frame_for(ws, frame);
        if (f) this.safeSend(h, f);
      }
    }
  }

  // Host socket gone: start the reclaim grace window instead of killing
  // the room. Idempotent — webSocketError then webSocketClose may both fire.
  async drop_host(ws) {
    if (this.r.host_lost_at && !this.hostWs()) return;   // already in grace
    // Superseded only by an OPEN replacement. A reclaim leaves the old
    // socket registered in CLOSING for a beat; if the NEW host drops
    // inside that beat, the closing old one must not read as "someone
    // else holds the room" — that skipped the grace stamp, so the next
    // reclaim found no grace and expired the room on the rightful token
    // (review of PR #527, round 2).
    if (this.state.getWebSockets("host").some((w) => w !== ws && ws_open(w)))
      return; // superseded
    // Every stored offer belonged to the dead socket's transports.
    this.r.offer = null;
    this.r.offer_pv = null;
    this.r.host_cands = [];
    this.r.offers = {};
    this.r.host_lost_at = Date.now();
    // Invalidate any host verify still in flight (see attest_identity's
    // epoch check). Reclaim requires the token, so the occupant can't
    // actually change accounts — but the reclaimed socket re-announces and
    // re-attests anyway, so discarding a cross-flap verify costs nothing.
    this.r.host_id_epoch = (this.r.host_id_epoch || 0) + 1;
    await this.save();
    await this.state.storage.setAlarm(this.r.host_lost_at + HOST_GRACE_MS);
    for (const j of this.joinerWss())
      this.safeSend(j, { t: "peer", ev: "host-lost" });
  }

  async drop_joiner(ws) {
    const jid = this.jidOf(ws);
    if (jid === null) {
      // A socket accepted by the PRE-multi-join worker (no jid tag, alive
      // across the deploy): give it the old drop semantics — clear the
      // legacy offer slot when it was the last joiner and tell the host,
      // unstamped, so the lobby's re-offer flow still runs.
      if (this.joinerWss().length === 0) {
        this.r.offer = null;
        this.r.offer_pv = null;
        this.r.host_cands = [];
        await this.save();
      }
      const h0 = this.hostWs();
      if (h0) this.safeSend(h0, { t: "peer", ev: "leave" });
      return;
    }
    // Superseded: another socket already carries THIS jid's tag (jids are
    // never reused, so this can only be error-then-close double delivery).
    if (this.state.getWebSockets("j:" + jid).some((w) => w !== ws)) return;
    // The legacy offer slot is cleared when this was the only joiner — the
    // 2P flow this room may be serving; the host re-offers on peer-leave
    // (lobby) or its rejoin flow (game). Addressed offers are relay-only,
    // so there is no per-jid buffer to clear.
    if (this.joinerWss().length === 0) {
      this.r.offer = null;
      this.r.offer_pv = null;
      this.r.host_cands = [];
    }
    // Bump the jid's epoch: invalidates any verify still in flight enough
    // for attest_identity to notice the departure (the late path may still
    // attest it to this jid — never to a replacement, since jids are not
    // reused). An UNVERIFIED identity dies with the socket (a claim is
    // free to mint, so keeping it would let claim-then-leave churn grow
    // the room record without bound); verified ones stay for the host
    // reclaim replay.
    const ent = this.r.jids[jid];
    if (ent) {
      ent.epoch = (ent.epoch || 0) + 1;
      if (ent.identity && !ent.identity.verified) ent.identity = null;
    }
    await this.save();
    const h = this.hostWs();
    if (h) this.safeSend(h, { t: "peer", ev: "leave", from: String(jid) });
  }

  // Close all sockets and reset room state. A host-close leaves a "closed"
  // tombstone so a rejoiner learns the host left (until the cleanup alarm
  // frees the code); other expiries reset to a plain dead room.
  async expire(reason) {
    const bye = JSON.stringify({ t: "err", reason: reason || "expired" });
    for (const ws of this.state.getWebSockets()) {
      try { ws.send(bye); ws.close(1000); } catch (e) {}
    }
    this.r = { offer: null, offer_pv: null, host_cands: [],
               host_token: null, host_lost_at: 0, created: 0,
               closed: reason === "host-closed", host_identity: null,
               next_jid: 1, jids: {}, looks: {} };
    await this.save();
    await this.state.storage.setAlarm(Date.now() + HOST_GRACE_MS);
  }

  // Storage-alarm backstop: proactively free abandoned rooms (grace/TTL
  // elapsed, or a host-closed tombstone past its window) so their DO
  // storage doesn't linger. Lazy expiry in fetch() covers correctness;
  // this is just cleanup, and re-arms while the room is still live.
  //
  // Deadlines are evaluated in this order (Workers review 2026-09-08, F3):
  // TTL first — a LIVE host past ROOM_TTL_MS used to count as alive, so the
  // alarm re-armed itself at created + TTL, a time already in the past,
  // which fires again immediately: a hot loop for as long as the socket
  // stayed up, spending Durable Object invocations against the free plan's
  // daily budget with no HTTP request ever arriving to run fetch()'s lazy
  // expiry. Then grace, then the earliest FUTURE deadline. The boundary is
  // `now >= deadline` everywhere (in_grace, fetch, here).
  async alarm() {
    const now = Date.now();
    const ttl_at = this.r.created ? this.r.created + ROOM_TTL_MS : 0;
    const expired = ttl_at && now >= ttl_at;
    if (!expired && this.hostWs()) {
      // Live room: wake again at its TTL (never a past time — a room with
      // no creation stamp gets a full TTL from now).
      await this.state.storage.setAlarm(ttl_at || now + ROOM_TTL_MS);
      return;
    }
    if (!expired && this.in_grace(now)) {
      const grace_at = this.r.host_lost_at + HOST_GRACE_MS;
      await this.state.storage.setAlarm(
          ttl_at ? Math.min(grace_at, ttl_at) : grace_at);
      return;
    }
    for (const ws of this.state.getWebSockets()) {
      try { ws.send(JSON.stringify({ t: "err", reason: "expired" })); ws.close(1000); } catch (e) {}
    }
    this.r = { offer: null, offer_pv: null, host_cands: [],
               host_token: null, host_lost_at: 0, created: 0, closed: false,
               host_identity: null, next_jid: 1, jids: {}, looks: {} };
    await this.state.storage.deleteAll();
  }
}
