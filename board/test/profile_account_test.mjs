// Profile accounts on leaderboard rows (LEADERBOARD.md, "Profile
// accounts"): a row of a profile platform (Xbox) keeps that player's
// platform account so another verified player of the SAME platform can open
// their profile from the leaderboard. Drives the real Session message
// handler against a real SQLite (d1_sqlite.mjs). The properties:
//
//   - a submit by a profile-platform player stores the account on the row;
//     every other platform's row stores nothing
//   - `top` carries a row's account ONLY to a reader who proved an account
//     on that same platform, and only on that platform's rows
//   - an anonymous reader, a reader of another platform, a reader whose
//     credential is empty and the website snapshot never see one
//   - one viewer verify per connection
//   - a row written before the column existed learns its account when its
//     player next proves who they are (the upsert alone only rewrites a
//     row on a better score)
//
// Run: node test/profile_account_test.mjs
import { Session, ensure_schema, profile_account } from "../src/worker.js";
import { d1_sqlite, clear_rows, sql_get, sql_run } from "./d1_sqlite.mjs";
import { build_nrp } from "./nrp_fixture.mjs";

let failures = 0;
function check(name, cond, detail) {
  console.log((cond ? "PASS " : "FAIL ") + name +
              (cond || detail === undefined ? "" : `  (${detail})`));
  if (!cond) failures++;
}

await ensure_schema(d1_sqlite());

const XBOX = 6, STEAM = 2;
const SEASON = "s1";

function fake_ws() {
  let att = null;
  return {
    sent: [],
    send(s) { this.sent.push(JSON.parse(s)); },
    close() {},
    serializeAttachment(a) { att = JSON.parse(JSON.stringify(a)); },
    deserializeAttachment() { return att; },
    last() { return this.sent[this.sent.length - 1]; },
  };
}

let verifies = 0;
function session() {
  const limits = {
    idFromName: () => "id",
    get: () => ({
      fetch: async (url) => {
        if (String(url).includes("action=verify")) verifies++;
        return { json: async () => ({ allowed: true }) };
      },
    }),
  };
  const r2 = { async put() {}, async delete() {}, async get() { return null; },
               async list() { return { objects: [], truncated: false }; } };
  const s = new Session({}, { DB: d1_sqlite(), REPLAYS: r2, LIMITS: limits,
                              FAKE_VERIFY: "1" });
  s.hydrated = true;
  s.dev = true;  // FAKE_VERIFY answers on a dev host only
  return s;
}

function identity(platform, name) {
  // What FAKE_VERIFY returns: the account derives from the name.
  return { platform, name, verified: true, account: `fake:${name}` };
}

async function top(s, ws, extra = {}) {
  await s.webSocketMessage(ws, JSON.stringify(
      { t: "top", season: SEASON, players: 1, count: 10, ...extra }));
  return ws.last();
}
const row_of = (f, name) => f.rows.find((r) => r.name === name);

// ---- the pure half ----
check("xbox account kept", profile_account(
    { platform: XBOX, account: "xbl:2814660000000001" }) === "2814660000000001");
check("steam account not kept", profile_account(
    { platform: STEAM, account: "steam:7656119" }) === "");
check("an id with anything but letters and digits is not kept",
      profile_account({ platform: XBOX, account: "xbl:12\"}],x" }) === "");
check("an overlong id is not kept", profile_account(
    { platform: XBOX, account: "xbl:" + "1".repeat(33) }) === "");
check("no identity, no account", profile_account(null) === "");

// ---- submit stores it, top gates it ----
clear_rows();
{
  const s = session(), ws = fake_ws();
  await s.finish_submit(ws, build_nrp(
      { game_version: SEASON, run_id: 101n, score: 300 }), identity(XBOX, "XENA"));
  check("xbox submit placed", ws.last().t === "placed", JSON.stringify(ws.last()));
  await s.finish_submit(ws, build_nrp(
      { game_version: SEASON, run_id: 102n, score: 200 }), identity(STEAM, "STEVE"));
  check("steam submit placed", ws.last().t === "placed", JSON.stringify(ws.last()));
  check("the xbox row keeps the account",
        sql_get(`SELECT profile_account AS a FROM scores WHERE run_id = '101'`).a
            === "XENA");
  check("the steam row keeps none",
        sql_get(`SELECT profile_account AS a FROM scores WHERE run_id = '102'`).a
            === "");
}
{
  const s = session(), ws = fake_ws();
  const f = await top(s, ws);
  check("anonymous reader: two rows", f.t === "top" && f.rows.length === 2,
        JSON.stringify(f));
  check("anonymous reader: no account on any row",
        f.rows.every((r) => !("account" in r)), JSON.stringify(f.rows));
}
{
  const s = session(), ws = fake_ws();
  const f = await top(s, ws, { platform: STEAM, name: "SAM", cred: "x" });
  check("steam reader: no account on any row",
        f.rows.every((r) => !("account" in r)), JSON.stringify(f.rows));
}
{
  const s = session(), ws = fake_ws();
  const f = await top(s, ws, { platform: XBOX, name: "XAVIER", cred: "" });
  check("xbox claim with no credential: no account on any row",
        f.rows.every((r) => !("account" in r)), JSON.stringify(f.rows));
}
{
  const s = session(), ws = fake_ws();
  verifies = 0;
  let f = await top(s, ws, { platform: XBOX, name: "XAVIER", cred: "x" });
  check("xbox reader: the xbox row carries its account",
        row_of(f, "XENA") && row_of(f, "XENA").account === "XENA",
        JSON.stringify(f.rows));
  check("xbox reader: the steam row carries none",
        row_of(f, "STEVE") && !("account" in row_of(f, "STEVE")),
        JSON.stringify(f.rows));
  // The verdict holds for the socket: a later list needs no credential,
  // and a second one is not verified again.
  f = await top(s, ws);
  check("xbox reader: still sent on the next list",
        row_of(f, "XENA").account === "XENA", JSON.stringify(f.rows));
  await top(s, ws, { platform: XBOX, name: "XAVIER", cred: "y" });
  check("one viewer verify per connection", verifies === 1, verifies);
  // ...and survives the socket attachment (hibernation).
  const s2 = session();
  s2.hydrated = false;
  f = await top(s2, ws);
  check("xbox reader: restored from the socket after hibernation",
        row_of(f, "XENA").account === "XENA", JSON.stringify(f.rows));
}

// ---- a row from before the column learns its account ----
{
  sql_run(`UPDATE scores SET profile_account = ''`);
  const s = session(), ws = fake_ws();
  // XENA reads the board herself: her own row is filled in.
  let f = await top(s, ws, { platform: XBOX, name: "XENA", cred: "x" });
  check("reading backfills the reader's own row",
        row_of(f, "XENA").account === "XENA", JSON.stringify(f.rows));
  sql_run(`UPDATE scores SET profile_account = ''`);
  const s2 = session(), ws2 = fake_ws();
  await s2.webSocketMessage(ws2, JSON.stringify(
      { t: "qualify", season: SEASON, players: 1, score: 10,
        platform: XBOX, name: "XENA", cred: "x" }));
  check("a verified qualify backfills too",
        sql_get(`SELECT profile_account AS a FROM scores WHERE run_id = '101'`).a
            === "XENA");
  check("...and leaves other players' rows alone",
        sql_get(`SELECT profile_account AS a FROM scores WHERE run_id = '102'`).a
            === "");
}

console.log(failures ? `${failures} FAILURE(S)` : "ALL PASS");
process.exit(failures ? 1 : 0);
