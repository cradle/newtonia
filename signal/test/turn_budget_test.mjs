// Unit test for the TURN monthly egress budget: the mint gate must trip
// when the account's measured month-to-date egress crosses the budget, stay
// open when analytics is unconfigured/unreadable (cost cap, not auth gate),
// hold the last verdict across API failures, and query the current UTC
// month for our key. Neither Cloudflare call (the budget reading, the mint)
// may hold a room up: one that never answers counts as failed once its
// limit has passed.
// Run: node test/turn_budget_test.mjs
import {
  turn_budget_gb,
  turn_egress_month_bytes,
  turn_budget_ok,
  turn_budget_cache_reset,
  turn_ice_servers,
  within_ms,
} from "../src/worker.js";

let failures = 0;
function eq(name, a, b) {
  const ok = a === b;
  console.log((ok ? "PASS " : "FAIL ") + name + (ok ? "" : `  (${a} !== ${b})`));
  if (!ok) failures++;
}

const ENV = {
  CF_ACCOUNT_ID: "acct123",
  CF_ANALYTICS_TOKEN: "tok",
  TURN_KEY_ID: "key456",
};

function graphql_response(egressBytesList) {
  return {
    ok: true,
    json: async () => ({
      data: { viewer: { accounts: [{
        callsTurnUsageAdaptiveGroups:
          egressBytesList.map((b) => ({ sum: { egressBytes: b } })),
      }] } },
    }),
  };
}

// ---- turn_budget_gb ----
eq("default budget is 900 GB", turn_budget_gb({}), 900);
eq("TURN_BUDGET_GB overrides", turn_budget_gb({ TURN_BUDGET_GB: "50" }), 50);
eq("garbage override falls back", turn_budget_gb({ TURN_BUDGET_GB: "x" }), 900);

// ---- turn_egress_month_bytes ----
{
  let captured = null;
  const fetcher = async (url, opts) => { captured = { url, opts }; return graphql_response([1e9, 2e9]); };
  const now = new Date("2026-07-18T10:00:00Z");
  const bytes = await turn_egress_month_bytes(ENV, fetcher, now);
  eq("sums all groups", bytes, 3e9);
  eq("queries the graphql endpoint",
     captured.url, "https://api.cloudflare.com/client/v4/graphql");
  const query = JSON.parse(captured.opts.body).query;
  eq("filters our key", query.includes('keyId: "key456"'), true);
  eq("from the first of the UTC month", query.includes('date_geq: "2026-07-01"'), true);
  eq("to today", query.includes('date_leq: "2026-07-18"'), true);
  eq("bearer token sent",
     captured.opts.headers.Authorization, "Bearer tok");
}
eq("unconfigured env reads null",
   await turn_egress_month_bytes({}, async () => graphql_response([0])), null);
eq("http error reads null",
   await turn_egress_month_bytes(ENV, async () => ({ ok: false })), null);
eq("network throw reads null",
   await turn_egress_month_bytes(ENV, async () => { throw new Error("net"); }), null);

// ---- turn_budget_ok ----
const T0 = 1_000_000_000_000;
{
  turn_budget_cache_reset();
  const under = async () => graphql_response([100e9]); // 100 GB
  eq("under budget mints", await turn_budget_ok(ENV, under, T0), true);
  // Within the recheck window the cache answers — even a would-be-over
  // fetcher isn't consulted.
  const over = async () => graphql_response([950e9]);
  eq("cached verdict holds inside the window",
     await turn_budget_ok(ENV, over, T0 + 60 * 1000), true);
  // Past the window the fresh over-budget reading trips the gate.
  eq("over budget trips after recheck",
     await turn_budget_ok(ENV, over, T0 + 16 * 60 * 1000), false);
  // An API failure keeps the tripped verdict (no fail-open flapping).
  const broken = async () => ({ ok: false });
  eq("api failure keeps last (tripped) verdict",
     await turn_budget_ok(ENV, broken, T0 + 32 * 60 * 1000), false);
}
{
  turn_budget_cache_reset();
  // Never measured (unconfigured): the cost cap stays open.
  eq("unmeasured stays open", await turn_budget_ok({}, async () => { throw new Error(); }, T0), true);
}
{
  turn_budget_cache_reset();
  // Custom budget respected.
  const env = { ...ENV, TURN_BUDGET_GB: "50" };
  const at60 = async () => graphql_response([60e9]);
  eq("custom 50 GB budget trips at 60 GB", await turn_budget_ok(env, at60, T0), false);
}

// ---- a call that never answers ----
// What production did on 2026-12-27: the service neither answered nor
// failed, and with no limit the host's request waited until the game gave
// up. `never` is that service; it resolves only when aborted, like fetch.
const LIMIT = 40; // ms, in place of the worker's 2500
function never(calls) {
  return (url, opts) => new Promise((_, reject) => {
    calls.push(opts);
    if (opts && opts.signal)
      opts.signal.addEventListener("abort", () => reject(new Error("aborted")));
  });
}
async function timed(work) {
  const t0 = Date.now();
  const value = await work();
  return { value, ms: Date.now() - t0 };
}
function quiet(work) {   // the worker logs each failed call; keep the run readable
  const log = console.log;
  console.log = () => {};
  return work().finally(() => { console.log = log; });
}

{
  const r = await timed(() => within_ms(LIMIT, async () => "done"));
  eq("within_ms passes an answer through", r.value, "done");
  let threw = "";
  const t0 = Date.now();
  try { await within_ms(LIMIT, () => new Promise(() => {})); }
  catch (e) { threw = e.message; }
  eq("within_ms rejects work that ignores its signal",
     threw, `no answer in ${LIMIT} ms`);
  eq("... at the limit, not later", Date.now() - t0 < 1000, true);
}
{
  const calls = [];
  const r = await quiet(() => timed(
      () => turn_egress_month_bytes(ENV, never(calls), new Date(), LIMIT)));
  eq("a reading that never answers reads null", r.value, null);
  eq("... at the limit", r.ms < 1000, true);
  eq("... and its fetch was given the abort signal",
     calls.length === 1 && calls[0].signal.aborted, true);
  // Headers arrive, the body never does.
  const stalled = async () => ({ ok: true, json: () => new Promise(() => {}) });
  const b = await quiet(() => timed(
      () => turn_egress_month_bytes(ENV, stalled, new Date(), LIMIT)));
  eq("a body that stalls reads null", b.value, null);
  eq("... at the limit", b.ms < 1000, true);
}
{
  turn_budget_cache_reset();
  const calls = [];
  const hung = never(calls);
  // Two hosts arrive together while the reading is out: one asks, the
  // other goes by the last reading at once.
  const first = quiet(() => timed(() => turn_budget_ok(ENV, hung, T0, LIMIT)));
  const second = await timed(() => turn_budget_ok(ENV, hung, T0 + 5, LIMIT));
  eq("a host arriving during a reading does not ask again", calls.length, 1);
  eq("... and is not held up", second.ms < LIMIT, true);
  eq("... and stays open (never measured)", second.value, true);
  const r = await first;
  eq("the host that asked stays open past the limit", r.value, true);
  eq("... at the limit", r.ms < 1000, true);
  // Inside the retry minute nobody asks; after it the next host does.
  await turn_budget_ok(ENV, hung, T0 + 30 * 1000, LIMIT);
  eq("no new reading inside the retry minute", calls.length, 1);
  const under = async () => graphql_response([100e9]);
  eq("a good reading after the retry minute is taken",
     await turn_budget_ok(ENV, under, T0 + 61 * 1000, LIMIT), true);
}
{
  // A tripped budget stays tripped through a reading that never answers.
  turn_budget_cache_reset();
  const over = async () => graphql_response([950e9]);
  eq("over budget trips", await turn_budget_ok(ENV, over, T0, LIMIT), false);
  const r = await quiet(() => timed(
      () => turn_budget_ok(ENV, never([]), T0 + 16 * 60 * 1000, LIMIT)));
  eq("a hung reading keeps the tripped verdict", r.value, false);
}

// ---- the mint ----
// No analytics secrets: the budget stays open without a reading, so only
// the mint's own call is made.
const MINT_ENV = { TURN_KEY_ID: "key456", TURN_API_TOKEN: "turntok" };
function mint_response() {
  return {
    ok: true,
    json: async () => ({ iceServers: {
      urls: ["stun:stun.example:3478", "turn:turn.example:3478"],
      username: "u", credential: "c",
    } }),
  };
}
{
  turn_budget_cache_reset();
  let captured = null;
  const ok = async (url, opts) => { captured = { url, opts }; return mint_response(); };
  const ice = await quiet(() => turn_ice_servers(MINT_ENV, ok, LIMIT));
  eq("mint returns one entry per url", ice.length, 2);
  eq("... carrying the credential",
     ice[1].urls === "turn:turn.example:3478" && ice[1].username === "u" &&
     ice[1].credential === "c", true);
  eq("mint posts to our key", captured.url,
     "https://rtc.live.cloudflare.com/v1/turn/keys/key456/credentials/generate");
  eq("mint is given an abort signal", captured.opts.signal instanceof AbortSignal, true);
}
{
  turn_budget_cache_reset();
  const calls = [];
  const r = await quiet(() => timed(
      () => turn_ice_servers(MINT_ENV, never(calls), LIMIT)));
  eq("a mint that never answers yields no TURN", r.value.length, 0);
  eq("... after two tries", calls.length, 2);
  eq("... each cut off at its limit", r.ms >= 2 * LIMIT - 5 && r.ms < 1000, true);
}
{
  // One hung call, then the service answers: the second try gets TURN.
  turn_budget_cache_reset();
  const calls = [];
  const hung = never(calls);
  const flaky = (url, opts) =>
      calls.length === 0 ? hung(url, opts) : (calls.push(opts), mint_response());
  const ice = await quiet(() => turn_ice_servers(MINT_ENV, flaky, LIMIT));
  eq("a second try after one hung call gets TURN", ice.length, 2);
  eq("... in two calls", calls.length, 2);
}
{
  // An answer that is a refusal is an answer: no second try.
  turn_budget_cache_reset();
  let n = 0;
  const refused = async () => { n++; return { ok: false }; };
  const ice = await quiet(() => turn_ice_servers(MINT_ENV, refused, LIMIT));
  eq("a refused mint yields no TURN", ice.length, 0);
  eq("... without a second try", n, 1);
}
{
  eq("TURN_OFF mints nothing and calls nothing",
     (await turn_ice_servers({ ...MINT_ENV, TURN_OFF: "1" },
                             async () => { throw new Error("called"); })).length, 0);
}

process.exit(failures ? 1 : 0);
