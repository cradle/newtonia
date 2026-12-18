// Minimal workerd entry used ONLY by test/game_center_workerd_test.mjs to
// exercise verifyGameCenterCred inside real workerd (at wrangler.toml's
// compatibility_date = "2026-06-01") using workerd's actual globalThis.fetch
// and ReadableStream reader against a local HTTP fixture server.
import { verifyGameCenterCred } from "../src/game_center_verify.js";

export default {
  async fetch(request, env) {
    const body = await request.json();
    const port = Number(env.CERT_PORT);
    const fetcher = (url, init) => {
      const u = new URL(url);
      const local = `http://127.0.0.1:${port}${u.pathname}${u.search}`;
      return fetch(local, init);
    };
    const res = await verifyGameCenterCred({}, body.cred, fetcher, body.now);
    return new Response(JSON.stringify({ res }), {
      headers: { "Content-Type": "application/json" },
    });
  },
};
