# Security Review: Cloudflare Workers & Network Architecture (2026-12-18)

**Primary Scope:** `signal/` & `board/` Cloudflare Workers, Durable Objects (`Room`, `Session`, `Limiter`), shared platform identity verifiers (`steam_verify.js`, `play_games_verify.js`, `game_center_verify.js`, `xbox_verify.js`), D1/R2 storage flows, and worker CI/CD pipelines.  
**Secondary Scope:** End-to-end network architecture (`net_*`, `libdatachannel`/`libjuice` patches, TLS trust bundle, `ro=1` IP privacy, LAN discovery, binary wire protocol, and `/join` + `/leaderboard` web frontends).

---

## Executive Overview & Existing Posture

Prior internal reviews (`2026-08-04` and `2026-09-08`) left the online services in strong baseline shape:

- **Durable Rate-Limiting & Input-Gate Safety:** Both workers collapse IPv6 to `/64` in `rate_key()`, persist `Limiter` windows across DO evictions, fail closed on `submit` and `verify` budgets in `board`, and guard async identity verification in `signal` with room generation tokens (`host_token`) and per-`jid` epochs.
- **Immutable Per-Upload R2 Keys & Transactional Revisions:** `board` prevents race overwrites via `season/run_id-<nonce>.nrp` keys, transactional `meta.rev` bumps in `db.batch()`, single-flight snapshot rebuilds with failure backoff, and `UNIQUE(season, players, platform_key)` enforcement.
- **Fail-Closed Native TLS & Hardened Deserialization:** Native WebSockets materialize an embedded CA bundle atomically (`net_tls.cpp`) and refuse unverified fallback on Windows; snapshot/replay deserializers bound container counts before allocation (`read_count`) and screen floats against `NaN`/`Inf` and grid-DoS ranges (`net_state_sane`).
- **XSS-Safe Web Leaderboard Rendering:** `leaderboard.js` uses `textContent` exclusively, strips Unicode bidi overrides and checkmark spoof glyphs, and caps row/name counts defensively.

The findings below cover surviving vulnerabilities and cross-layer edge cases between the Workers, CI/CD workflows, and client network stack.

```mermaid
flowchart LR
  subgraph Clients["Game Clients & Web Site"]
    Native["Native Client (Steam / iOS / Android / Xbox)"]
    Web["Web Build & /join + /leaderboard Pages"]
    LAN["LAN UDP Beacon (42607) + TCP SDP Exchange"]
  end

  subgraph Edge["Cloudflare Free-Tier Account"]
    Sig["newtonia-signal Worker"]
    RoomDO["Room & Limiter DOs (Hibernated)"]
    Board["newtonia-board Worker"]
    SessDO["Session & Limiter DOs (setTimeout blocks hibernation)"]
    D1R2["D1 (scores, meta) + R2 (newtonia-replays)"]
    TURN["Cloudflare Calls TURN"]
  end

  subgraph IdP["Platform Backends"]
    Valve["Steam Partner Web API"]
    Google["Google OAuth + Play Games"]
    Apple["*.apple.com Cert Fetch (follows redirects)"]
    PlayFab["PlayFab Client/LoginWithXbox"]
  end

  Native <-->|"WSS (Pinned CA Bundle)"| Sig
  Native <-->|"WSS (Pinned CA Bundle)"| Board
  Web <-->|"WSS / HTTPS CORS"| Sig
  Web -->|"GET /site & /replay"| Board
  Native <-->|"DTLS / SCTP (Direct or TURN)"| TURN
  Native <-->|"Cleartext UDP + TCP"| LAN
  Sig --> RoomDO
  Sig --> TURN
  Board --> SessDO
  Board --> D1R2
  RoomDO --> Valve
  RoomDO --> Google
  RoomDO --> Apple
  RoomDO --> PlayFab
  SessDO --> Valve
  SessDO --> Google
  SessDO --> Apple
  SessDO --> PlayFab
```

---

## Summary of Findings

| ID | Scope | Severity | Title | Primary Location |
| :--- | :--- | :--- | :--- | :--- |
| **W-01** | Workers (`signal` + `board`) | **High** | Game Center Verifier Trusts All `*.apple.com` & Follows HTTP Redirects (Attestation Forgery, Sybil Leaderboard Stuffing & DO OOM) | [signal/src/game_center_verify.js](signal/src/game_center_verify.js#L135-L205) |
| **W-02** | Worker (`signal`) + Host | **High** | Unauthenticated `?rejoin=1` Exemption + Host Fast-Loss-Detect Allows Remote Kick/Hijack of Live 2P Co-op Sessions | [signal/src/worker.js](signal/src/worker.js#L789-L793), [glgame.cpp](glgame.cpp#L3894-L3908) |
| **W-03** | Worker (`board`) | **Medium-High** | `Session` DO `setTimeout` Defeats WebSocket Hibernation, Enabling Account-Wide Free-Tier DO Quota Exhaustion | [board/src/worker.js](board/src/worker.js#L1075-L1080) |
| **N-01** | Network (`signal` + ICE) | **Medium-High** | Asymmetric `relay_private` (`ro=1`) Enforcement Leaks Counterpart IP via Forged `typ relay` Candidate | [signal/src/worker.js](signal/src/worker.js#L625-L658), [net_transport_rtc.cpp](net_transport_rtc.cpp#L501-L517) |
| **W-04** | Worker CI/CD | **Medium** | GitHub Actions Shell Injection via Untyped `inputs.target` & Unpinned `npx wrangler@4` with Prod Token | [.github/workflows/deploy-signal.yml](.github/workflows/deploy-signal.yml#L148-L158), [.github/workflows/deploy-board.yml](.github/workflows/deploy-board.yml#L158-L168) |
| **W-05** | Worker (`signal`) | **Medium** | Missing `is_dev_host` Loopback Guard on `FAKE_VERIFY`, `FAKE_TURN`, and `RATE_*_LIMIT` | [signal/src/worker.js](signal/src/worker.js#L965-L978) |
| **W-06** | Worker (`signal`) | **Medium** | Shared-Hosting Origin Allowlist (`.itch.zone`, `.hwcdn.net`) Enables Browser TURN Credential Harvesting | [signal/src/worker.js](signal/src/worker.js#L176-L214) |
| **N-02** | Network (`/join` Web) | **Medium** | Unvalidated `?code=` on `/join` Allows `steam://run` CLI Argument Injection & Banner Spoofing | [web/site/join/index.html](web/site/join/index.html#L103-L179) |
| **N-03** | Network (`NetLan`) | **Medium** | Automatic LAN Broadcast/TCP SDP Exposure During Online Hosting & POSIX `FD_SETSIZE` Stack Overflow | [net_lan.cpp](net_lan.cpp#L355-L641) |
| **W-07** | Worker (`board`) | **Low-Medium** | Pipelined `{t:"submit"}` Race on `this.upload` / `qualify_identity_` & 64 MB Peak Upload Copy | [board/src/worker.js](board/src/worker.js#L1240-L1308) |
| **W-08** | Workers (`signal` + `board`) | **Low** | Xbox `RETAIL` Sandbox Unchecked, Reclaim `token` in Logged URL Query String, Unsalted D1 `platform_key` | [signal/src/xbox_verify.js](signal/src/xbox_verify.js#L57-L83), [board/src/worker.js](board/src/worker.js#L325-L330) |
| **N-04** | Network (Client/Web) | **Low** | 32-Bit `pos + n > size` Wraparound Pattern in `Reader::has` / `MemStream::read` & `?signal=` Web Override | [net_protocol.h](net_protocol.h#L609-L612), [net_signal_web.cpp](net_signal_web.cpp#L18-L31) |
| **N-05** | Architecture (`board` + P2P) | **Informational** | Client-Authoritative `.nrp` Header Scores & `bullet_id = 0` Hit Claims (Pre-L5 Mitigation Options) | [board/src/validate.js](board/src/validate.js#L150-L206), [glgame.cpp](glgame.cpp#L3003-L3060) |

---

## Part 1: Primary Review — Newtonia Workers (`signal/` & `board/`)

### [HIGH] W-01: Game Center Verifier Trusts All `*.apple.com` & Follows HTTP Redirects

**Locations:**
- [signal/src/game_center_verify.js](signal/src/game_center_verify.js#L88-L102) (`extractSPKI`)
- [signal/src/game_center_verify.js](signal/src/game_center_verify.js#L135-L137) (`is_apple_host`)
- [signal/src/game_center_verify.js](signal/src/game_center_verify.js#L193-L205) (`verifyGameCenterCred` cert fetch)
- [board/src/worker.js](board/src/worker.js#L302-L306) (`verify_identity` iOS admission)

**Technical Analysis:**
`verifyGameCenterCred` slices out the raw `SubjectPublicKeyInfo` ASN.1 sequence via `extractSPKI(der)` without X.509 CA-chain verification, relying instead on TLS to `publicKeyURL` (`pk`). That design is sound *only* if the fetch is strictly confined to Apple's static Game Center certificate host. Currently:

1. **Broad `*.apple.com` Allowlist + HTTP Redirect Following:** `is_apple_host` accepts `apple.com` and *every* subdomain `*.apple.com` (rather than `*.gc.apple.com`), and `fetcher(url.toString())` uses the Fetch API's default `redirect: "follow"`. If any marketing, support, or link-redirect endpoint anywhere on `*.apple.com` issues an open `302` redirect to an external URL, `new URL(pk)` passes `is_apple_host`, `fetch()` follows the redirect to an attacker-controlled server, and an attacker's self-signed DER certificate verifies arbitrary synthetic `teamPlayerID`s (`gc:<id>`).
2. **Unbounded `resp.arrayBuffer()` Isolate OOM:** `await resp.arrayBuffer()` buffers the entire HTTP response before `extractSPKI()` inspects it. Because `*.apple.com` includes large-asset download hosts (e.g., `swcdn.apple.com`, `events-delivery.apple.com`), supplying a `pk` pointing to a >128 MB Apple asset exhausts the Worker/Durable Object 128 MB memory limit, crashing the `Room` or `Session` DO.

> [!CAUTION]
> On `newtonia-board`, platform attestation is the sole anti-Sybil barrier (`scores_player_uk`), and iOS submissions store the caller's **unverified** `claimed` display name (`verified: false`). Forging `verifyGameCenterCred` lets an attacker mint unlimited distinct `gc:<id>` accounts with arbitrary display names and fill all `KEEP_N = 100` slots, causing the nightly retention cron to permanently delete legitimate players' R2 replay blobs.

**Agreed Pragmatic Remediation (No X.509 Chain Parser Needed):**
Once the fetch cannot leave Apple's Game Center key bucket, `workerd`'s own TLS verification proves authenticity (avoiding brittle ASN.1 CA-chain parsing and preserving `fakeCert` in `signal/test/game_center_verify_test.mjs`):
1. Narrow `is_apple_host` from `*.apple.com` to `host.endsWith(".gc.apple.com")` (covering `static.gc.apple.com` and `sandbox.gc.apple.com`).
2. Pass `{ redirect: "error" }` to `fetcher(url.toString(), { redirect: "error" })` so `fetch()` never follows redirects.
3. Reject oversized responses (`Number(resp.headers?.get?.("content-length")) > 16384` and `der.byteLength > 16384`; real Apple GC certs are ~1.5 KB).

---

### [HIGH] W-02: Unauthenticated `?rejoin=1` Exemption + Host Fast-Loss-Detect Enables Live 2P Session Kick & Seat Hijack

**Locations:**
- [signal/src/worker.js](signal/src/worker.js#L518-L535) (`/ws?role=join&rejoin=1`)
- [signal/src/worker.js](signal/src/worker.js#L789-L793) (`Room.room_full`)
- [glgame.cpp](glgame.cpp#L3894-L3908) (`GLGame::net_host_signal_maintain`)

**Technical Analysis:**
Once a joiner's WebRTC DataChannels open, the joiner closes its signaling WebSocket (`this.joinerWss().length` drops to `0`), while the host keeps its signaling socket open and sends `{t:"seats", free: 0}` so `Room.room_full(false)` blocks newcomers. However:
1. `rejoin` (`?rejoin=1`) is an **unauthenticated query parameter** trusted directly from the caller: `if (rejoin) return false;` in `Room.room_full(rejoin)` and `join_should_mint(st, is_rejoin)` (which also mints 4-hour TURN credentials).
2. When any unauthenticated caller connects to `/ws?role=join&code=ABCDE&rejoin=1` during a healthy 2-player game (`net_peers_.size() == 1`), `Room.accept_joiner` forwards `{t:"peer", ev:"join", from: jid, rejoin: true}` to the host.
3. In `GLGame::net_host_signal_maintain` ([glgame.cpp](glgame.cpp#L3905-L3908)):
   ```cpp
   NET_LOG("net: peer rejoined the room - fast loss detect\n");
   net_drop_session();
   net_peer_make().lost = true;
   return;
   ```
   The host **immediately tears down the live WebRTC transport** of the legitimately connected Player 2, pauses/parks their ship, and sends a fresh WebRTC offer to the attacker's socket. Under the default `Preferences::allow_anonymous == true`, the attacker completes the handshake and takes over Seat 2; even if refused at admission, any stranger who sees a shared `/join?code=ABCDE` link (e.g., on Discord or a stream) or guesses a 5-letter code can kick Player 2 repeatedly or hold `MAX_JOINERS = 3` open WebSockets to permanently block legitimate rejoins.

```mermaid
sequenceDiagram
  participant P2 as Legitimate Player 2
  participant Host as Host (2P Game Live)
  participant Sig as signal Worker (Room DO)
  participant Att as Unauthenticated Caller

  Note over P2,Host: Healthy WebRTC P2P game in progress (seats_free = 0)
  Att->>Sig: GET /ws?role=join&code=ABCDE&rejoin=1
  Note over Sig: room_full(rejoin=true) bypasses seats_free == 0 & mints TURN
  Sig-->>Host: {t:"peer", ev:"join", from:"2", rejoin:true}
  Note over Host: net_host_signal_maintain() sees PeerJoin (net_peers_.size()==1)
  Host->>P2: net_drop_session() severs live WebRTC session!
  Host->>Sig: {t:"offer", sdp:"...", to:"2"}
  Sig-->>Att: {t:"offer", sdp:"..."}
```

**Recommended Remediation:**
1. **Authenticate Rejoins with a Room/Seat Rejoin Token:** Have `Room` mint a random `rejoin_token` (e.g., delivered on `{t:"joined", rejoin_token}` or shared over the authenticated WebRTC handshake) and require it before `Room.room_full` and `join_should_mint` grant the rejoin exemption.
2. **Guard Host Fast-Loss-Detect on Live Input Freshness:** In `GLGame::net_host_signal_maintain`, do not call `net_drop_session()` on `PeerJoin` while the seated peer's WebRTC transport is actively delivering `MSG_INPUT` frames (e.g., `current_time - net_peers_[0]->last_input_time < 750`).

---

### [MEDIUM-HIGH] W-03: `board` `Session` DO `setTimeout` Defeats WebSocket Hibernation (Shared Free-Tier Quota Exhaustion)

**Locations:**
- [board/src/worker.js](board/src/worker.js#L108-L114) (`CONN_IDLE_MS` comment)
- [board/src/worker.js](board/src/worker.js#L753-L756) (`env.SESSIONS.newUniqueId()`)
- [board/src/worker.js](board/src/worker.js#L1075-L1080) (`Session.arm_idle`)

**Technical Analysis:**
`newtonia-board` and `newtonia-signal` share a single Cloudflare Free-plan account. While `signal`'s `Room` DO uses `state.storage.setAlarm()` so idle sockets hibernate at zero duration cost, `board`'s per-connection `Session` DO calls `setTimeout(..., 10 * 60 * 1000)` in `arm_idle()`. In `workerd`, an active JavaScript timer pins the Durable Object in memory and prevents WebSocket Hibernation completely. Because each `/board` upgrade spawns a unique `Session` DO (`LIMITS.conn` allows 60 connections / 10 min / IP), a handful of IPs opening idle `/board` sockets (and sending a 2-byte frame every 9 minutes) will continuously pin hundreds of resident DOs, exhausting the Free tier's account-wide DO GB-second duration quota and causing Cloudflare to reject `Room` and `Limiter` DO invocations for **live multiplayer signaling** as well.

**Recommended Remediation:**
`Session` already persists its per-socket counters via `ws.serializeAttachment()` (`hydrate()` / `persist()`). Replace `this.idle_timer = setTimeout(...)` with `await this.state.storage.setAlarm(Date.now() + CONN_IDLE_MS)` and implement `async alarm()` on `Session` to close any remaining open sockets (`this.state.getWebSockets()`). Lowering `CONN_IDLE_MS` from 10 minutes to ~2 minutes further bounds exposure.

---

### [MEDIUM] W-04: GitHub Actions Shell Injection & Supply-Chain Exposure in Worker Deploy Workflows

**Locations:**
- [.github/workflows/deploy-signal.yml](.github/workflows/deploy-signal.yml#L35-L41) and [.github/workflows/deploy-signal.yml](.github/workflows/deploy-signal.yml#L148-L158)
- [.github/workflows/deploy-board.yml](.github/workflows/deploy-board.yml#L44-L50) and [.github/workflows/deploy-board.yml](.github/workflows/deploy-board.yml#L158-L168)
- [board/scripts/ensure-resources.sh](board/scripts/ensure-resources.sh#L26)

**Technical Analysis:**
1. **Expression Injection in `run:`:** Both workflows declare `workflow_dispatch.inputs.target` without `type: choice` (defaulting to a free-form string) and expand `TARGET="${{ github.event.inputs.target }}"` directly into the bash script before `case` runs. Any actor or automation token with `actions: write` can inject shell commands in the `deploy` job and exfiltrate `CLOUDFLARE_API_TOKEN`.
2. **Unpinned `npx wrangler@4` & Shared Prod/Beta Token Scope:** Every push to `master` touching `signal/**` or `board/**` runs `npx --yes wrangler@4` without a lockfile while holding the single `CLOUDFLARE_API_TOKEN` scoped to edit **production** Workers, **production** D1 (`newtonia-board`), **production** R2 (`newtonia-replays`), and the account Secrets Store. Neither workflow declares least-privilege `permissions: contents: read`.

**Recommended Remediation:**
- Declare `type: choice` with `options: [beta, production]` on `inputs.target`, and pass it via step `env:` (`INPUT_TARGET: ${{ inputs.target }}`) rather than inline `${{ ... }}` interpolation.
- Add `permissions: contents: read` at the top of both workflow files.
- Pin `wrangler` with a `package-lock.json` (`npm ci` before exposing Cloudflare secrets), and consider separating `production` behind a protected GitHub `environment: production` token.

---

### [MEDIUM] W-05: Missing `is_dev_host` Loopback Guard on `FAKE_VERIFY`, `FAKE_TURN`, and `RATE_*_LIMIT` in `signal`

**Locations:**
- [signal/src/worker.js](signal/src/worker.js#L356-L358) (`FAKE_TURN`)
- [signal/src/worker.js](signal/src/worker.js#L583-L584) (`RATE_HOST_LIMIT` / `RATE_JOIN_LIMIT`)
- [signal/src/worker.js](signal/src/worker.js#L965-L978) (`FAKE_VERIFY`)

**Technical Analysis:**
In `board/src/worker.js` (`LEADERBOARD.md` S6), `FAKE_VERIFY` and rate-limit overrides require `is_dev_host(url.hostname)` (`localhost` / `127.0.0.1` / `::1`) as a second condition so a stray Cloudflare dashboard variable can never disable attestation on the public edge. `signal/src/worker.js` lacks `is_dev_host`: if `FAKE_VERIFY="1"` is ever set on `newtonia-signal` (or `newtonia-signal-beta`), any caller can spoof `platform: 6, verified: true` (unlocking `role=look` and receiving raw `xuid`s of real Xbox players in the room) as well as spoof Steam/Play Games identities and bypass `allow_anonymous = false`.

**Recommended Remediation:**
Port `is_dev_host(url.hostname)` from `board/src/worker.js` into `signal/src/worker.js` and require `dev === true` before honoring `FAKE_VERIFY`, `FAKE_TURN`, `RATE_HOST_LIMIT`, or `RATE_JOIN_LIMIT`.

---

### [MEDIUM] W-06: Shared-Hosting Origin Allowlist (`.itch.zone`, `.hwcdn.net`) Permits Browser TURN Credential Harvesting

**Locations:**
- [signal/src/worker.js](signal/src/worker.js#L176-L183) (`DEFAULT_ALLOWED_ORIGINS`)
- [signal/src/worker.js](signal/src/worker.js#L204-L214) (`origin_allowed`)

**Technical Analysis:**
`DEFAULT_ALLOWED_ORIGINS` prevents third-party sites from opening `role=host` WebSockets in visitors' browsers and harvesting 4-hour Cloudflare Calls TURN credentials. However:
1. `.itch.zone` and `.hwcdn.net` are **multi-tenant shared origins** used by every HTML5 upload on itch.io (`html-classic.itch.zone`), while Newtonia's own itch.io netplay project (`newtonia-online`) is currently unpublished/parked ([web/site/join/index.html](web/site/join/index.html#L81-L89)). Any user on itch.io can publish a free HTML5 page that harvests Newtonia TURN credentials across visitors' residential IPs, bypassing per-IP `Limiter` caps and tripping the 900 GB monthly TURN circuit breaker (`turn_budget_ok`) for all legitimate players.
2. `origin_allowed` checks only `new URL(origin).hostname` for dot-prefixed entries, permitting `http://` origins as well as `https://`, and allows `.localhost` / `.127.0.0.1` unconditionally on production workers.

**Recommended Remediation:**
Remove `.itch.zone` and `.hwcdn.net` from `DEFAULT_ALLOWED_ORIGINS` while `newtonia-online` is unpublished (leaving `"https://newtonia.metonymous.com"`, and gating loopback origins on `is_dev_host(url.hostname)` or explicit `ALLOWED_ORIGINS` on beta). Require `parsed.protocol === "https:"` for non-loopback dot-prefixed entries.

---

### [LOW-MEDIUM] W-07: Pipelined `{t:"submit"}` Race in `board` `Session` DO & 64 MB Peak Buffer Duplication

**Locations:**
- [board/src/worker.js](board/src/worker.js#L1240-L1308) (`Session.on_json` `submit` and `submit-end`)

**Technical Analysis:**
- **Async Input-Gate Interleaving:** `Session.on_json` checks `if (this.upload) return this.fail(ws, "bad-frame");` at line 1241, then performs external `await`s (`within_limit` DO fetch and `verify_identity` IdP HTTP fetch) before reading/clearing `this.qualify_identity_` (line 1263) and assigning `this.upload = { ... }` (line 1294). Because DO input gates open across non-storage subrequests, two pipelined `{t:"submit"}` frames sent back-to-back (`CONN_MAX_SUBMITS = 2`) both see `this.upload === null`, can both read `this.qualify_identity_` if pipelined across `within_limit`, and race-overwrite `this.upload`.
- **Peak Memory Doubling:** At `submit-end` (line 1304), `const blob = new Uint8Array(up.size)` allocates up to 32 MB while `up.chunks` (32 MB) stays referenced in `up` for the entire `await this.finish_submit(...)` call (64 MB peak per upload).

**Recommended Remediation:**
Set a synchronous sentinel (`this.upload = { pending: true }`) and consume `this.qualify_identity_` *before* the first `await` in the `submit` handler (resetting `this.upload = null` on early error paths), and set `up.chunks.length = 0` immediately after copying into `blob`.

---

### [LOW] W-08: Xbox Sandbox Enforcement, Query-String Reclaim Tokens in Logs, and Unsalted D1 `platform_key`

**Locations:**
- [signal/src/xbox_verify.js](signal/src/xbox_verify.js#L57-L83)
- [signal/src/worker.js](signal/src/worker.js#L474-L490) and [signal/wrangler.toml](signal/wrangler.toml#L20-L22)
- [board/src/worker.js](board/src/worker.js#L325-L330)

**Technical Analysis & Remediations:**
1. **Xbox Sandbox Check:** `verifyXboxToken` parses `XboxUserSandbox` and logs it without enforcing `sandbox === "RETAIL"` on production (relying solely on PlayFab title configuration) and passes `CreateAccount: true` on every verify. Consider rejecting non-`RETAIL` sandboxes on production (`env.XBOX_ALLOW_SANDBOX !== "1"`).
2. **Host Reclaim Token in Logged URLs:** `connect_host_reclaim` sends `?role=host&code=ABCDE&token=<uuid>` in the query string while `[observability.logs] invocation_logs = true` is enabled in `signal/wrangler.toml`, recording live room-ownership tokens in Cloudflare Workers Observability URL logs. Consider moving reclaim tokens to an initial WebSocket frame or header.
3. **Unsalted `platform_key` in D1:** `board` hashes `steam:<steamid>` / `xbl:<xuid>` with plain `SHA-256` (`platform_key`), whereas `signal` salts `mint_ban_key` because the ~`2^33` SteamID space is offline-enumerable if D1 data ever leaks. Keying `platform_key` with an `HMAC-SHA256` pepper in Secrets Store (at a future season boundary or migration) closes that gap.

---

## Part 2: Secondary Review — End-to-End Network Architecture

### [MEDIUM-HIGH] N-01: Asymmetric `relay_private` (`ro=1`) Enforcement Leaks Counterpart Player's Real IP

**Locations:**
- [signal/src/worker.js](signal/src/worker.js#L33-L38) and [signal/src/worker.js](signal/src/worker.js#L625-L658) (`cand_is_relay`, `strip_direct_sdp`)
- [net_transport_rtc.cpp](net_transport_rtc.cpp#L501-L517) (`relay_policy`)
- [patches/libdatachannel-ws-ca-cert.patch](patches/libdatachannel-ws-ca-cert.patch#L92-L100) (`libjuice` `relay_only`)

**Technical Analysis:**
On a build compiled with `NEWTONIA_NET_RELAY_ONLY` (e.g., console builds with platform IP-privacy requirements), the local ICE agent enables `RTC_TRANSPORT_POLICY_RELAY` plus the custom `libjuice` `relay_only` patch so it never transmits STUN packets from its local sockets. That protects the `ro=1` console's own IP.

However, `signal/src/worker.js` documents `relay_private` as a **bidirectional** privacy guarantee (*"For a private pairing the worker strips direct addresses from what it relays BOTH ways... Neither player then learns the other's IP"*), yet:
1. **Forged `typ relay` Triggers Direct STUN Checks from the Non-`ro=1` Peer:** The non-`ro=1` peer (Steam/desktop/mobile/web) is never informed by the worker that the pairing is `relay_private`, so its ICE agent runs with `iceTransportPolicy = ALL`. A malicious peer connecting with `&ro=1` (or joining an `ro=1` host) can send a forged candidate `a=candidate:1 1 udp 2130706431 <ATTACKER_IP> 50000 typ relay raddr 0.0.0.0 rport 0`. `cand_is_relay()` checks only `/ typ ([a-z]+)/` (`"relay"`), relays `<ATTACKER_IP>:50000` to the non-`ro=1` peer, and the non-`ro=1` peer's ICE agent immediately sends direct UDP STUN Binding Requests from its home IP to `<ATTACKER_IP>:50000`.
2. **Incomplete SDP Line Scrubbing:** `strip_direct_sdp()` scrubs `a=candidate:`, `c=IN `, and `m=` port, but leaves `o=` (Origin `<unicast-address>`) and `a=rtcp:` lines untouched if any WebRTC stack populates an interface IP there.

**Recommended Remediation:**
1. If bidirectional privacy is desired, stamp `"ro": true` on `{t:"room"}` / `{t:"joined"}` / `{t:"offer"}` when `relay_private` is active so non-`ro=1` clients also invoke `transport->set_force_relay(true)` before creating the `PeerConnection` (otherwise, clarify the comment in `signal/src/worker.js` that `ro=1` guarantees one-way IP privacy for the `ro=1` build only).
2. In `strip_direct_sdp()`, also mask `o=` `<addrtype> <unicast-address>` (`IN IP4 0.0.0.0`) and `a=rtcp:` address tokens.

---

### [MEDIUM] N-02: Unvalidated `?code=` on `/join` Landing Page Enables `steam://run` CLI Argument Injection

**Locations:**
- [web/site/join/index.html](web/site/join/index.html#L103-L145) and [web/site/join/index.html](web/site/join/index.html#L178)
- [invites.cpp](invites.cpp#L49-L59)

**Technical Analysis:**
`web/site/join/index.html` reads `var code = (params.get("code") || "").trim();` without checking length or character set (`NET_ROOM_CODE_ALPHABET`), then:
- Renders arbitrary text of any length in the large hero `<div class="code">` on `https://newtonia.metonymous.com/join?code=...` (content/phishing spoofing on the trusted domain).
- Constructs `steamBtn.href = "steam://run/" + STORE.STEAM_APPID + "//+connect%20" + encodeURIComponent(code);`. Because Steamworks is configured with a promptless `+connect` launch option, Steam URL-decodes the argument string and splits on whitespace into `argv` when launching the native executable. A crafted URL such as `?code=ABCDE%20-display%20attacker:0` injects extra command-line flags (such as X11/GLUT/SDL flags parsed before `Invites::capture_launch`) when the user clicks **Join on Steam**.

**Recommended Remediation:**
Normalize and validate `code` against `CODE_ALPHABET` at the top of `web/site/join/index.html` (and inside `Invites::parse_connect` + `web/main.ts`):
```javascript
var rawCode = (params.get("code") || "").trim().toUpperCase();
var code = /^[ABCDEGHJKLMNPQRTUVWXYZ2346789]{5}$/.test(rawCode) ? rawCode : "";
```
Treat any non-matching `?code=` identically to a missing code.

---

### [MEDIUM] N-03: Automatic LAN Broadcast/TCP Exposure During Online Hosting & POSIX `FD_SETSIZE` Stack Overflow

**Locations:**
- [net_lan.cpp](net_lan.cpp#L355-L394) (`Announce::start`)
- [net_lan.cpp](net_lan.cpp#L424-L473) (`Announce::update`)
- [net_lan.cpp](net_lan.cpp#L637-L641) (`Browse::update` `FD_SET` / `select`)

**Technical Analysis:**
1. **POSIX `FD_SETSIZE` Stack Buffer Overflow:** In `NetLan::Browse::update` ([net_lan.cpp](net_lan.cpp#L638-L640)):
   ```cpp
   fd_set wfds;
   FD_ZERO(&wfds);
   FD_SET(im.tcp, &wfds);
   int r = select((int)(im.tcp + 1), nullptr, &wfds, nullptr, &tv);
   ```
   While Winsock's `fd_set` is a handle array, POSIX (`Linux`, `macOS`, `Android`, `iOS`) implements `fd_set` as a fixed 1024-bit stack bitmask (`FD_SETSIZE = 1024`). If open file descriptors in the process push `im.tcp >= 1024`, `FD_SET(im.tcp, &wfds)` writes out-of-bounds on the stack.
2. **Automatic LAN Exposure on Untrusted Wi-Fi (`allow_anonymous == true` default):** Clicking **HOST** to play online automatically starts a 2 Hz UDP broadcast of the machine/device name (`"GLENNS PIXEL 7"`, `"GLENN-MBP"`) across every interface's broadcast address and binds an unauthenticated `0.0.0.0:<tcp_port>` TCP server that hands out the host's full non-trickle SDP (listing every local and VPN IPv4/IPv6 interface address) to whoever connects—allowing a bystander on public Wi-Fi to enumerate local IPs or race-connect into the game (which closes the online signaling room).

**Recommended Remediation:**
- Replace `select()` + `FD_SET` in `Browse::update` with `poll()` on POSIX and `WSAPoll()` on Windows.
- Consider gating LAN broadcasting behind an explicit lobby/options toggle when hosting online rooms.

---

### [LOW] N-04: 32-Bit `pos + n > size` Wraparound Pattern & Web `?signal=` URL Override

**Locations:**
- [net_protocol.h](net_protocol.h#L609-L612) (`Net::Reader::has`)
- [savegame.cpp](savegame.cpp#L50-L56) (`Save::MemStream::read`)
- [net_signal_web.cpp](net_signal_web.cpp#L18-L31) (`nwsig_url_override`)
- [net_transport_web.cpp](net_transport_web.cpp#L474-L530) (`nwtest_*` exports)

**Technical Analysis & Remediations:**
- **32-Bit Cursor Arithmetic:** Both `Net::Reader::has` (`if (pos + n > size)`) and `Save::MemStream::read` (`if (pos + size > buf.size())`) use addition-based bounds checks. Current callers pass `uint8_t` lengths, `sizeof(T)`, or `remaining()`, so no live exploit path exists today—but on 32-bit targets (`wasm32`, `armeabi-v7a`), passing any future `u32()` wire length `n > UINT32_MAX - pos` would wrap `pos + n` past zero and bypass the bounds check. Rewrite both using subtraction: `if (!ok || n > size - pos) { ok = false; return false; }` and `if (size > buf.size() - pos) return false;`.
- **Web `?signal=` Override & `nwtest_*` Exports:** Although public free web builds define `NEWTONIA_NET_DISABLED`, any netplay-enabled web build (`newtonia-online`) honors `?signal=wss://attacker.example/ws` from the page query string (`nwsig_url_override`), allowing a crafted link to redirect signaling and `iceServers` config to an attacker WebSocket. Gate `?signal=` on loopback hostnames (`localhost` / `127.0.0.1`), and compile `nwtest_*` `EMSCRIPTEN_KEEPALIVE` exports only in test builds.

---

### [INFORMATIONAL / ARCHITECTURAL] N-05: Client-Authoritative Scores & Co-op Hit Claims (Interim Pre-L5 Hardening)

**Locations:**
- [board/src/validate.js](board/src/validate.js#L150-L206) (`shape_note`, `validate_submission`)
- [glgame.cpp](glgame.cpp#L3003-L3060) and [net_protocol.h](net_protocol.h#L126-L190)

**Architectural Notes:**
- **Leaderboard Score Integrity:** As documented in `LEADERBOARD.md` (with deterministic input-log proof deferred to milestone L5), `board` trusts the `.nrp` header's `final_score` once platform attestation succeeds. Fixing **W-01** restores the "1 row per real platform account" invariant so a single malicious user cannot wipe out the top 100 board. Even before L5 lands, optional plausibility bounds in `validate_submission()` (e.g., requiring `w.keyframes >= 1` or flagging extreme `score / duration_ms` outliers before demoting rank-100 R2 blobs) remain a low-cost lever if single-account hex-edited uploads ever appear.
- **Co-op P2P Claims:** `PROTO 12–22` intentionally delegates client ship pose (`MSG_INPUT`) and bullet/lance/shock hit claims (`MSG_HIT` / `MSG_HIT_SHIP`, including `bullet_id = 0` claims) to the client for zero-latency feel. Because `LEADERBOARD.md` stamps online co-op scores per individual pilot (`GLGame::replay_finish`), a modified client spamming `bullet_id = 0` hit claims inflates their *own* co-op score rather than forging a solo score under the host's account.

---

## Open Decisions Before Implementation

- [x] **W-01 (`game_center_verify.js`):** Pin `is_apple_host` to `*.gc.apple.com`, set `redirect: "error"` on `fetch()`, and bound cert size to 16 KB (skip X.509 chain verification).
- [ ] **W-02 (`?rejoin=1` & host fast-loss-detect):** Mint a worker `rejoin_token` on `{t:"joined"}` to authenticate `?rejoin=1` (no `PROTO_VERSION` bump) + suppress `net_host_signal_maintain` fast-loss teardown while `MSG_INPUT` is actively arriving?
- [ ] **N-01 (`ro=1` privacy scope):** Propagate `"ro": true` to the non-`ro=1` counterpart so both sides force `iceTransportPolicy = relay`, or treat `ro=1` as protecting only the `ro=1` console's IP (and update comments + scrub `o=`/`a=rtcp:` lines)?
- [ ] **N-03 (LAN discovery default):** Replace `select()`/`FD_SET` with `poll()`/`WSAPoll()` only, or also gate LAN broadcasting during online room hosting behind an explicit toggle?
