// Protocol test for verifyGameCenterCred on REAL workerd (`wrangler dev`) at
// compatibility_date = "2026-06-01" (W-01, PR #670 review): exercises workerd's
// actual globalThis.fetch(..., { redirect: "manual" }), ReadableStream body
// reader, and WebCrypto RSA-SHA256 verification against a local HTTP server.
// Catches workerd-specific fetch option rejections (e.g. `redirect: "error"`
// throwing TypeError without the fetch_redirect_error compat flag) that unit
// tests with a mock fetcher cannot see.
//
// Run from signal/: node test/game_center_workerd_test.mjs
import http from "node:http";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import { fileURLToPath } from "node:url";
import { spawn, spawnSync } from "node:child_process";
import { generateKeyPairSync, createSign } from "node:crypto";
import { BUNDLE_ID, MAX_CERT_BYTES } from "../src/game_center_verify.js";

const testDir = path.dirname(fileURLToPath(import.meta.url));
const signalDir = path.resolve(testDir, "..");
const repoDir = path.resolve(signalDir, "..");

let failures = 0;
function eq(name, a, b) {
  const ok = a === b;
  console.log((ok ? "PASS " : "FAIL ") + name + (ok ? "" : `  (${a} !== ${b})`));
  if (!ok) failures++;
}

function readCompatDate(tomlPath) {
  const txt = fs.readFileSync(tomlPath, "utf8");
  const m = txt.match(/^\s*compatibility_date\s*=\s*"([^"]+)"/m);
  return m ? m[1] : null;
}

const testCompat = readCompatDate(path.join(testDir, "gc_workerd.toml"));
const signalCompat = readCompatDate(path.join(signalDir, "wrangler.toml"));
const boardCompat = readCompatDate(path.join(repoDir, "board", "wrangler.toml"));
eq("gc_workerd.toml compat date matches signal/wrangler.toml", testCompat, signalCompat);
eq("gc_workerd.toml compat date matches board/wrangler.toml", testCompat, boardCompat);

function derLen(n) {
  if (n < 128) return Buffer.from([n]);
  const bytes = [];
  while (n > 0) { bytes.unshift(n & 0xff); n = Math.floor(n / 256); }
  return Buffer.from([0x80 | bytes.length, ...bytes]);
}
function tlv(tag, value) {
  return Buffer.concat([Buffer.from([tag]), derLen(value.length), value]);
}
function seq(...parts) { return tlv(0x30, Buffer.concat(parts)); }
function fakeCert(spkiDer) {
  const serial = tlv(0x02, Buffer.from([0x01]));
  const empty = seq(Buffer.alloc(0));
  const tbs = seq(serial, empty, empty, empty, empty, spkiDer);
  const sigVal = tlv(0x03, Buffer.from([0x00]));
  return seq(tbs, empty, sigVal);
}
function uint64BE(n) {
  const b = Buffer.alloc(8);
  b.writeBigUInt64BE(BigInt(n));
  return b;
}

const { publicKey, privateKey } = generateKeyPairSync("rsa", { modulusLength: 2048 });
const CERT = fakeCert(publicKey.export({ type: "spki", format: "der" }));
const TPID = "T:9988776655";
const SALT = Buffer.from("c2FsdHNhbHRzYWx0", "utf8");
const TS = 1750000000000;

function makeCred(pkPath) {
  const payload = Buffer.concat([
    Buffer.from(TPID, "utf8"),
    Buffer.from(BUNDLE_ID, "utf8"),
    uint64BE(TS),
    SALT,
  ]);
  const sig = createSign("RSA-SHA256").update(payload).sign(privateKey).toString("base64");
  return JSON.stringify({
    pk: `https://static.gc.apple.com${pkPath}`,
    salt: SALT.toString("base64"),
    ts: TS,
    gpid: "",
    tpid: TPID,
    bid: BUNDLE_ID,
    sig,
  });
}

let redirect_followed = false;
let oversize_chunks_written = 0;

const server = http.createServer((req, res) => {
  if (req.url === "/public-key/good.cer") {
    res.writeHead(200, { "Content-Type": "application/pkix-cert" });
    res.end(CERT);
    return;
  }
  if (req.url === "/public-key/target-after-redirect.cer") {
    redirect_followed = true;
    res.writeHead(200, { "Content-Type": "application/pkix-cert" });
    res.end(CERT);
    return;
  }
  if (req.url === "/public-key/redirect.cer") {
    res.writeHead(302, { Location: "/public-key/target-after-redirect.cer" });
    res.end();
    return;
  }
  if (req.url === "/public-key/oversize.cer") {
    res.writeHead(200, { "Content-Type": "application/octet-stream" });
    const chunk = Buffer.alloc(4096, 0x30);
    const iv = setInterval(() => {
      if (res.destroyed || oversize_chunks_written >= 16) {
        clearInterval(iv);
        try { res.end(); } catch (e) {}
        return;
      }
      oversize_chunks_written++;
      res.write(chunk);
    }, 5);
    req.on("close", () => clearInterval(iv));
    return;
  }
  res.writeHead(404);
  res.end();
});

await new Promise((r) => server.listen(0, "127.0.0.1", r));
const certPort = server.address().port;
const workerPort = Number(process.env.GC_WORKERD_PORT) || 8794;
const persistDir = fs.mkdtempSync(path.join(os.tmpdir(), "nw-gc-workerd-"));

const isWin = process.platform === "win32";
const nodeBinDir = path.dirname(process.execPath);
const npxPath = path.join(nodeBinDir, isWin ? "npx.cmd" : "npx");
const npxCmd = fs.existsSync(npxPath) ? npxPath : (isWin ? "npx.cmd" : "npx");
const childEnv = {
  ...process.env,
  PATH: `${nodeBinDir}${path.delimiter}${process.env.PATH || ""}`,
};
const wranglerArgs = [
  "-y", "wrangler@4", "dev",
  "--config", "test/gc_workerd.toml",
  "--local", "--port", String(workerPort),
  "--persist-to", persistDir,
  "--var", `CERT_PORT:${certPort}`,
];
const proc = isWin
  ? spawn("cmd.exe", ["/d", "/s", "/c", npxCmd, ...wranglerArgs], {
      cwd: signalDir,
      env: childEnv,
      stdio: ["ignore", "pipe", "pipe"],
    })
  : spawn(npxCmd, wranglerArgs, {
      cwd: signalDir,
      env: childEnv,
      detached: true,
      stdio: ["ignore", "pipe", "pipe"],
    });
let log = "";
proc.stdout.on("data", (d) => { log += d.toString(); });
proc.stderr.on("data", (d) => { log += d.toString(); });

async function waitReady() {
  for (let i = 0; i < 60; i++) {
    if (proc.exitCode !== null)
      throw new Error(`wrangler dev exited early (${proc.exitCode}):\n${log}`);
    try {
      const r = await fetch(`http://127.0.0.1:${workerPort}/`, {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ cred: "", now: TS }),
        signal: AbortSignal.timeout(1500),
      });
      if (r.ok) return;
    } catch (e) {}
    await new Promise((r) => setTimeout(r, 500));
  }
  throw new Error(`wrangler dev never became ready:\n${log}`);
}

async function callWorker(cred) {
  const r = await fetch(`http://127.0.0.1:${workerPort}/`, {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({ cred, now: TS }),
    signal: AbortSignal.timeout(10000),
  });
  return (await r.json()).res;
}

try {
  await waitReady();

  const ok = await callWorker(makeCred("/public-key/good.cer"));
  eq("workerd fetch verifies genuine 200 DER cert",
     JSON.stringify(ok),
     JSON.stringify({ identifier: TPID, idKind: "teamPlayerID", hash: "SHA-256" }));

  const redir = await callWorker(makeCred("/public-key/redirect.cer"));
  eq("workerd fetch refuses 302 redirect", redir, null);
  eq("workerd fetch never follows 302 Location target", redirect_followed, false);

  const big = await callWorker(makeCred("/public-key/oversize.cer"));
  eq(`workerd stream reader rejects >${MAX_CERT_BYTES} B response`, big, null);
} finally {
  if (proc.pid && proc.exitCode === null) {
    if (isWin) {
      try { spawnSync("taskkill", ["/T", "/F", "/PID", String(proc.pid)]); } catch (e) {}
    } else {
      try { process.kill(-proc.pid, "SIGTERM"); } catch (e) {}
      try { proc.kill("SIGTERM"); } catch (e) {}
    }
  }
  await new Promise((r) => {
    if (proc.exitCode !== null) return r();
    proc.once("exit", r);
    setTimeout(r, 2000);
  });
  server.close();
  try { fs.rmSync(persistDir, { recursive: true, force: true }); } catch (e) {}
}

console.log(failures ? `${failures} FAILURE(S)` : "GAME-CENTER-WORKERD-OK");
process.exit(failures ? 1 : 0);
