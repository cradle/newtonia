// PB-D5 family 1 — capacity + slot reopen: a room admits MAX_JOINERS (3)
// joiners, refuses the 4th with room-full, and a slot reopens when its
// joiner disconnects. The host hears {t:"peer",ev:"join"/"leave"} with a
// per-joiner `from` id, and ids are never reused.
import { connect, t, check, finish, host_room, join_room } from "./ws_harness.mjs";

(async () => {
  const { host, code } = await host_room();

  const j1 = await join_room(code);
  const p1 = await host._recvType("peer");
  check("joiner 1 admitted, join event has from", p1 && p1.ev === "join" && !!p1.from);
  check("a fresh join carries no rejoin flag", p1 && p1.rejoin === undefined);
  const j2 = await join_room(code);
  const p2 = await host._recvType("peer");
  const j3 = await join_room(code);
  const p3 = await host._recvType("peer");
  check("joiners 2+3 admitted", p2 && p2.ev === "join" && p3 && p3.ev === "join");
  check("join ids are distinct",
        new Set([p1.from, p2.from, p3.from]).size === 3);

  // 4th join: refused.
  const j4 = await connect("?role=join&code=" + code);
  const err = await j4._recvType("err");
  check("4th joiner refused room-full", err && err.reason === "room-full");

  // Drop joiner 2: host hears leave with ITS id; the slot reopens.
  j2.close();
  const leave = await host._recvType("peer");
  check("leave names the departed id", leave && leave.ev === "leave" &&
        leave.from === p2.from);
  const j5 = await join_room(code);
  const p5 = await host._recvType("peer");
  check("slot reopened for a new joiner", p5 && p5.ev === "join");
  check("reopened slot minted a FRESH id (never reused)",
        p5.from !== p1.from && p5.from !== p2.from && p5.from !== p3.from);

  host.close(); j1.close(); j3.close(); j5.close();

  // Host-reported seats (Room.room_full): a running game's joiners hold no
  // relay socket, so the host's own {t:"seats", free} count is what keeps
  // a fifth player out. A rejoin (?rejoin=1) is exempt.
  const r2 = await host_room();
  r2.host.send(JSON.stringify({ t: "seats", free: 0 }));
  await t(300);
  const jf = await connect("?role=join&code=" + r2.code);
  const ef = await jf._recvType("err");
  check("host reports free=0: fresh join refused room-full",
        ef && ef.reason === "room-full");
  const jr = await connect("?role=join&code=" + r2.code + "&rejoin=1");
  const fr = await jr._recvType("joined");
  check("host reports free=0: a rejoin is still admitted", !!fr);
  const pr = await r2.host._recvType("peer");
  check("the rejoin reaches the host as a join event", pr && pr.ev === "join");
  check("and the host is told the knock was a flagged rejoin", pr && pr.rejoin === true);
  jr.close();
  await t(300);
  r2.host.send(JSON.stringify({ t: "seats", free: 1 }));
  await t(300);
  const j6 = await join_room(r2.code);
  check("host reports free=1: fresh join admitted", !!j6);
  r2.host.close(); j6.close();

  // Seat-bound rejoin tokens (W-02): when the host includes confirmed `jids`
  // in {t:"seats", free, jids} and the seated pilot joined with `&rt=1`, an
  // unauthenticated or forged `?rejoin=1` is refused room-full while the
  // seated pilot's token is admitted and revoked on kick/removal.
  const r3 = await host_room();
  const jp = await connect("?role=join&code=" + r3.code + "&rt=1");
  const fp = await jp._recvType("joined");
  const pp = await r3.host._recvType("peer");
  check("rt=1 join receives a seat-bound token",
        fp && typeof fp.token === "string" && fp.token.length >= 16);
  jp.close();
  await r3.host._recvType("peer");  // leave (WebRTC up, relay socket closed)
  r3.host.send(JSON.stringify({ t: "seats", free: 0, jids: pp.from }));
  await t(300);

  const jbad1 = await connect("?role=join&code=" + r3.code + "&rejoin=1");
  const ebad1 = await jbad1._recvType("err");
  check("token-aware room refuses bare ?rejoin=1",
        ebad1 && ebad1.reason === "room-full");

  const jbad2 = await connect(
      "?role=join&code=" + r3.code +
      "&rejoin=1&rt=00000000-0000-0000-0000-000000000000");
  const ebad2 = await jbad2._recvType("err");
  check("token-aware room refuses forged rejoin token",
        ebad2 && ebad2.reason === "room-full");

  const jok = await connect(
      "?role=join&code=" + r3.code +
      "&rejoin=1&rt=" + encodeURIComponent(fp.token));
  const fok = await jok._recvType("joined");
  const pok = await r3.host._recvType("peer");
  check("token-aware room admits seated pilot's rejoin token",
        fok && typeof fok.token === "string" && pok && pok.rejoin === true);
  jok.close();
  await r3.host._recvType("peer");

  r3.host.send(JSON.stringify({ t: "seats", free: 0, jids: "" }));
  await t(300);
  const jrev = await connect(
      "?role=join&code=" + r3.code +
      "&rejoin=1&rt=" + encodeURIComponent(fok.token));
  const erev = await jrev._recvType("err");
  check("kicked/removed pilot's token is revoked",
        erev && erev.reason === "room-full");
  r3.host.close();

  finish("CAPACITY-TEST-OK");
})();
