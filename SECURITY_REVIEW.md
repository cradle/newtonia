# Security Review: Cloudflare Workers & Network Architecture (2026-12-18)

**Reviewed Commit:** `8e4da5fe` (`master` base of PR #668; all line anchors below reference `8e4da5fe`)  
**Primary Scope:** `signal/` & `board/` Cloudflare Workers, Durable Objects (`Room`, `Session`, `Limiter`), shared platform identity verifiers (`steam_verify.js`, `play_games_verify.js`, `game_center_verify.js`, `xbox_verify.js`), D1/R2 storage flows, and worker CI/CD pipelines.  
**Secondary Scope:** End-to-end network architecture (`net_*`, `libdatachannel`/`libjuice` patches, TLS trust bundle, `ro=1` relay mode, LAN discovery, binary wire protocol, and `/join` + `/leaderboard` web frontends).

---

## Executive Overview & Existing Posture

Prior internal reviews (`2026-08-04` and `2026-09-08`) left the online services in strong baseline shape:

- **Durable Rate-Limiting & Input-Gate Safety:** Both workers collapse IPv6 to `/64` in `rate_key()`, persist `Limiter` windows across DO evictions, fail closed on `submit` and `verify` budgets in `board`, and guard async identity verification in `signal` with room generation tokens (`host_token`) and per-`jid` epochs.
- **Immutable Per-Upload R2 Keys & Transactional Revisions:** `board` prevents race overwrites via `season/run_id-<nonce>.nrp` keys, transactional `meta.rev` bumps in `db.batch()`, single-flight snapshot rebuilds with failure backoff, and `UNIQUE(season, players, platform_key)` enforcement.
- **Fail-Closed Native TLS & Hardened Deserialization:** Native WebSockets materialize an embedded CA bundle atomically (`net_tls.cpp`) and refuse unverified fallback on Windows; snapshot/replay deserializers bound container counts before allocation (`read_count`) and screen floats against `NaN`/`Inf` and grid-DoS ranges (`net_state_sane`).
- **XSS-Safe Web Leaderboard Rendering:** `leaderboard.js` uses `textContent` exclusively, strips Unicode bidi overrides and checkmark spoof glyphs, and caps row/name counts defensively.

---

## Findings & Implementation Order

Ordered by **deployment leverage and operational risk** (worker-only fixes ship in minutes; game-binary changes wait on multi-store releases):

| Order | ID | Ships As | Severity | Status | Title | Primary Location (`8e4da5fe`) |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **1** | **W-03** | Worker (`board`) | **High** | Open | `Session` DO `setTimeout` Prevents WebSocket Hibernation (~28 DO-hr/day Free-Tier Quota Shared with `signal`) | [board/src/worker.js](board/src/worker.js#L108-L114), [L1075-L1080](board/src/worker.js#L1075-L1080) |
| **2** | **W-01** | Worker (`signal` + `board`) | **High** *(conditional)* | Open | Game Center Verifier Trusts All `*.apple.com`, Follows Redirects & Buffers Unbounded Cert Body | [signal/src/game_center_verify.js](signal/src/game_center_verify.js#L135-L205) |
| **3** | **W-02** | Worker + Client release | **High** | Open | Unauthenticated `rejoin` Flag Skips `seats_free` Gate & Triggers Host Fast-Loss Session Drop in 2P Games | [signal/src/worker.js](signal/src/worker.js#L789-L793), [glgame.cpp](glgame.cpp#L3894-L3908) |
| **4** | **N-02** | Web site (`/join`) | **Medium** | Open | Unvalidated `?code=` on `/join` Allows Whitespace Argument Passing to `steam://run` & Banner Text Spoofing | [web/site/join/index.html](web/site/join/index.html#L103-L179) |
| **5a** | **W-06** | Worker (`signal`) | **Medium** | Open | Multi-Tenant `.itch.zone` / `.hwcdn.net` Entries in `DEFAULT_ALLOWED_ORIGINS` While `newtonia-online` Is Parked | [signal/src/worker.js](signal/src/worker.js#L176-L214) |
| **5b** | **W-05** | Worker (`signal`) | **Medium** | Open | Missing `is_dev_host` Loopback Guard on `FAKE_VERIFY`, `FAKE_TURN`, and `RATE_*_LIMIT` | [signal/src/worker.js](signal/src/worker.js#L965-L978) |
| **6** | **W-04** | CI workflows | **Medium** | Open | Unpinned `npx wrangler@4` Running with Production Token Scope (Plus `Low` `inputs.target` `env:` Hygiene) | [.github/workflows/deploy-signal.yml](.github/workflows/deploy-signal.yml#L148-L191), [.github/workflows/deploy-board.yml](.github/workflows/deploy-board.yml#L158-L214) |
| **Later** | **N-03** | Client (`net_lan.cpp`) | **Low** | Open | POSIX `FD_SET` / `select()` Without `FD_SETSIZE` Guard in `NetLan::Browse` (Swap to `poll()` on Next Touch) | [net_lan.cpp](net_lan.cpp#L637-L641) |
| **Later** | **W-07** | Worker (`board`) | **Low** | Open | Same-Caller Pipelined `{t:"submit"}` Overwrites `this.upload` & Retains 64 MB Peak Copy During `finish_submit` | [board/src/worker.js](board/src/worker.js#L1240-L1308) |
| **Later** | **W-08** | Workers (`signal` + `board`) | **Low** | Open | Production Xbox `RETAIL` Sandbox Check, Reclaim `token` in Logged URL Query, Unsalted D1 `platform_key` | [signal/src/xbox_verify.js](signal/src/xbox_verify.js#L57-L83), [board/src/worker.js](board/src/worker.js#L325-L330) |
| **Later** | **N-04** | Client / Web | **Low** | Open | 32-Bit `pos + n > size` Addition Pattern in `Reader::has` / `MemStream::read` & Non-Loopback `?signal=` Override | [net_protocol.h](net_protocol.h#L609-L612), [net_signal_web.cpp](net_signal_web.cpp#L18-L31) |
| **Doc** | **N-01** | Comment fix (`signal`) | **Low** | Open | `signal/src/worker.js` Header Overstates `ro=1` as Bidirectional Privacy | [signal/src/worker.js](signal/src/worker.js#L33-L38) |
| **Info** | **N-05** | Architecture | **Info** | Deferred (L5) | Client-Authoritative `.nrp` Header Scores & `bullet_id = 0` Co-op Hit Claims | [board/src/validate.js](board/src/validate.js#L150-L206), [glgame.cpp](glgame.cpp#L3003-L3060) |

---

## Part 1: Newtonia Workers (`board/` & `signal/`)

### [HIGH] W-03 (Order #1): `board` `Session` DO `setTimeout` Prevents WebSocket Hibernation

**Locations (`8e4da5fe`):**
- [board/src/worker.js](board/src/worker.js#L108-L114) (`CONN_IDLE_MS` note)
- [board/src/worker.js](board/src/worker.js#L753-L756) (`env.SESSIONS.newUniqueId()`)
- [board/src/worker.js](board/src/worker.js#L1075-L1080) (`Session.arm_idle`)

**Technical Analysis & Free-Tier Arithmetic:**
`newtonia-board` and `newtonia-signal` share one Cloudflare Free-plan account. While `signal`'s `Room` DO uses `state.storage.setAlarm()` so idle sockets hibernate at zero duration cost, `board`'s per-connection `Session` DO arms `setTimeout(..., 10 * 60 * 1000)` in `arm_idle()`. A pending JS timer keeps the DO resident in memory and prevents hibernation.

Cloudflare bills non-hibernating DOs at **128 MB (`0.128 GB-s` per wall-clock second)** against an account-wide Free-plan cap of **13,000 GB-s/day**:
- `13,000 / 0.128 ≈ 101,560` DO-seconds/day (**~28.2 DO-hours/day** across all DO classes on the account).
- One `/board` `Session` sitting until the 10-minute idle timeout consumes `600 × 0.128 = 76.8 GB-s` — so **~170 ordinary leaderboard sessions idling out** consume the entire day's allowance with no malicious traffic.
- Just **two** sockets held alive around the clock consume the daily cap and take down `newtonia-signal` rooms alongside `newtonia-board`.

**Remediation:**
`Session` already carries its per-socket counters via `ws.serializeAttachment()` (`hydrate()` / `persist()`, noted safe at line 108). Replace `this.idle_timer = setTimeout(...)` with `await this.state.storage.setAlarm(Date.now() + CONN_IDLE_MS)`, close remaining sockets in `Session.alarm()`, reduce `CONN_IDLE_MS` from 10 minutes to ~2 minutes, and check the Cloudflare dashboard's DO duration graph before and after deploy.

---

### [HIGH — Conditional] W-01 (Order #2): Game Center Verifier Host Scope, Redirect Policy & Stream Bound

**Locations (`8e4da5fe`):**
- [signal/src/game_center_verify.js](signal/src/game_center_verify.js#L88-L102) (`extractSPKI`)
- [signal/src/game_center_verify.js](signal/src/game_center_verify.js#L135-L137) (`is_apple_host`)
- [signal/src/game_center_verify.js](signal/src/game_center_verify.js#L193-L205) (`verifyGameCenterCred`)
- [board/src/worker.js](board/src/worker.js#L302-L306) (`verify_identity` iOS admission)

**Technical Analysis:**
`verifyGameCenterCred` extracts `SubjectPublicKeyInfo` directly via `extractSPKI(der)` without X.509 chain validation, relying on HTTPS to `publicKeyURL` (`pk`). Currently:
1. **Broad `*.apple.com` Scope + Default Redirect Following:** `is_apple_host` allows `apple.com` and any `*.apple.com` subdomain, and `fetcher(url.toString())` uses default `redirect: "follow"`. *Assuming* an open redirect exists anywhere across `*.apple.com` (assumed, not demonstrated), `fetch()` would follow it off-domain and accept a caller-supplied cert—undermining `board`'s one-row-per-account gate (`scores_player_uk`) with unverified `claimed` display names.
2. **Unbounded Body Buffering:** `await resp.arrayBuffer()` buffers the full response in memory before parsing. `*.apple.com` includes large-asset download hosts, and neither a `Content-Length` check (absent on chunked responses) nor a post-`arrayBuffer()` length check bounds peak memory.

**Agreed Remediation (No X.509 Chain Parser Needed):**
1. Narrow `is_apple_host` to `host.endsWith(".gc.apple.com")` and require `url.pathname.startsWith("/public-key/")`.
2. Pass `{ redirect: "error" }` to `fetcher()`.
3. Read `resp.body` through a stream reader (`resp.body.getReader()`) enforcing a hard **16 KB** byte ceiling before reassembly (real Apple GC certs are ~1.5 KB), falling back cleanly only for test mocks that supply `arrayBuffer()` without `body`.

---

### [HIGH] W-02 (Order #3): Unauthenticated `rejoin` Flag & Host Fast-Loss Teardown in 2P Sessions

**Locations (`8e4da5fe`):**
- [signal/src/worker.js](signal/src/worker.js#L518-L535) and [L789-L793](signal/src/worker.js#L789-L793) (`Room.room_full`)
- [glgame.cpp](glgame.cpp#L3894-L3908) (`GLGame::net_host_signal_maintain`)
- [net_lobby.cpp](net_lobby.cpp#L3026-L3044) (client `room-full` handling on auto-rejoin)

**Technical Analysis:**
Seated joiners drop their signaling socket once WebRTC connects, so a running game relies on `this.r.seats_free === 0` at the worker to refuse fresh joins. Two behaviors interact:
1. `glgame.cpp:3894` does not inspect `ev.rejoin`; at `net_peers_.size() == 1` (any 2-player online session), it treats *any* `PeerJoin` as instant client-loss detection and calls `net_drop_session()`. The worker's `seats_free === 0` check is the only barrier preventing an uninvited join from reaching that branch, and the unauthenticated `rejoin` query parameter skips `seats_free === 0` (and mints TURN).
2. Holding `MAX_JOINERS = 3` open joiner sockets on an active room also blocks the legitimate player from rejoining (`room-full`).

**Settled Remediation (Do Both — Requires Worker + Client Release):**
1. **Host Input-Freshness Guard:** In `GLGame::net_host_signal_maintain`, ignore `PeerJoin` fast-loss triggers while the seated peer's transport is actively delivering `MSG_INPUT` (using the existing `NetPeer::last_input_time` at `glgame.h:695`, the 1 s dead-man switch timestamp). Also extend `net_lobby.cpp:3026` so mid-game `rejoin_mode_` retries `room-full` on a 3 s timer just like `seat_reconnect_` does.
2. **Seat-Bound Rejoin Token:** Gate `Room.room_full`'s rejoin exemption on a cryptographic token bound to an actually-seated player (either minted by the host and delivered over the authenticated WebRTC DataChannel, or bound to a `jid` the host confirmed as seated—*not* handed out unconditionally on `{t:"joined"}`, which unseated waiting-room visitors and kicked peers also receive).

> [!NOTE]
> **Evaluation of a Worker-Only `rate_key` Stopgap (Verified Against `net_lobby.cpp:3026–3044`):**  
> Recording each joiner's `rate_key` on its `jid` entry and granting the `rejoin` exemption only to a `rate_key` previously seen in that room requires no client release and stops third-party IPs from bypassing `seats_free === 0`. However, checking `net_lobby.cpp:3026` shows that today's shipped client retries `room-full` **only when `seat_reconnect_ == true`** (waiting-room reconnects, `net_lobby.cpp:903`). During a **mid-game** auto-rejoin (`seat_reconnect_ == false`), `room-full` falls through to line 3040 (`mark_room_dead` → `"THE ROOM IS GONE - HOST A NEW ONE"`, terminal, no retry). Thus, a `rate_key` stopgap deployed before the client `room-full`-retry change would drop legitimate mobile players whose IP changed mid-game (Wi-Fi → cellular) if their 1.5 s reconnect arrives before the host's 10 s watchdog frees `seats_free`. If used as an interim stopgap, limit it to `rate_key`s of attested/seated `jid`s with awareness of that Wi-Fi → cellular edge case.

---

### [MEDIUM] W-06 & W-05 (Order #5): `signal` Origin Allowlist & `is_dev_host` Parity

**Locations (`8e4da5fe`):**
- **W-06:** [signal/src/worker.js](signal/src/worker.js#L176-L214) (`DEFAULT_ALLOWED_ORIGINS`, `origin_allowed`)
- **W-05:** [signal/src/worker.js](signal/src/worker.js#L356-L358), [L583-L584](signal/src/worker.js#L583-L584), [L965-L978](signal/src/worker.js#L965-L978)

**Analysis & Remediations:**
- **W-06:** `.itch.zone` and `.hwcdn.net` are shared across all itch.io HTML5 uploads, and `origin_allowed` checks only `hostname` on dot-prefixed entries (`http://` passes). While `newtonia-online` on itch.io remains parked, remove `.itch.zone` and `.hwcdn.net` from `DEFAULT_ALLOWED_ORIGINS` (keeping `https://newtonia.metonymous.com`, plus loopback when `is_dev_host` holds) and require `https:` for non-loopback dot-prefixed entries so unrelated itch.io pages cannot mint 4-hour TURN credentials across visitors' IPs.
- **W-05:** Port `is_dev_host(url.hostname)` from `board/src/worker.js` (`LEADERBOARD.md` S6) into `signal/src/worker.js` so `FAKE_VERIFY`, `FAKE_TURN`, and `RATE_*_LIMIT` are inert on public hostnames even if accidentally set in dashboard variables.

---

### [MEDIUM] W-04 (Order #6): Worker CI Supply-Chain Pinning & Production Environment Isolation

**Locations (`8e4da5fe`):**
- [.github/workflows/deploy-signal.yml](.github/workflows/deploy-signal.yml#L35-L41), [L148-L191](.github/workflows/deploy-signal.yml#L148-L191)
- [.github/workflows/deploy-board.yml](.github/workflows/deploy-board.yml#L44-L50), [L158-L214](.github/workflows/deploy-board.yml#L158-L214)
- [board/scripts/ensure-resources.sh](board/scripts/ensure-resources.sh#L26)

**Analysis & Remediations:**
- **Primary (`Medium`):** Both deploy workflows execute unpinned `npx --yes wrangler@4` while holding a single `CLOUDFLARE_API_TOKEN` capable of editing **production** Workers, D1, R2, and Secrets Store on every `master` beta push. Commit a `package-lock.json` pinning `wrangler`, add top-level `permissions: contents: read`, and isolate production credentials in a protected GitHub Environment (`environment: production`) separate from `beta`.
- **Hygiene (`Low`):** Change `workflow_dispatch.inputs.target` to `type: choice` (`[beta, production]`) and pass it via `env:` instead of inline `${{ ... }}` in `run:` (`workflow_dispatch` already requires write access, so this adds no privilege boundary on its own).

---

### [LOW] W-07 & W-08 (Later Hygiene): `board` Upload State & Minor Worker Hardening

- **W-07 ([board/src/worker.js](board/src/worker.js#L1240-L1308)):** `if (this.upload)` is checked before `await within_limit` and `await verify_identity`, whereas `this.upload = { ... }` is assigned at line 1294 (note: `this.qualify_identity_` at lines 1263–1266 *is* read and cleared synchronously without an intervening `await`, so it cannot be double-spent). A pipelined second `{t:"submit"}` from the same attested caller can overwrite `this.upload`; additionally, `up.chunks` (up to 32 MB) stays live alongside the contiguous `blob` (32 MB) during `finish_submit`. Reserve `this.upload` synchronously before the first `await` and clear `up.chunks.length = 0` right after reassembly.
- **W-08 ([signal/src/xbox_verify.js](signal/src/xbox_verify.js#L57-L83), [signal/src/worker.js](signal/src/worker.js#L474-L490), [board/src/worker.js](board/src/worker.js#L325-L330)):** Optional defense-in-depth when touching these files: enforce `sandbox === "RETAIL"` on production Xbox verification (`env.XBOX_ALLOW_SANDBOX !== "1"`), move host reclaim `token` out of URL query strings (which `invocation_logs = true` records), and consider an `HMAC-SHA256` Secrets Store pepper for `platform_key` at a future season boundary.

---

## Part 2: End-to-End Network Architecture

### [MEDIUM] N-02 (Order #4): Unvalidated `?code=` on `/join` Landing Page

**Locations (`8e4da5fe`):**
- [web/site/join/index.html](web/site/join/index.html#L103-L145) and [L178](web/site/join/index.html#L178)
- [invites.cpp](invites.cpp#L49-L59)

**Technical Analysis:**
`web/site/join/index.html` accepts `?code=` without checking length or `NET_ROOM_CODE_ALPHABET`, rendering arbitrary text in `<div class="code">` on `newtonia.metonymous.com` and building `steamBtn.href = "steam://run/" + STORE.STEAM_APPID + "//+connect%20" + encodeURIComponent(code)`. Because Steam URL-decodes the launch string and splits whitespace into `argv` under the promptless `+connect` launch option, whitespace inside `code` passes extra CLI arguments to the native binary when the user clicks **Join on Steam**.

**Remediation:**
Normalize and validate `code` at entry in `web/site/join/index.html` (and defensively in `Invites::parse_connect` / `web/main.ts`):
```javascript
var rawCode = (params.get("code") || "").trim().toUpperCase();
var code = /^[ABCDEGHJKLMNPQRTUVWXYZ2346789]{5}$/.test(rawCode) ? rawCode : "";
```

---

### [LOW] N-03, N-04 & N-01 (Later Hygiene & Comment Fix)

- **N-03 ([net_lan.cpp](net_lan.cpp#L637-L641)):** `NetLan::Browse::update` passes `im.tcp` to `FD_SET` + `select()`. On POSIX (`FD_SETSIZE = 1024`), `im.tcp >= 1024` writes out-of-bounds on the stack (unlikely in practice, as the game process holds far fewer than 1,000 descriptors). Swap `select()` to `poll()` / `WSAPoll()` when `net_lan.cpp` is next touched. *(Note: automatic LAN beaconing during online hosting when `allow_anonymous` is on is an intentional UX choice per `NETPLAY.md`, not tracked as a defect here.)*
- **N-04 ([net_protocol.h](net_protocol.h#L609-L612), [savegame.cpp](savegame.cpp#L50-L56), [net_signal_web.cpp](net_signal_web.cpp#L18-L31)):** Rewrite `pos + n > size` as `n > size - pos` in `Net::Reader::has` and `Save::MemStream::read` so future 32-bit `u32()` length callers on `wasm32`/`armeabi-v7a` cannot wrap around; gate `?signal=` web overrides on loopback hostnames (`localhost` / `127.0.0.1`).
- **N-01 ([signal/src/worker.js](signal/src/worker.js#L33-L38) — Comment Fix Only):** `ro=1` exists solely to protect a build compiled with `NEWTONIA_NET_RELAY_ONLY` (not defined by any build in this repo; local socket checks are suppressed there by the `libjuice` `relay_only` patch, while the worker strips the counterpart's direct candidates so the `ro=1` client only ever sees relay paths). A peer wanting a normal desktop/mobile player's address simply joins *without* `ro=1`, so `ro=1` was never intended to hide a non-`ro=1` peer from a hostile counterpart. Update the header comment in `signal/src/worker.js:33-38` so it does not claim *"Neither player then learns the other's IP"*.

---

### [INFORMATIONAL] N-05: Client-Authoritative `.nrp` Scores & Co-op Hit Claims

**Locations (`8e4da5fe`):**
- [board/src/validate.js](board/src/validate.js#L150-L206) (`shape_note`, `validate_submission`)
- [glgame.cpp](glgame.cpp#L3003-L3060) and [net_protocol.h](net_protocol.h#L126-L190)

Documented design tradeoffs (`LEADERBOARD.md` L5/S3, `NETPLAY.md` PROTO 12–22): `board` relies on platform account attestation (`scores_player_uk`), rate limits, and public replay watchability rather than server-side deterministic simulation until L5's trigger is met, and online co-op scores are stamped per individual pilot (`GLGame::replay_finish`).

---

## Settled Decisions

- [x] **Priority 1 (`W-03`):** Switch `board` `Session` DO idle timer from `setTimeout` to `state.storage.setAlarm()` and drop `CONN_IDLE_MS` to ~2 minutes.
- [x] **Priority 2 (`W-01`):** Narrow `is_apple_host` to `*.gc.apple.com` + `/public-key/` path prefix, set `redirect: "error"`, and enforce a 16 KB stream-reader cap on `resp.body` (no X.509 chain parser).
- [x] **Priority 3 (`W-02`):** Implement **both** the host `NetPeer::last_input_time` freshness guard (plus mid-game `room-full` retry in `net_lobby.cpp:3026`) and a seat-confirmed / DataChannel-delivered `rejoin_token`.
- [x] **`N-01`:** Treat `ro=1` as protecting the `ro=1` build only; update `signal/src/worker.js` header comment (no protocol or `o=`/`a=rtcp:` changes).
- [x] **`N-03`:** Swap `select()` to `poll()` when `net_lan.cpp` is next touched; keep current LAN discovery UX.
