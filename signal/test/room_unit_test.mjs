// Room Durable Object unit test — pure node, no wrangler. Drives the real
// Room class against a fake DurableObjectState (storage, alarm, tagged
// hibernation sockets) for the properties the Workers review (2026-09-08)
// found, none of which the wrangler protocol suites can reach (they need a
// 24 h-old room, a controlled clock, or a verify paused across a re-host):
//
//   F3  A LIVE host past ROOM_TTL_MS is expired by the alarm — not re-armed
//       at a deadline already in the past (which fires again at once: a hot
//       loop for as long as the socket stays up). At exactly the host-grace
//       deadline the room is finished, not re-armed for the TTL.
//   F4  Frames are bounded as a whole before parsing; offers/answers are
//       forwarded REBUILT from allowlisted fields (an extra field never
//       reaches the peer); `mid` is bounded before it is buffered into the
//       room record; a frame flood closes the socket.
//   F9  An identity verify still in flight when the room expires and a NEW
//       host takes the same code must not attest the new room's joiner 1
//       (jids restart per room).
//   Review of PR #527: getWebSockets() can still return a CLOSING socket
//       after close(), so an expired room must stay unavailable (/exists,
//       /join, alive()) while its host's close is completing. The fake
//       socket therefore stays REGISTERED in CLOSING after close(), like
//       the platform's, and is only dropped by an explicit finish_close().
//
// Run: node test/room_unit_test.mjs
import { Room, join_should_mint } from "../src/worker.js";

let failures = 0;
function check(name, cond, detail) {
  console.log((cond ? "PASS " : "FAIL ") + name +
              (cond || detail === undefined ? "" : `  (${detail})`));
  if (!cond) failures++;
}

const HOUR = 60 * 60 * 1000;
const real_now = Date.now;
let clock = real_now();
Date.now = () => clock;

class FakeWs {
  constructor() {
    this.sent = []; this.open = true; this.closed = null;
    this.readyState = 1;   // OPEN, like the platform's
    this.gone = false;     // dropped from getWebSockets() — the close completed
  }
  send(s) { if (!this.open) throw new Error("closed"); this.sent.push(JSON.parse(s)); }
  // close() is async on the platform: the socket reads CLOSING (2) and
  // getWebSockets() may still return it until the close completes.
  close(code, reason) {
    this.open = false; this.readyState = 2; this.closed = { code, reason };
  }
  finish_close() { this.readyState = 3; this.gone = true; }
  // A socket that DROPPED (the peer went away): closed and already gone
  // from the listing, the case drop_host/drop_joiner see.
  drop() { this.open = false; this.readyState = 3; this.gone = true; }
  accept() {}   // reject_ws accepts the ephemeral server end before sending
  of(t) { return this.sent.filter((f) => f.t === t); }
}

// Room.fetch answers WebSocket upgrades with a 101 Response carrying the
// client end of a WebSocketPair — neither exists in Node. Stand-ins: a
// Response that records a 101 as such (Node refuses the status itself),
// and a pair of FakeWs whose SERVER end (the one the room sends on) is
// kept on `last_pair` for the test to read.
let last_pair = null;
globalThis.WebSocketPair = class {
  constructor() { this[0] = new FakeWs(); this[1] = new FakeWs(); last_pair = this; }
};
const RealResponse = globalThis.Response;
globalThis.Response = class extends RealResponse {
  constructor(body, init) {
    if (init && init.status === 101) {
      super(body, { ...init, status: 200 });
      this.upgraded = true;
    } else super(body, init);
  }
};

class FakeState {
  constructor() {
    this.store = new Map();
    this.sockets = [];
    this.alarm = null;
    this.alarms = [];
    this.storage = {
      get: async (k) => this.store.get(k),
      put: async (k, v) => { this.store.set(k, JSON.parse(JSON.stringify(v))); },
      setAlarm: async (t) => { this.alarm = t; this.alarms.push(t); },
      deleteAll: async () => { this.store.clear(); this.alarm = null; },
    };
  }
  blockConcurrencyWhile(fn) { return fn(); }
  acceptWebSocket(ws, tags) { ws.tags = tags; this.sockets.push(ws); }
  // Like the platform's: a CLOSING socket is still listed until its close
  // completes (finish_close).
  getWebSockets(tag) {
    return this.sockets.filter((w) => !w.gone && (!tag || w.tags.includes(tag)));
  }
  getTags(ws) { return ws.tags || []; }
}

async function make_room(env = {}) {
  const state = new FakeState();
  const room = new Room(state, env);
  await new Promise((r) => setImmediate(r));  // the ctor's storage load
  return { room, state };
}

async function host(room, created = Date.now()) {
  const ws = new FakeWs();
  await room.accept_host(ws, "ABCDE", created, []);
  return ws;
}
async function joiner(room) {
  const ws = new FakeWs();
  await room.accept_joiner(ws, []);
  return ws;
}
const frame = (o) => JSON.stringify(o);

// ---- F3: alarm deadline order ---------------------------------------------
{
  const { room, state } = await make_room();
  const h = await host(room, Date.now() - 25 * HOUR);  // created 25 h ago
  const armed_before = state.alarms.length;  // accept_host's own arm
  await room.alarm();
  check("F3: live host past TTL is expired by the alarm",
        !h.open && h.closed && h.closed.code === 1000 &&
        h.of("err").some((f) => f.reason === "expired"),
        JSON.stringify({ open: h.open, sent: h.sent }));
  check("F3: expired room's storage is released", state.store.size === 0);
  check("F3: no alarm re-armed in the past",
        state.alarms.slice(armed_before).every((t) => t >= Date.now()),
        JSON.stringify(state.alarms.slice(armed_before)));
  await room.alarm();
  check("F3: a second alarm is a no-op (no re-arm at all)",
        state.alarm === null, `${state.alarm}`);
}
{
  const { room, state } = await make_room();
  const created = Date.now() - 1 * HOUR;
  await host(room, created);
  await room.alarm();
  check("F3: live host inside TTL re-arms at the TTL, in the future",
        state.alarm === created + 24 * HOUR && state.alarm > Date.now(),
        `${state.alarm - Date.now()}`);
}
{
  // Host drops; at EXACTLY the grace deadline the room is finished.
  const { room, state } = await make_room();
  const h = await host(room);
  h.drop();
  await room.drop_host(h);
  const lost = room.r.host_lost_at;
  check("F3: drop armed the grace deadline", state.alarm === lost + 2 * 60 * 1000);
  clock = lost + 2 * 60 * 1000;
  await room.alarm();
  check("F3: at the grace deadline the room is cleaned up, not re-armed",
        state.store.size === 0 && state.alarm === null,
        JSON.stringify({ size: state.store.size, alarm: state.alarm }));
}
{
  // In grace with time left: re-armed at the grace end, not the TTL.
  const { room, state } = await make_room();
  const h = await host(room);
  h.drop();
  await room.drop_host(h);
  const lost = room.r.host_lost_at;
  clock = lost + 30 * 1000;
  await room.alarm();
  check("F3: mid-grace alarm re-arms at the grace end",
        state.alarm === lost + 2 * 60 * 1000, `${state.alarm - clock}`);
}

// ---- Review of PR #527: an expired room stays closed while its sockets
// ---- are still CLOSING ------------------------------------------------------
{
  const { room, state } = await make_room();
  const h = await host(room, Date.now() - 25 * HOUR);
  await room.alarm();                  // TTL cleanup: h.close() called...
  check("closing host: socket is CLOSING and still listed",
        h.readyState === 2 && state.getWebSockets("host").length === 1);
  check("closing host: the room is not alive", room.alive(Date.now()) === false);
  const ex = await (await room.fetch(new Request("https://room/exists"))).json();
  check("closing host: /exists reports no host", ex.host === false, JSON.stringify(ex));
  const jr = await room.fetch(new Request("https://room/join?code=ABCDE&ice=%5B%5D"));
  const server_end = last_pair && last_pair[1];
  check("closing host: /join is refused with no-such-room",
        jr.upgraded && server_end && !server_end.open &&
        server_end.of("err").some((f) => f.reason === "no-such-room") &&
        server_end.of("joined").length === 0,
        JSON.stringify(server_end && server_end.sent));
  // A NEW host may take the code at once — the closing socket does not
  // squat it — and it, not the closing one, is the host from then on.
  const hr = await room.fetch(new Request("https://room/host?code=ABCDE&ice=%5B%5D"));
  check("closing host: a fresh host is accepted on the code", hr.upgraded && hr.status !== 409,
        `${hr.status}`);
  check("closing host: the new socket is the host, not the closing one",
        room.hostWs() === last_pair[1] && room.hostWs() !== h);
  h.finish_close();
  check("closing host: once the close completes nothing changes",
        room.hostWs() === last_pair[1] && room.alive(Date.now()) === true);
}
{
  // The same window on the plain expire() path (host `close`, grace end).
  const { room } = await make_room();
  const h = await host(room);
  const j = await joiner(room);
  await room.expire();
  check("expire: closing sockets keep the room dead",
        h.readyState === 2 && j.readyState === 2 && room.alive(Date.now()) === false);
  const ex = await (await room.fetch(new Request("https://room/exists"))).json();
  check("expire: /exists reports no host and no joiner",
        ex.host === false && ex.joiner === false, JSON.stringify(ex));
}

{
  // Round 2: a RECLAIMED host drops while the superseded socket is still
  // CLOSING. The disconnect guard must not read the closing old socket as
  // "someone else holds the room" — that skipped the grace stamp, and the
  // next reclaim found no grace and expired the room on the rightful token.
  const { room, state } = await make_room();
  const h1 = await host(room);
  const token = room.r.host_token;
  const h2 = new FakeWs();
  await room.reclaim_host(h2, "ABCDE", []);
  check("reclaim: old socket is CLOSING and still listed, new one is the host",
        h1.readyState === 2 && state.getWebSockets("host").length === 2 &&
        room.hostWs() === h2);
  h2.drop();
  await room.drop_host(h2);
  check("reclaimed host drops while old is closing: grace starts",
        room.r.host_lost_at > 0 && state.alarm === room.r.host_lost_at + 2 * 60 * 1000,
        JSON.stringify({ lost: room.r.host_lost_at, alarm: state.alarm }));
  const rc = await (await room.fetch(new Request(
      `https://room/reclaim-check?token=${token}`))).json();
  check("...and the rightful token can still reclaim", rc.ok === true, JSON.stringify(rc));
  check("...and the room is alive (in grace)", room.alive(Date.now()) === true);
  // The old socket's own close finally completing changes nothing.
  h1.finish_close();
  await room.drop_host(h1);
  check("old socket's late close leaves the grace window as it was",
        room.r.host_lost_at > 0 && room.alive(Date.now()) === true);
}

// ---- F4: frame bounds ---------------------------------------------------
{
  // Oversized whole frame: dropped before parse, nothing relayed — and a
  // 3 MiB frame is a flood on its own, so the byte budget closes the socket.
  const { room } = await make_room();
  const h = await host(room);
  const j = await joiner(room);
  await room.webSocketMessage(h, frame({ t: "offer", sdp: "v=0",
                                         junk: "x".repeat(3 << 20) }));
  check("F4: oversized frame relays nothing", j.of("offer").length === 0);
  check("F4: a multi-megabyte frame trips the byte budget",
        !h.open && h.closed.code === 1008, JSON.stringify(h.closed));
}
{
  const { room } = await make_room();
  const h = await host(room);
  const j = await joiner(room);
  // Under the frame cap but with an extra field: forwarded WITHOUT it.
  await room.webSocketMessage(h, frame({ t: "offer", sdp: "v=0", pv: "29",
                                         extra: "y".repeat(2000), to: "1" }));
  const off = j.of("offer");
  check("F4: addressed offer forwarded from allowlisted fields only",
        off.length === 1 && JSON.stringify(off[0]) ===
            JSON.stringify({ t: "offer", sdp: "v=0", pv: "29" }),
        JSON.stringify(off));
  await room.webSocketMessage(j, frame({ t: "answer", sdp: "v=0", pv: "29",
                                         extra: "z".repeat(2000) }));
  const ans = h.of("answer");
  check("F4: answer forwarded from allowlisted fields, stamped from",
        ans.length === 1 && JSON.stringify(ans[0]) ===
            JSON.stringify({ t: "answer", sdp: "v=0", pv: "29", from: "1" }),
        JSON.stringify(ans));
  // Candidate mid bounded on the live relay too.
  await room.webSocketMessage(h, frame({ t: "cand", cand: "c", mid: "m".repeat(5000) }));
  await room.webSocketMessage(h, frame({ t: "cand", cand: "c", mid: "1" }));
  await room.webSocketMessage(h, frame({ t: "cand", cand: "c", mid: 0 }));
  const cands = j.of("cand").map((c) => c.mid);
  check("F4: relayed mids bounded (over-long -> \"0\", short kept, number ok)",
        JSON.stringify(cands) === JSON.stringify(["0", "1", "0"]),
        JSON.stringify(cands));
}
{
  // No joiner yet: candidates are BUFFERED into the room record — the mid
  // must be bounded before it is persisted.
  const { room, state } = await make_room();
  const h = await host(room);
  await room.webSocketMessage(h, frame({ t: "cand", cand: "c", mid: "m".repeat(5000) }));
  const stored = state.store.get("room");
  check("F4: buffered candidate's mid is bounded",
        stored.host_cands.length === 1 && stored.host_cands[0].mid === "0",
        JSON.stringify(stored.host_cands));
  check("F4: room record stays small",
        JSON.stringify(stored).length < 4096, `${JSON.stringify(stored).length}`);
}
{
  const { room } = await make_room();
  const h = await host(room);
  for (let i = 0; i < 300; i++)
    await room.webSocketMessage(h, frame({ t: "cand", cand: "c", mid: "0" }));
  check("F4: 300 frames in a window are still fine", h.open);
  await room.webSocketMessage(h, frame({ t: "cand", cand: "c", mid: "0" }));
  check("F4: the 301st frame closes the flooding socket",
        !h.open && h.closed.code === 1008, JSON.stringify(h.closed));
}
{
  const { room } = await make_room();
  const h = await host(room);
  for (let i = 0; i < 70; i++)
    await room.webSocketMessage(h, frame({ t: "offer", sdp: "s".repeat(16000) }));
  check("F4: byte volume also trips the budget (70 x 16 KB > 1 MiB)",
        !h.open && h.closed.code === 1008, JSON.stringify(h.closed));
}

// ---- F9: verify across a room generation ----------------------------------
{
  // Control: the slow verify lands on the joiner in the SAME room.
  const { room } = await make_room({ FAKE_VERIFY: "1" });
  const h = await host(room);
  const j = await joiner(room);
  const p = room.webSocketMessage(j, frame({ t: "identity", platform: 2,
                                             name: "OLDPILOT", cred: "SLOW:20" }));
  await new Promise((r) => setTimeout(r, 60));
  await p;
  const id = h.of("identity").find((f) => f.role === "joiner");
  check("F9 control: slow verify attests the announcing joiner",
        !!id && id.verified === true && id.name === "OLDPILOT" && id.from === "1",
        JSON.stringify(h.sent));
}
{
  const { room } = await make_room({ FAKE_VERIFY: "1" });
  const h = await host(room);
  const j = await joiner(room);                  // jid 1
  const p = room.webSocketMessage(j, frame({ t: "identity", platform: 2,
                                             name: "OLDPILOT", cred: "SLOW:30" }));
  await new Promise((r) => setImmediate(r));     // let it reach the await
  await room.expire();                           // room lifetime ends...
  const h2 = await host(room);                   // ...a new host takes the code
  const j2 = await joiner(room);                 // ...and its joiner is jid 1 again
  await new Promise((r) => setTimeout(r, 80));
  await p;
  check("F9: late verify does not attest the replacement room's joiner",
        !room.r.jids[1] || !room.r.jids[1].identity,
        JSON.stringify(room.r.jids));
  check("F9: the new host hears no identity for its joiner",
        h2.of("identity").length === 0, JSON.stringify(h2.sent));
  check("F9: old sockets were closed by the expiry", !h.open && !j.open && j2.open);
}

// ---- Host-reported seats (room_full) ----------------------------------------
// Seated joiners close their relay socket once WebRTC is up, so a running
// game with every seat taken used to count as an EMPTY room: the socket
// count is the only capacity a legacy host gives. A host that reports
// {t:"seats", free} is authoritative while its socket is open; a rejoin
// (?rejoin=1) is exempt, since the host frees a lost seat only after its
// own watchdog notices the loss.
{
  const { room } = await make_room();
  const h = await host(room);
  const join = async (qs = "") => {
    const r = await room.fetch(new Request("https://room/join?code=ABCDE&ice=%5B%5D" + qs));
    const se = last_pair && last_pair[1];
    return { r, se,
             joined: !!(se && se.of("joined").length),
             full: !!(se && se.of("err").some((f) => f.reason === "room-full")) };
  };
  // Malformed reports are ignored: the count stays unknown.
  await room.webSocketMessage(h, frame({ t: "seats", free: -1 }));
  await room.webSocketMessage(h, frame({ t: "seats", free: "0" }));
  await room.webSocketMessage(h, frame({ t: "seats" }));
  check("seats: malformed reports leave the count unknown", room.r.seats_free === null,
        String(room.r.seats_free));
  let j = await join();
  check("seats: unknown count admits a fresh join (socket count rules)", j.joined);
  await room.webSocketClose(j.se);   // the seated joiner drops its relay socket
  j.se.drop();
  // The host says the room is full: a fresh join is refused although no
  // joiner socket is open.
  await room.webSocketMessage(h, frame({ t: "seats", free: 0 }));
  check("seats: report stored", room.r.seats_free === 0);
  j = await join();
  check("seats: free=0 refuses a fresh join with room-full", j.full && !j.joined,
        JSON.stringify(j.se && j.se.sent));
  const ex = await (await room.fetch(new Request("https://room/exists"))).json();
  check("seats: /exists reports full", ex.full === true && ex.joiners === 0, JSON.stringify(ex));
  const exr = await (await room.fetch(new Request("https://room/exists?rejoin=1"))).json();
  check("seats: /exists?rejoin=1 is not full, so the rejoin is minted TURN",
        exr.full === false && join_should_mint(exr, true), JSON.stringify(exr));
  j = await join("&rejoin=1");
  check("seats: a rejoin is exempt from the host's count", j.joined && !j.full,
        JSON.stringify(j.se && j.se.sent));
  await room.webSocketClose(j.se); j.se.drop();
  // A seat frees (the host noticed a loss): fresh joins flow again.
  await room.webSocketMessage(h, frame({ t: "seats", free: 1 }));
  j = await join();
  check("seats: free=1 admits a fresh join", j.joined && !j.full);
  await room.webSocketClose(j.se); j.se.drop();
  // The socket cap still holds whatever the host reports.
  await room.webSocketMessage(h, frame({ t: "seats", free: 3 }));
  const open = [];
  for (let i = 0; i < 3; i++) { const x = await join(); open.push(x); }
  check("seats: three open joiner sockets", open.every((x) => x.joined) &&
        room.joinerWss().length === 3);
  j = await join();
  check("seats: the socket cap refuses a 4th socket regardless of the report",
        j.full && !j.joined);
  for (const x of open) { await room.webSocketClose(x.se); x.se.drop(); }
  // Host in grace: the stale count is NOT enforced (it can't be refreshed),
  // so a joiner may wait for the host as before.
  await room.webSocketMessage(h, frame({ t: "seats", free: 0 }));
  await room.webSocketClose(h);
  h.drop();
  check("seats: host is in grace", room.in_grace(Date.now()) && !room.hostWs());
  j = await join();
  check("seats: a stale full count is not enforced while the host is in grace",
        j.joined && !j.full, JSON.stringify(j.se && j.se.sent));
  await room.webSocketClose(j.se); j.se.drop();
  // Reclaim forgets the count until the fresh host re-reports.
  const h2 = new FakeWs();
  await room.reclaim_host(h2, "ABCDE", []);
  check("seats: reclaim resets the count", room.r.seats_free === null);
  j = await join();
  check("seats: a reclaimed host with no report admits a fresh join", j.joined);
  await room.webSocketClose(j.se); j.se.drop();
  await room.webSocketMessage(h2, frame({ t: "seats", free: 0 }));
  j = await join();
  check("seats: the reclaimed host's report is enforced again", j.full && !j.joined);
}

// ---- A rejoin during the host's reclaim grace still gets TURN -------------
{
  const { room } = await make_room();
  const h = await host(room);
  const exists = async () =>
      (await room.fetch(new Request("https://room/exists"))).json();
  let ex = await exists();
  check("grace: a live host is not in grace", ex.host === true && ex.grace === false,
        JSON.stringify(ex));
  check("grace: a join to a live host mints", join_should_mint(ex, false));
  h.drop();
  await room.drop_host(h);
  ex = await exists();
  check("grace: a dropped host reports grace", ex.host === false && ex.grace === true,
        JSON.stringify(ex));
  check("grace: a REJOIN during grace mints", join_should_mint(ex, true));
  check("grace: a fresh join during grace does not", !join_should_mint(ex, false));
  check("grace: a full room never mints",
        !join_should_mint({ host: true, grace: false, full: true }, true));
  clock = room.r.host_lost_at + 2 * 60 * 1000;
  ex = await exists();
  check("grace: past the window there is nothing to mint for",
        ex.grace === false && !join_should_mint(ex, true), JSON.stringify(ex));
}

// ---- Seat-bound rejoin token authentication (W-02) -------------------------
{
  const { room } = await make_room();
  const h = await host(room);
  const join = async (qs = "") => {
    const r = await room.fetch(new Request("https://room/join?code=ABCDE&ice=%5B%5D" + qs));
    const se = last_pair && last_pair[1];
    const jf = se && se.of("joined")[0];
    return { r, se,
             joined: !!jf,
             token: jf && jf.token,
             full: !!(se && se.of("err").some((f) => f.reason === "room-full")) };
  };

  // Pilot 1 (j:1) joins with rt=1 capability; unseated visitor (j:2) joins and leaves.
  const p1 = await join("&rt=1");
  check("W-02: joined frame carries a seat-bound token",
        p1.joined && typeof p1.token === "string" && p1.token.length >= 16,
        JSON.stringify(p1.se && p1.se.sent));
  await room.webSocketClose(p1.se); p1.se.drop(); // WebRTC up, signal closed

  const visitor = await join("&rt=1");
  check("W-02: visitor also received its own token", visitor.joined && visitor.token !== p1.token);
  await room.webSocketClose(visitor.se); visitor.se.drop();

  // Host confirms ONLY j:1 is seated and 0 seats are free.
  await room.webSocketMessage(h, frame({ t: "seats", free: 0, jids: "1" }));
  const host_joins_before = h.of("peer").filter((f) => f.ev === "join").length;

  // Bare ?rejoin=1, capability marker rt=1, bogus token, and unseated visitor's
  // token must ALL be refused at the worker (no TURN, no joiner socket, no PeerJoin).
  for (const [label, qs] of [
    ["bare ?rejoin=1", "&rejoin=1"],
    ["marker rt=1", "&rejoin=1&rt=1"],
    ["forged token", "&rejoin=1&rt=00000000-0000-0000-0000-000000000000"],
    ["unseated visitor token", `&rejoin=1&rt=${encodeURIComponent(visitor.token)}`],
  ]) {
    const ex = await (await room.fetch(new Request("https://room/exists?" + qs.slice(1)))).json();
    check(`W-02: /exists refuses ${label} without TURN`,
          ex.full === true && ex.rejoin_ok === false && !join_should_mint(ex, true),
          JSON.stringify(ex));
    const bad = await join(qs);
    check(`W-02: /join refuses ${label} with room-full`, bad.full && !bad.joined);
  }
  check("W-02: refused rejoins never emit PeerJoin to the host",
        h.of("peer").filter((f) => f.ev === "join").length === host_joins_before);

  // Authorized pilot presenting p1.token passes /exists (TURN minted) and /join,
  // receiving a chained token that also traces back to root jid 1.
  const ok_ex = await (await room.fetch(new Request(
      `https://room/exists?rejoin=1&rt=${encodeURIComponent(p1.token)}`))).json();
  check("W-02: authorized rejoin token passes /exists and mints TURN",
        ok_ex.full === false && ok_ex.rejoin_ok === true && join_should_mint(ok_ex, true),
        JSON.stringify(ok_ex));
  const r1 = await join(`&rejoin=1&rt=${encodeURIComponent(p1.token)}`);
  check("W-02: authorized pilot admitted with fresh token",
        r1.joined && !r1.full && typeof r1.token === "string" && r1.token !== p1.token);
  await room.webSocketClose(r1.se); r1.se.drop();

  // Chained retry token works across multi-hop reconnect flaps, and the prior
  // token remains usable if the 101 upgrade was lost over flaky mobile data.
  const r2 = await join(`&rejoin=1&rt=${encodeURIComponent(r1.token)}`);
  check("W-02: chained retry token admitted", r2.joined && !r2.full);
  await room.webSocketClose(r2.se); r2.se.drop();

  const r_dup = await join(`&rejoin=1&rt=${encodeURIComponent(p1.token)}`);
  check("W-02: prior token stays resilient across dropped upgrade", r_dup.joined && !r_dup.full);
  await room.webSocketClose(r_dup.se); r_dup.se.drop();

  // Mid-handshake relay_retry (mode 5 / #665): a newcomer (p2_cand) joins an
  // open rejoin door fresh, answers (host reports free:0, jids:"1,<cand>"),
  // then drops signaling before ICE connects so the host marks the seat free
  // again while keeping the attempt's jid listed (free:1, jids:"1,<cand>").
  // Its own retry (?rejoin=1&rt=p2_cand.token) must still arrive flagged
  // `rejoin: true`, a fresh join by code stays unflagged, and once the host
  // drops the attempt (jids:"1") p2_cand.token loses its rejoin flag.
  await room.webSocketMessage(h, frame({ t: "seats", free: 1, jids: "1" }));
  const p2_cand = await join("&rt=1");
  const cand_jid = String(room.r.next_jid - 1);
  await room.webSocketMessage(h, frame({ t: "seats", free: 0, jids: `1,${cand_jid}` }));
  await room.webSocketClose(p2_cand.se); p2_cand.se.drop();
  await room.webSocketMessage(h, frame({ t: "seats", free: 1, jids: `1,${cand_jid}` }));
  const cand_retry = await join(`&rejoin=1&rt=${encodeURIComponent(p2_cand.token)}`);
  const retry_peer_ev = h.of("peer").filter((f) => f.ev === "join").pop();
  check("W-02: abandoned mid-handshake attempt retry keeps rejoin:true",
        cand_retry.joined && !cand_retry.full &&
        Boolean(retry_peer_ev && retry_peer_ev.rejoin === true),
        JSON.stringify(retry_peer_ev));
  await room.webSocketClose(cand_retry.se); cand_retry.se.drop();
  const fresh_by_code = await join("&rt=1");
  const fresh_peer_ev = h.of("peer").filter((f) => f.ev === "join").pop();
  check("W-02: fresh join by code onto abandoned seat is admitted unflagged",
        fresh_by_code.joined && !fresh_by_code.full &&
        Boolean(fresh_peer_ev && !fresh_peer_ev.rejoin),
        JSON.stringify(fresh_peer_ev));
  await room.webSocketClose(fresh_by_code.se); fresh_by_code.se.drop();
  await room.webSocketMessage(h, frame({ t: "seats", free: 1, jids: "1" }));
  const dropped_retry = await join(`&rejoin=1&rt=${encodeURIComponent(p2_cand.token)}`);
  const dropped_peer_ev = h.of("peer").filter((f) => f.ev === "join").pop();
  check("W-02: dropped mid-handshake attempt loses rejoin:true once delisted",
        dropped_retry.joined && Boolean(dropped_peer_ev && !dropped_peer_ev.rejoin),
        JSON.stringify(dropped_peer_ev));
  await room.webSocketClose(dropped_retry.se); dropped_retry.se.drop();
  await room.webSocketMessage(h, frame({ t: "seats", free: 0, jids: "1" }));

  // During host reclaim grace, unauthenticated ?rejoin=1 gets rejoin_ok=false
  // (no TURN minted), whereas the seated pilot's token still mints TURN.
  await room.webSocketClose(h); h.drop();
  const grace_bad = await (await room.fetch(new Request("https://room/exists?rejoin=1"))).json();
  check("W-02: unauthenticated ?rejoin=1 during grace mints no TURN",
        grace_bad.grace === true && grace_bad.rejoin_ok === false &&
        !join_should_mint(grace_bad, true), JSON.stringify(grace_bad));
  const grace_ok = await (await room.fetch(new Request(
      `https://room/exists?rejoin=1&rt=${encodeURIComponent(r2.token)}`))).json();
  check("W-02: authorized token during grace still mints TURN",
        grace_ok.grace === true && grace_ok.rejoin_ok === true &&
        join_should_mint(grace_ok, true), JSON.stringify(grace_ok));

  // Reclaim + kick/removal (jids:""): revoked pilot's tokens are immediately refused.
  const h2 = new FakeWs();
  await room.reclaim_host(h2, "ABCDE", []);
  await room.webSocketMessage(h2, frame({ t: "seats", free: 0, jids: "" }));
  const kicked1 = await join(`&rejoin=1&rt=${encodeURIComponent(p1.token)}`);
  const kicked2 = await join(`&rejoin=1&rt=${encodeURIComponent(r2.token)}`);
  check("W-02: kicked pilot's original and chained tokens are revoked",
        kicked1.full && !kicked1.joined && kicked2.full && !kicked2.joined);

  // Mixed-version compatibility: if a seated jid joined from an older build
  // without `rt=...`, bare ?rejoin=1 stays allowed for that room.
  await room.webSocketMessage(h2, frame({ t: "seats", free: 1, jids: "" }));
  const legacy = await join("");  // no &rt=1
  const legacy_jid = String(room.r.next_jid - 1);
  await room.webSocketClose(legacy.se); legacy.se.drop();
  await room.webSocketMessage(h2, frame({ t: "seats", free: 0, jids: legacy_jid }));
  const legacy_rj = await join("&rejoin=1");
  check("W-02: mixed room with legacy non-rt joiner degrades gracefully",
        legacy_rj.joined && !legacy_rj.full);
  await room.webSocketClose(legacy_rj.se); legacy_rj.se.drop();
}

// ---- A second drop (W-02): the host lists a rejoiner's NEW jid -------------
// After a rejoin the host reports the jid the pilot came back on, while the
// pilot's later tokens keep the root of the FIRST jid. A second drop whose
// first attempt is lost leaves the pilot holding a token whose own jid and
// root are both off the host's list, and it is still their seat.
{
  const { room } = await make_room();
  const h = await host(room);
  const join = async (qs) => {
    await room.fetch(new Request("https://room/join?code=ABCDE&ice=%5B%5D" + qs));
    const se = last_pair[1];
    const jf = se.of("joined")[0];
    const out = { joined: !!jf, token: jf && jf.token,
                  jid: jf && String(room.r.next_jid - 1),
                  full: se.of("err").some((f) => f.reason === "room-full") };
    await room.webSocketClose(se); se.drop();  // up over WebRTC, or lost
    return out;
  };
  const rejoin = (token) => join(`&rejoin=1&rt=${encodeURIComponent(token)}`);
  const seats = (free, jids) =>
      room.webSocketMessage(h, frame({ t: "seats", free, jids }));
  const last_join = () => h.of("peer").filter((f) => f.ev === "join").pop();

  const first = await join("&rt=1");
  const visitor = await join("&rt=1");
  await seats(0, first.jid);
  const back = await rejoin(first.token);   // drop 1: back on a new jid
  await seats(0, back.jid);
  check("second drop: the seat is listed under the rejoiner's new jid",
        back.joined && back.jid !== first.jid &&
        JSON.stringify(room.r.seated_jids) === JSON.stringify([back.jid]));

  const lost = await rejoin(back.token);    // drop 2: this attempt is lost
  check("second drop: the first attempt is admitted", lost.joined && !lost.full);
  const ex = await (await room.fetch(new Request(
      `https://room/exists?rejoin=1&rt=${encodeURIComponent(lost.token)}`))).json();
  check("second drop: the retry's token passes /exists and mints TURN",
        ex.full === false && ex.rejoin_ok === true && join_should_mint(ex, true),
        JSON.stringify(ex));
  let retry = await rejoin(lost.token);
  check("second drop: the retry is admitted, flagged a rejoin",
        retry.joined && !retry.full && last_join().rejoin === true,
        JSON.stringify(last_join()));

  // The seated jid's own entry is what ties the chain to the seat, so a run
  // of lost attempts must not prune it, nor grow the record without bound.
  for (let i = 0; i < 8 && retry.joined; i++) retry = await rejoin(retry.token);
  check("second drop: still admitted after a run of lost attempts",
        retry.joined && !retry.full);
  check("second drop: the room record stays bounded",
        Object.keys(room.r.jids).length <= 6, Object.keys(room.r.jids).join(","));

  const stranger = await rejoin(visitor.token);
  check("second drop: a visitor's token is still refused",
        stranger.full && !stranger.joined);
  await seats(0, "");                       // kicked
  const kicked = [await rejoin(back.token),
                  await rejoin(retry.token || lost.token)];
  check("second drop: a kick revokes the whole chain",
        kicked.every((k) => k.full && !k.joined));
}

// ---- A joiner between a host reclaim and its next seats report (W-02) -----
// The reclaim forgets the host's seat list until the host sends it again. A
// join landing in that gap prunes the room record, and must not drop the
// seated pilots' entries just because the list is missing for a moment.
{
  const { room } = await make_room();
  const h = await host(room);
  const join = async (qs) => {
    await room.fetch(new Request("https://room/join?code=ABCDE&ice=%5B%5D" + qs));
    const se = last_pair[1];
    const jf = se.of("joined")[0];
    const out = { joined: !!jf, token: jf && jf.token,
                  jid: jf && String(room.r.next_jid - 1),
                  full: se.of("err").some((f) => f.reason === "room-full") };
    await room.webSocketClose(se); se.drop();
    return out;
  };
  const rejoin = (token) => join(`&rejoin=1&rt=${encodeURIComponent(token)}`);
  const seats = (ws, free, jids) =>
      room.webSocketMessage(ws, frame({ t: "seats", free, jids }));

  // Three pilots. A rejoins once, so its seat is listed under a jid that is
  // not its first; then C's connection flaps until the record holds more
  // entries than the no-list prune keeps.
  const a = await join("&rt=1"), b = await join("&rt=1");
  let c = await join("&rt=1");
  await seats(h, 0, [a.jid, b.jid, c.jid].join(","));
  const a2 = await rejoin(a.token);
  await seats(h, 0, [a2.jid, b.jid, c.jid].join(","));
  const list = [a2.jid, b.jid, c.jid].join(",");
  for (let i = 0; i < 5; i++) c = await rejoin(c.token);
  const a3 = await rejoin(a2.token);        // A drops again, attempt lost

  await room.webSocketClose(h); h.drop();
  const h2 = new FakeWs();
  await room.reclaim_host(h2, "ABCDE", []);
  for (let i = 0; i < 8; i++) await join("&rt=1");  // the gap, crowded
  // A second drop of the host's socket inside the gap must not forget it.
  const h3 = new FakeWs();
  await room.reclaim_host(h3, "ABCDE", []);
  await join("&rt=1");
  await seats(h3, 0, list);

  const a4 = await rejoin(a3.token);
  check("reclaim gap: a seated pilot's retry token survives it",
        a4.joined && !a4.full);
  const b2 = await rejoin(b.token);
  check("reclaim gap: a seated pilot who never dropped keeps theirs",
        b2.joined && !b2.full);
  check("reclaim gap: the room record is back to its bound",
        Object.keys(room.r.jids).length <= 14, Object.keys(room.r.jids).join(","));
  await seats(h3, 0, "");
  const gone = await rejoin(a4.token || a3.token);
  check("reclaim gap: a kick after it still revokes", gone.full && !gone.joined);
}

Date.now = real_now;
console.log(failures ? `${failures} FAILURE(S)` : "ALL PASS");
process.exit(failures ? 1 : 0);
