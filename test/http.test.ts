// The bridge's HTTP listener (bridge/http.c) in the real bridge: http_driver.c is bridge_test.c's
// --serve with the HTTP listener registered and the fake liveview publishing the committed clip.
// Section 2 of the multi-viewer plan is the specification; every "host test that must bite" of
// package WP2 is a test here.
import assert from "node:assert/strict";
import { execFileSync, spawn, type ChildProcess } from "node:child_process";
import { once } from "node:events";
import { existsSync, mkdirSync, mkdtempSync, openSync, readFileSync, renameSync, rmSync, writeFileSync } from "node:fs";
import { connect, createServer, type AddressInfo } from "node:net";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { setTimeout as pause } from "node:timers/promises";
import { fileURLToPath } from "node:url";
import { hello, Reader, type Incoming } from "../web/wire.ts";
import contract from "../contract.json" with { type: "json" };
import { linuxC } from "../../../host/testing.ts";

const { after, before, test } = linuxC;

const HERE = dirname(fileURLToPath(import.meta.url));
const MOD = resolve(HERE, "..");
const ROOT = resolve(HERE, "../../..");
const TMP = mkdtempSync(join(tmpdir(), "screencast-http-"));
const BIN = join(TMP, "http_driver");
const SLOW = join(TMP, "slow_reader");
const ASSET = join(MOD, "assets/viewer.html");
const CLIP = join(HERE, "fixtures/clip.h264");
const loop = "127.0.0.1";

/** TG_TEST_SANITIZE=thread|address builds the bridge with that sanitizer (thread: run under `setarch -R`);
 *  every bridge's stderr goes to TMP/san.err and the last test fails on a report in it. */
const SAN = process.env.TG_TEST_SANITIZE;
if (SAN) {
  process.env.TSAN_OPTIONS = "history_size=4:second_deadlock_stack=1";
  process.env.ASAN_OPTIONS = "detect_leaks=1";
  process.env.UBSAN_OPTIONS = "print_stacktrace=1";
}
const STDIO: "ignore" | ["ignore", "ignore", number] = SAN ? ["ignore", "ignore", openSync(join(TMP, "san.err"), "a")] : "ignore";

before(() => {
  const san = SAN === "thread" ? ["-g", "-fsanitize=thread"] : SAN === "address" ? ["-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined"] : [];
  const b = resolve(HERE, "../bridge");
  execFileSync("cc", [...san, "-O1", "-Wall", "-Wextra", "-Werror", "-std=gnu11", "-pthread", "-I", b,
    "-I", resolve(HERE, "../gen"), "-I", join(ROOT, "device/sdk"), "-o", BIN,
    resolve(HERE, "http_driver.c"), join(b, "fanout.c"), join(b, "net.c"), join(b, "net_ask.c"), join(b, "http.c"), join(b, "audience.c"), join(b, "rate.c")],
    { stdio: "inherit" });
  execFileSync("cc", ["-O1", "-Wall", "-Wextra", "-Werror", "-std=gnu11", "-o", SLOW, resolve(HERE, "slow_reader.c")], { stdio: "inherit" });
});
after(() => rmSync(TMP, { recursive: true, force: true }));

const reserve = async () => {
  const s = createServer().listen(0, loop);
  await once(s, "listening");
  return s;
};
const freePorts = async (n: number) => {
  const s = await Promise.all(Array.from({ length: n }, reserve));
  const ports = s.map((x) => (x.address() as AddressInfo).port);
  await Promise.all(s.map(async (x) => { const closed = once(x, "close"); x.close(); await closed; }));
  return ports;
};

interface Goggles {
  dir: string;
  port: number;
  http: number;
  proc: ChildProcess;
  exited: Promise<unknown[]>;
  log: () => string;
  status: () => string;
  portal: () => string;
  saveHttp: (port: number) => void;
  until: (why: string, ok: () => boolean, ms?: number) => Promise<void>;
  stop: () => Promise<void>;
}

let runs = 0;
/** A bridge serving the network on loopback, with the HTTP listener on its own port. `network` is
 *  the Network mod's status text after the link lines (for portal=). */
async function bridge(o: { network?: string; httpPort?: number; extra?: string; env?: Record<string, string> } = {}): Promise<Goggles> {
  const dir = join(TMP, `run${runs++}`);
  mkdirSync(join(dir, "network"), { recursive: true });
  const [port, http] = await freePorts(2);
  const conf = join(dir, "screencast.conf");
  const saveHttp = (p: number) => {
    writeFileSync(`${conf}.tmp`, `port=${port}\ndiscovery=0\nhttp_port=${p}\n`);
    renameSync(`${conf}.tmp`, conf);
  };
  if (o.httpPort) saveHttp(o.httpPort);
  else saveHttp(http);
  if (o.extra) writeFileSync(join(dir, "net_extra"), o.extra);
  const network = join(dir, "network.sh");
  writeFileSync(network, `#!/bin/sh
case "$1" in
 status) printf 'state=up\\ninterface=lo\\naddress=127.0.0.1\\nlink=wifi\\nmode=ap\\npid=22\\nstart=33\\n${o.network ?? ""}'; [ -f "${dir}/net_extra" ] && cat "${dir}/net_extra"; echo configured=ap;;
 *) echo "$*" >> "$TG_RUN_DIR/unexpected"; exit 1;;
esac\n`, { mode: 0o700 });
  const env = { ...process.env, TG_CONFIG_FILE: conf, TG_NETWORK_BIN: network, TG_RUN_ROOT: dir, TG_RUN_DIR: dir, TG_LAUNCHED_BY: "menu",
    TG_TEST_HTTP: "1", TG_TEST_CLIP: CLIP, TG_VIEWER_FILE: ASSET, TG_TEST_PERIOD_US: "20000", ...o.env };
  const proc = spawn(BIN, ["--serve"], { env, stdio: STDIO });
  const exited = once(proc, "exit");
  const logPath = join(dir, "bridge.log");
  const log = () => (existsSync(logPath) ? readFileSync(logPath, "utf8") : "no log");
  const until = async (why: string, ok: () => boolean, ms = 5000) => {
    const end = Date.now() + ms;
    while (!ok() && Date.now() < end) await pause(20);
    assert.ok(ok(), `${why}: ${log()}`);
  };
  const g: Goggles = {
    dir, port, http, proc, exited, log, until, saveHttp,
    status: () => (existsSync(join(dir, "status")) ? readFileSync(join(dir, "status"), "utf8") : ""),
    portal: () => { const f = join(dir, contract.network_api.portal_entry); return existsSync(f) ? readFileSync(f, "utf8") : ""; },
    stop: async () => {
      if (proc.exitCode === null && proc.signalCode === null) proc.kill("SIGTERM");
      await exited;
    },
  };
  await until("startup", () => existsSync(join(dir, "ready")));
  return g;
}

async function withBridge<T>(fn: (g: Goggles) => Promise<T>, o: Parameters<typeof bridge>[0] = {}): Promise<T> {
  const g = await bridge(o);
  try {
    return await fn(g);
  } finally {
    await g.stop();
  }
}

interface Raw { data: Buffer; closed: boolean; ms: number }
/** Sends bytes, collects what comes back until the peer closes or `ms` passes. */
async function raw(port: number, send: string | Buffer | ((write: (b: string | Buffer) => void) => Promise<void>), ms = 4000): Promise<Raw> {
  const s = connect(port, loop);
  const chunks: Buffer[] = [];
  const t0 = Date.now();
  s.on("data", (b: Buffer) => chunks.push(b));
  s.on("error", () => {});
  let closedAt = 0;
  const closed = new Promise<boolean>((ok) => { s.on("close", () => { closedAt = Date.now(); ok(true); }); setTimeout(() => ok(false), ms); });
  await once(s, "connect");
  if (typeof send === "function") await send((b) => { if (!s.destroyed) s.write(b); });
  else s.write(send);
  const c = await closed;
  const out = { data: Buffer.concat(chunks), closed: c, ms: (closedAt || Date.now()) - t0 };
  s.destroy();
  return out;
}

interface Answer { status: number; headers: Map<string, string>; body: Buffer; text: string; head: string }
function parse(r: Raw): Answer {
  const at = r.data.indexOf("\r\n\r\n");
  assert.ok(at > 0, `an answer: ${JSON.stringify(r.data.toString("latin1").slice(0, 200))}`);
  const head = r.data.subarray(0, at).toString("latin1");
  const [first, ...lines] = head.split("\r\n");
  const headers = new Map(lines.map((l) => [l.slice(0, l.indexOf(":")).toLowerCase(), l.slice(l.indexOf(":") + 1).trim()] as const));
  const body = r.data.subarray(at + 4);
  return { status: Number(first.split(" ")[1]), headers, body, text: body.toString("utf8"), head };
}

const request = (target: string, o: { method?: string; host?: string | null; origin?: string; extra?: string[]; version?: string } = {}, port = 0) =>
  [`${o.method ?? "GET"} ${target} ${o.version ?? "HTTP/1.1"}`,
    ...(o.host === null ? [] : [`Host: ${o.host ?? `${loop}:${port}`}`]),
    ...(o.origin !== undefined ? [`Origin: ${o.origin}`] : []), ...(o.extra ?? []), "", ""].join("\r\n");

async function get(g: Goggles, target: string, o: Parameters<typeof request>[1] = {}): Promise<Answer> {
  return parse(await raw(g.http, request(target, o, g.http)));
}

const alwaysHeaders = (a: Answer) => {
  assert.equal(a.headers.get("cache-control"), "no-store");
  assert.equal(a.headers.get("x-content-type-options"), "nosniff");
  assert.equal(a.headers.get("connection"), "close");
};

/** A GET /cast/stream (or /cast/live.h264) kept open: what arrives so far. */
async function watch(g: Goggles, target: string, nonce = 7) {
  const s = connect(g.http, loop);
  const chunks: Buffer[] = [];
  s.on("data", (b: Buffer) => chunks.push(b));
  s.on("error", () => {});
  const closed = once(s, "close");
  await once(s, "connect");
  s.write(request(target, {}, g.http));
  const all = () => Buffer.concat(chunks);
  const body = () => { const b = all(); const at = b.indexOf("\r\n\r\n"); return at < 0 ? Buffer.alloc(0) : b.subarray(at + 4); };
  const records = () => {
    const out: Incoming[] = [];
    out.push(...new Reader(nonce).push(new Uint8Array(body())));
    return out;
  };
  return {
    all, body, records, closed, destroy: () => s.destroy(),
    until: async (why: string, ok: () => boolean, ms = 5000) => {
      const end = Date.now() + ms;
      while (!ok() && Date.now() < end) await pause(20);
      assert.ok(ok(), `${why}: ${g.log()}`);
    },
  };
}

const NUMERIC = ["wire", "w", "h", "fps", "viewers", "viewers_max"] as const;
function checkCast(text: string): Record<string, unknown> {
  const j = JSON.parse(text) as Record<string, unknown>;
  assert.deepEqual(Object.keys(j), ["app", "version", "wire", "state", "source", "codec", "picture", "w", "h", "fps", "viewers", "viewers_max", "usb", "stream", "raw"]);
  assert.equal(j.app, "screencast");
  assert.equal(j.version, (JSON.parse(readFileSync(join(MOD, "mod.json"), "utf8")) as { version: string }).version,
    "http.h's TG_HTTP_APP_VERSION follows mod.json");
  assert.equal(j.stream, "/cast/stream");
  assert.equal(j.raw, "/cast/live.h264");
  for (const k of NUMERIC) assert.ok(Number.isInteger(j[k]) && (j[k] as number) >= 0, k);
  assert.ok(j.state === "idle" || j.state === "live");
  assert.ok(j.source === null || j.source === "h264" || j.source === "nv12" || j.source === "mjpeg");
  assert.ok(j.picture === null || j.picture === "liveview" || j.picture === "drone" || j.picture === "analog");
  assert.equal(j.picture === null, j.source === null);
  const codecOf: Record<string, string> = { h264: "h264", nv12: "nv12", mjpeg: "jpeg" };
  assert.equal(j.codec, j.source === null ? null : codecOf[j.source as string], "codec names what viewers get now");
  assert.equal(typeof j.usb, "boolean");
  assert.equal(j.state === "live", j.source !== null);
  return j;
}

test("GET / is the viewer page byte for byte, with the plan's headers and no CORS without an Origin", async () => {
  await withBridge(async (g) => {
    const a = await get(g, "/");
    assert.equal(a.status, 200);
    assert.equal(a.headers.get("content-type"), "text/html; charset=utf-8");
    assert.equal(a.headers.get("content-length"), String(readFileSync(ASSET).length));
    assert.ok(a.body.equals(readFileSync(ASSET)));
    alwaysHeaders(a);
    assert.equal(a.headers.has("access-control-allow-origin"), false);
    const q = await get(g, "/?x=1");
    assert.ok(q.body.equals(readFileSync(ASSET)), "a query does not change the route");
  });
});

test("GET /api/ping echoes a number and answers the bridge's clock; a malformed t is 400", async () => {
  await withBridge(async (g) => {
    const a = await get(g, "/api/ping?t=123456789012");
    assert.equal(a.status, 200);
    assert.equal(a.headers.get("content-type"), "application/json");
    alwaysHeaders(a);
    const j = JSON.parse(a.text) as { t: number; device_us: number };
    assert.equal(j.t, 123456789012);
    assert.ok(j.device_us > 0);
    assert.equal(JSON.parse((await get(g, "/api/ping")).text).t, 0, "absent: 0");
    for (const bad of ["t=abc", "t=1x", "t=", "t=-5", "t=99999999999999999999999", "t=9007199254740993"]) {
      assert.equal((await get(g, `/api/ping?${bad}`)).status, 400, bad);
    }
    assert.equal(JSON.parse((await get(g, "/api/ping?x=1&t=7&t=8")).text).t, 7, "the first t");
  });
});

test("/api/cast is valid JSON in every state and tells the truth: idle, one viewer of each kind, refused, ended", async () => {
  await withBridge(async (g) => {
    const idle = checkCast((await get(g, "/api/cast")).text);
    assert.deepEqual([idle.state, idle.source, idle.w, idle.h, idle.fps, idle.viewers, idle.viewers_max, idle.usb], ["idle", null, 0, 0, 0, 0, 4, false]);

    const web = await watch(g, "/cast/stream?nonce=7");
    await web.until("INFO", () => web.records().some((r) => r.type === "info"));
    const live = checkCast((await get(g, "/api/cast")).text);
    const info = web.records().find((r) => r.type === "info");
    assert.ok(info?.type === "info");
    assert.deepEqual([live.state, live.source, live.viewers, live.usb], ["live", "h264", 1, false]);
    assert.deepEqual([live.w, live.h, live.fps], [info.info.w, info.info.h, info.info.fps], "the true shape of the source");
    assert.ok((live.w as number) > 0 && (live.fps as number) > 0);

    const tcp = connect(g.port, loop);
    await once(tcp, "connect");
    tcp.write(hello(9, { format: "h264" }));
    await pause(300);
    assert.equal(checkCast((await get(g, "/api/cast")).text).viewers, 2, "a TCP viewer counts too");
    tcp.destroy();
    web.destroy();
    await pause(300);
    const after = checkCast((await get(g, "/api/cast")).text);
    assert.equal(after.viewers, 0);
    assert.equal(after.usb, false);
    // no viewer: the source lingers, so the shape may still show; either way the document is valid
    await pause(2600);
    assert.deepEqual([checkCast((await get(g, "/api/cast")).text).state], ["idle"], "the source closed after linger_ms");
  });
});

test("a Host that is not the link's address is 421, with or without a port; nothing after it", async () => {
  await withBridge(async (g) => {
    for (const h of [loop, `${loop}:${g.http}`, `${loop}:1`, `${loop}:65535`]) assert.equal((await get(g, "/api/ping", { host: h })).status, 200, h);
    for (const h of ["localhost", `localhost:${g.http}`, "127.0.0.2", `${loop}.evil.example`, `${loop}.`, `${loop}:`, `${loop}:80x`, `${loop}:123456`,
      `${loop} x`, `${loop}:80:80`, `evil.example/${loop}`, `${loop}@evil.example`, "", "[::1]"]) {
      const a = await get(g, "/api/ping", { host: h });
      assert.equal(a.status, 421, JSON.stringify(h));
      alwaysHeaders(a);
    }
    assert.equal((await get(g, "/api/ping", { host: null })).status, 421, "no Host at all");
    assert.equal((await get(g, "/api/ping", { host: `${loop}:1`, extra: ["Host: evil.example"] })).status, 400, "two Host lines");
    assert.equal((await get(g, "/api/ping", { host: loop.toUpperCase() })).status, 200);
  });
});

test("anything but GET is 405 (OPTIONS included), an unknown path is 404, a malformed head is 400", async () => {
  await withBridge(async (g) => {
    for (const method of ["POST", "PUT", "DELETE", "OPTIONS", "HEAD", "PATCH", "CONNECT", "get"]) {
      const a = await get(g, "/api/cast", { method, origin: "https://x.example" });
      assert.equal(a.status, method === "get" ? 400 : 405, method);
      alwaysHeaders(a);
    }
    for (const p of ["/nothing", "/api", "/api/cast/", "//", "/cast", "/api/cast%00", "/%2e%2e/etc/passwd", "/cast/live.h265"]) {
      assert.equal((await get(g, p)).status, 404, p);
    }
    const bad = [
      "GET /api/cast\r\nHost: 127.0.0.1\r\n\r\n",
      "GET /api/cast HTTP/2.0\r\nHost: 127.0.0.1\r\n\r\n",
      "GET  /api/cast HTTP/1.1\r\n\r\n",
      "GET api/cast HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n",
      "GET /api/cast HTTP/1.1\r\n Host: 127.0.0.1\r\n\r\n",
      "GET /api/cast HTTP/1.1\r\nHost : 127.0.0.1\r\n\r\n",
      "GET /api/cast HTTP/1.1\r\nHost: 127.0.0.1\nX: y\r\n\r\n",
      "GET /api/cast HTTP/1.1\r\nHost: 127.0.0.1\rX: y\r\n\r\n",
      "GET /api/cast HTTP/1.1\r\nHost: 127.0.0.1\r\nNoColon\r\n\r\n",
      "GET /api/cast HTTP/1.1\r\nHost: 127.0.0.1\x00\r\n\r\n",
      "GET /a\x01b HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n",
      "\r\n\r\n",
      "GET /api/cast HTTP/1.1\r\nHost: 127.0.0.1\r\nOrigin: https://a\r\nOrigin: https://b\r\n\r\n",
    ];
    for (const b of bad) {
      const r = await raw(g.http, b);
      assert.equal(parse(r).status, 400, JSON.stringify(b));
    }
    const oversized = await raw(g.http, request(`/${"a".repeat(300)}`, { host: loop }));
    assert.equal(parse(oversized).status, 400, "a target over its limit");
    const old = parse(await raw(g.http, request("/api/cast", { host: loop, version: "HTTP/1.0" })));
    assert.equal(old.status, 200, "HTTP/1.0 is served too");
  });
});

test("CORS: https:// anything and http://localhost or 127.0.0.1 with any port are echoed with Vary; nothing else", async () => {
  await withBridge(async (g) => {
    const echoed = ["https://x.example", "https://dmitrii-galantsev.github.io", "https://1.2.3.4:8443", "http://localhost", "http://localhost:5173", "http://127.0.0.1",
      "http://127.0.0.1:47802", "http://localhost:1"];
    const refused = ["http://evil.example", "http://localhost.evil.example", "http://localhost.evil.example:80", "http://127.0.0.1.evil.example", "http://localhostx",
      "http://localhost:", "http://localhost:80x", "http://localhost:123456", "http://localhost/", "http://localhost:80/path", "http://127.0.0.10", "http://[::1]:80",
      "https://", "http://", "null", "", "HTTPS://x.example", "HTTP://localhost", "ftp://localhost", "file://", "http://evil.example#https://x",
      `https://${"a".repeat(260)}`];
    for (const origin of echoed) {
      const a = await get(g, "/api/ping?t=1", { origin });
      assert.equal(a.headers.get("access-control-allow-origin"), origin, origin);
      assert.equal(a.headers.get("vary"), "Origin");
    }
    for (const origin of refused) {
      const a = await get(g, "/api/ping?t=1", { origin });
      assert.equal(a.status, 200);
      assert.equal(a.headers.has("access-control-allow-origin"), false, JSON.stringify(origin));
      assert.equal(a.headers.has("vary"), false);
    }
    for (const path of ["/api/cast", "/", "/nothing"]) {
      assert.equal((await get(g, path, { origin: "https://x.example" })).headers.get("access-control-allow-origin"), "https://x.example", path);
    }
    // an Origin with a control character is no Origin: the head is malformed, nothing is echoed
    const r = await raw(g.http, `GET /api/ping HTTP/1.1\r\nHost: ${loop}\r\nOrigin: https://x\x01y\r\n\r\n`);
    const a = parse(r);
    assert.equal(a.headers.has("access-control-allow-origin"), false);
    // a header injected through an Origin cannot start a line of its own
    const inj = parse(await raw(g.http, `GET /api/ping HTTP/1.1\r\nHost: ${loop}\r\nOrigin: https://x.example\r\nX-Evil: 1\r\n\r\n`));
    assert.equal(inj.headers.has("x-evil"), false);
    const lf = parse(await raw(g.http, `GET /api/ping HTTP/1.1\r\nHost: ${loop}\r\nOrigin: https://x\nSet-Cookie: a=b\r\n\r\n`));
    assert.equal(lf.status, 400);
    assert.ok(!lf.head.includes("Set-Cookie"));
  });
});

test("a head over http_head_bytes (2048) or slower than http_head_ms (2 s) is closed without an answer", async () => {
  await withBridge(async (g) => {
    const exact = request("/api/ping", { host: loop, extra: [`X-Pad: ${"a".repeat(2048 - request("/api/ping", { host: loop, extra: ["X-Pad: "] }).length)}`] });
    assert.equal(exact.length, 2048);
    assert.equal(parse(await raw(g.http, exact)).status, 200, "a head of exactly 2048 bytes is served");
    for (const extra of [2049, 4096, 100000]) {
      const big = request("/api/ping", { host: loop, extra: [`X-Pad: ${"a".repeat(extra)}`] });
      const r = await raw(g.http, big);
      assert.equal(r.data.length, 0, `${big.length} bytes: no answer`);
      assert.ok(r.closed);
    }
    const noEnd = await raw(g.http, `GET /api/ping HTTP/1.1\r\nHost: ${loop}\r\nX-Pad: ${"a".repeat(2100)}`);
    assert.equal(noEnd.data.length, 0, "no terminator and over the limit");
    const stalled = await raw(g.http, `GET /api/ping HTTP/1.1\r\nHost: ${loop}\r\n`, 5000);
    assert.equal(stalled.data.length, 0);
    assert.ok(stalled.closed && stalled.ms >= 1800 && stalled.ms < 3000, `closed after about 2 s: ${stalled.ms} ms`);
    // one absolute deadline: a drip that keeps the head alive does not extend it
    const drip = await raw(g.http, async (w) => {
      w(`GET /api/ping HTTP/1.1\r\nHost: ${loop}\r\n`);
      for (let i = 0; i < 12; i++) { await pause(300); w("X-Drip: 1\r\n"); }
      w("\r\n");
    }, 6000);
    assert.equal(drip.data.length, 0, "a head that takes longer than 2 s in all gets no answer");
    assert.ok(drip.ms < 2800, `closed at the deadline: ${drip.ms} ms`);
    assert.equal((await get(g, "/api/ping")).status, 200, "the listener still serves");
  });
});

test("200 garbage connections leave the listener serving: slots are returned", async () => {
  await withBridge(async (g) => {
    const junk = [Buffer.from([0, 1, 2, 3]), "GET", "\r\n\r\n", "POST /x HTTP/1.1\r\n\r\n", Buffer.alloc(3000, 0x41), "\x16\x03\x01\x02\x00\x01\x00\x01\xfc\x03\x03", "GET / HTTP/1.1\r\nHost: x\r\n\r\n"];
    const one = async (i: number) => {
      const s = connect(g.http, loop);
      s.on("error", () => {});
      s.resume();
      await Promise.race([once(s, "connect"), pause(2000)]);
      if (i % 4 === 0) return void s.destroy();
      s.write(junk[i % junk.length]);
      // these are answered or closed by the bridge at once: wait for it, so a slot that is not given back shows
      if ([2, 3, 4, 6].includes(i % junk.length)) {
        const t0 = Date.now();
        while (!s.destroyed && Date.now() - t0 < 3000) await pause(5);
      }
      s.destroy();
    };
    for (let i = 0; i < 200; i += 20) await Promise.all(Array.from({ length: 20 }, (_, k) => one(i + k)));
    await pause(300);
    assert.equal((await get(g, "/api/ping?t=1")).status, 200);
    // 40 connections that say nothing at once: only client_slots (8) are held, the rest are closed
    const idle = await Promise.all(Array.from({ length: 40 }, async () => {
      const s = connect(g.http, loop);
      s.on("error", () => {});
      await once(s, "connect").catch(() => {});
      return s;
    }));
    await pause(400);
    const closedEarly = idle.filter((s) => s.destroyed || s.readableEnded).length;
    assert.ok(closedEarly >= 20, `connections over the slots are dropped at once: ${closedEarly}`);
    for (const s of idle) s.destroy();
    await pause(400);
    const six = await Promise.all(Array.from({ length: 6 }, () => get(g, "/api/ping?t=2")));
    assert.deepEqual(six.map((a) => a.status), [200, 200, 200, 200, 200, 200], "after the garbage, the slots are back");
    assert.equal(g.log().includes("connection thread(s) still running"), false);
  });
});

test("GET /cast/stream is the wire: INFO with the nonce, a key frame first, STAT, DONE at a stop", async () => {
  await withBridge(async (g) => {
    const w = await watch(g, "/cast/stream?nonce=4242", 4242);
    await w.until("frames and a STAT", () => w.records().some((r) => r.type === "stat") && w.records().filter((r) => r.type === "frame").length >= 3, 6000);
    const head = parse({ data: w.all(), closed: false, ms: 0 });
    assert.equal(head.status, 200);
    assert.equal(head.headers.get("content-type"), "application/octet-stream");
    assert.equal(head.headers.has("content-length"), false, "a stream has no length");
    alwaysHeaders(head);
    const rec = w.records();
    assert.equal(rec[0].type, "info");
    if (rec[0].type === "info") assert.deepEqual([rec[0].info.version, rec[0].info.pixfmt], [5, 1]);
    const frames = rec.filter((r) => r.type === "frame");
    const first = frames[0];
    assert.ok(first?.type === "frame");
    assert.deepEqual([...first.data.subarray(0, 5)], [0, 0, 0, 1, 0x67], "the first frame is a key frame with its SPS");
    assert.deepEqual(frames.map((f) => (f.type === "frame" ? f.seq : -1)), frames.map((_, i) => i), "seq counts the frames sent");
    const stat = rec.find((r) => r.type === "stat");
    assert.ok(stat?.type === "stat" && stat.stat.sent > 0 && stat.stat.intervalMs >= 900 && stat.stat.maxFrame >= stat.stat.minFrame && stat.stat.maxFrame > 0, JSON.stringify(stat));
    g.proc.kill("SIGTERM");
    await w.closed;
    const end = w.records().at(-1);
    assert.ok(end?.type === "done");
    assert.equal(end.type === "done" ? end.reason : "", "the bridge was stopped");
    await g.exited;
  });
});

test("an analog viewer on a slow link gets the newest frames, dropped not queued: their age stays bounded", async () => {
  // 12 KB at 30 frames a second is 2.9 Mbit/s; the viewer takes 1 Mbit/s through an 8 KB receive buffer
  await withBridge(async (g) => {
    const out = execFileSync(SLOW, [String(g.http), "9", "1000", "6"], { encoding: "utf8" });
    const m = /frames=(\d+) dropped=(\d+) age_ms=(\d+)/.exec(out);
    assert.ok(m, out);
    const [frames, dropped, age] = [Number(m[1]), Number(m[2]), Number(m[3])];
    assert.ok(frames >= 20 && frames <= 6 * 15, `about a third of 180 frames arrive: ${out}`);
    assert.ok(dropped > 0, `the bridge drops for this viewer: ${out}`);
    assert.ok(age < 700, `a frame in the last second is under 0.7 s old, not seconds: ${out}`);
  }, { env: { TG_TEST_FRAME_BYTES: "12000", TG_TEST_PERIOD_US: "33333" } });
});

test("an H.264 viewer on a slow link drops frames, not queues them, and goes on at a key frame", async () => {
  // the liveview clip (test/fixtures) at 30 frames a second is about 0.4 Mbit/s; the viewer takes 0.15
  await withBridge(async (g) => {
    const out = execFileSync(SLOW, [String(g.http), "11", "150", "6", "h264", "33333"], { encoding: "utf8" });
    const m = /frames=(\d+) dropped=(\d+) age_ms=(\d+) holes=(\d+) bad_resume=(\d+)/.exec(out);
    assert.ok(m, out);
    const [frames, dropped, age, holes, bad] = m.slice(1).map(Number);
    assert.ok(frames >= 5, `some frames arrive: ${out}`);
    assert.ok(dropped > 0 && holes > 0, `the bridge drops for this viewer: ${out}`);
    assert.equal(bad, 0, `every frame after a hole is a key frame: ${out}`);
    assert.ok(age < 1500, `a frame in the last second is under 1.5 s old: ${out}`);
  }, { env: { TG_TEST_FRAME_BYTES: "12000", TG_TEST_PERIOD_US: "33333" } });
});

test("an H.264 viewer whose link stalls for less than h264_wait_ms loses no frame", async () => {
  // the clip at 200 frames a second fills the socket within the 150 ms its reader stops for, each second
  await withBridge(async (g) => {
    const out = execFileSync(SLOW, [String(g.http), "12", "20000", "6", "h264", "5000", "150"], { encoding: "utf8" });
    const m = /frames=(\d+) dropped=(\d+) age_ms=\d+ holes=(\d+)/.exec(out);
    assert.ok(m, out);
    assert.ok(Number(m[1]) > 300, `the stream runs: ${out}`);
    assert.equal(Number(m[2]), 0, out);
  }, { env: { TG_TEST_PERIOD_US: "5000" } });
});

test("a bridge whose only viewers were browsers still leaves without running exit handlers (DJI's library is loaded)", async () => {
  const marker = join(TMP, `atexit-${runs}`);
  await withBridge(async (g) => {
    const w = await watch(g, "/cast/stream?nonce=7", 7);
    await w.until("frames", () => w.records().filter((r) => r.type === "frame").length >= 2, 6000);
    g.proc.kill("SIGTERM");
    await w.closed;
    assert.equal((await g.exited)[0], 0, g.log());
    assert.ok(!existsSync(marker), "exit handlers ran: the bridge left through exit(), not _exit()");
  }, { env: { TG_TEST_ATEXIT_FILE: marker } });
});

test("GET /cast/live.h264 is Annex B from an SPS with no record framing", async () => {
  await withBridge(async (g) => {
    const w = await watch(g, "/cast/live.h264");
    await w.until("some video", () => w.body().length > 60000, 6000);
    const a = parse({ data: w.all(), closed: false, ms: 0 });
    assert.equal(a.status, 200);
    assert.equal(a.headers.get("content-type"), "video/h264");
    assert.equal(a.headers.has("content-length"), false);
    alwaysHeaders(a);
    const b = w.body();
    assert.deepEqual([...b.subarray(0, 5)], [0, 0, 0, 1, 0x67], "starts with an SPS");
    // every NAL is announced by a start code and has a valid header; a record length or a FRAM tag would break the walk
    const starts: number[] = [];
    for (let i = 0; i + 4 <= b.length; i++) if (b[i] === 0 && b[i + 1] === 0 && b[i + 2] === 0 && b[i + 3] === 1) starts.push(i);
    assert.ok(starts.length > 4);
    for (const at of starts.slice(0, -1)) {
      const nal = b[at + 4];
      assert.equal(nal & 0x80, 0, "forbidden_zero_bit");
      assert.ok([1, 5, 6, 7, 8, 9].includes(nal & 0x1f), `NAL type ${nal & 0x1f}`);
    }
    assert.equal(b.includes("FRAM"), false);
    assert.equal(b.includes("STAT"), false);
    const clip = readFileSync(CLIP);
    assert.ok(clip.includes(b.subarray(4, 40)), "the bytes are the source's, unchanged");
    w.destroy();
  });
});

test("HTTP viewers count toward viewers_max with TCP ones, show in /api/cast and the status file; a refusal is INFO+DONE or 503", async () => {
  await withBridge(async (g) => {
    const web = await Promise.all([1, 2, 3].map((n) => watch(g, `/cast/stream?nonce=${n}`, n)));
    const tcp = connect(g.port, loop);
    await once(tcp, "connect");
    tcp.write(hello(77, { format: "h264" }));
    await g.until("four viewers in the status file", () => (g.status().match(/^viewer=/gm) ?? []).length === 4);
    assert.equal(checkCast((await get(g, "/api/cast")).text).viewers, 4);
    assert.match(g.status(), /detail=4 watching/);
    assert.equal((g.status().match(new RegExp(`^viewer=${loop}\\tH\\.264 web$`, "gm")) ?? []).length, 3);
    assert.match(g.status(), new RegExp(`^viewer=${loop}\\tH\\.264 TCP$`, "m"));
    const fifth = await watch(g, "/cast/stream?nonce=5", 5);
    await fifth.closed;
    const rec = fifth.records();
    assert.deepEqual(rec.map((r) => r.type), ["info", "done"], "INFO then DONE, as on the wire");
    const reason = rec[1].type === "done" ? rec[1].reason : "";
    assert.match(reason, /viewer|full|cap|4/i, reason);
    const raw503 = parse(await raw(g.http, request("/cast/live.h264", {}, g.http)));
    assert.equal(raw503.status, 503);
    assert.equal(raw503.text, reason, "the reason as text");
    assert.equal(raw503.headers.get("content-type"), "text/plain; charset=utf-8");
    assert.equal(checkCast((await get(g, "/api/cast")).text).viewers, 4, "refused ones are not counted");
    // a leaving HTTP viewer frees its place
    web[0].destroy();
    await g.until("one place free", () => (g.status().match(/^viewer=/gm) ?? []).length === 3);
    const again = await watch(g, "/cast/stream?nonce=6", 6);
    await again.until("INFO and a frame", () => again.records().some((r) => r.type === "frame"));
    again.destroy();
    for (const w of web) w.destroy();
    tcp.destroy();
  });
});

test("a refusal on /cast/stream keeps the nonce; a malformed nonce, codec, fps or pick is 400", async () => {
  await withBridge(async (g) => {
    for (const n of ["x", "-1", "4294967296", ""]) assert.equal((await get(g, `/cast/stream?nonce=${n}`)).status, 400, n);
    for (const q of ["codec=vp9", "fps=25", "fps=120", "fps=x", "pick=2", "src=analog&codec=jpeg&fps=45"])
      assert.equal((await get(g, `/cast/stream?nonce=1&${q}`)).status, 400, q);
    const ok = await watch(g, "/cast/stream?nonce=4294967295", 4294967295);
    await ok.until("INFO", () => ok.records().some((r) => r.type === "info"));
    ok.destroy();
    const none = await watch(g, "/cast/stream", 0);
    await none.until("INFO", () => none.records().some((r) => r.type === "info"));
    none.destroy();
  });
});

test("run/screencast/portal appears with the listener, follows a live http_port change and is gone after exit", async () => {
  await withBridge(async (g) => {
    await g.until("registered", () => g.portal() !== "");
    const first = g.portal();
    assert.match(first, new RegExp(`^pid=${g.proc.pid}\\nstart=\\d+\\ntitle=Screen Cast\\nport=${g.http}\\npath=/\\n$`));
    const [moved, taken] = await freePorts(2);
    g.saveHttp(moved);
    await g.until("moved", () => g.portal().includes(`port=${moved}\n`), 15000);
    assert.equal(g.portal().match(/port=/g)?.length, 1);
    assert.equal(parse(await raw(moved, request("/api/ping", {}, moved))).status, 200, "the new port answers");
    await assert.rejects(once(connect(g.http, loop), "connect"), { code: "ECONNREFUSED" }, "the old one is closed");
    // a port that cannot be bound leaves the registration where the listener really is
    const blocker = createServer().listen(taken, loop);
    await once(blocker, "listening");
    g.saveHttp(taken);
    await g.until("the failure is logged", () => g.log().includes(`cannot listen on TCP port ${taken}`), 15000);
    assert.ok(g.portal().includes(`port=${moved}\n`), "still the bound port");
    blocker.close();
    await g.until("bound once it is free", () => g.portal().includes(`port=${taken}\n`), 15000);
    await g.stop();
    assert.equal(existsSync(join(g.dir, "portal")), false, "removed on exit");
  });
});

test("a port that cannot be bound at start leaves no registration", async () => {
  const blocker = await reserve();
  const busy = (blocker.address() as AddressInfo).port;
  try {
    await withBridge(async (g) => {
      await g.until("the failure is logged", () => g.log().includes(`cannot listen on TCP port ${busy}`));
      assert.equal(g.portal(), "");
    }, { httpPort: busy });
  } finally { blocker.close(); }
});

test("Home: the waiting line is http://<address> with the portal on, http://<address>:<port> without", async () => {
  for (const [network, line] of [["portal=80\\n", `http://${loop} or tg screencast --discover`], ["portal=\\n", ""], ["", `http://${loop}:HTTP or tg screencast --discover`]] as const) {
    await withBridge(async (g) => {
      const want = (line || `http://${loop}:HTTP or tg screencast --discover`).replace("HTTP", String(g.http));
      await g.until("Home line", () => g.status().includes(`detail=${want}\n`));
    }, { network });
  }
});

test("Home: the waiting line follows the Network state's portal= while the bridge runs", async () => {
  await withBridge(async (g) => {
    await g.until("portal on", () => g.status().includes(`detail=http://${loop} or tg screencast --discover\n`));
    writeFileSync(join(g.dir, "net_extra"), "portal=\n");
    await g.until("portal off", () => g.status().includes(`detail=http://${loop}:${g.http} or tg screencast --discover\n`), 8000);
    writeFileSync(join(g.dir, "net_extra"), "portal=80\n");
    await g.until("portal on again", () => g.status().includes(`detail=http://${loop} or tg screencast --discover\n`), 8000);
  }, { extra: "portal=80\n" });
});

test("no client string reaches a JSON answer or a header except the validated Origin", async () => {
  await withBridge(async (g) => {
    const evil = "ZZZ-<script>\"'\\";
    const a = await get(g, `/api/ping?t=5&x=${encodeURIComponent(evil)}&nonce=${evil}`, { origin: `http://evil.example/${evil}`, extra: [`X-Evil: ${evil}`, `User-Agent: ${evil}`] });
    assert.equal(a.status, 200);
    assert.ok(!a.head.includes("ZZZ") && !a.text.includes("ZZZ"));
    const c = await get(g, `/api/cast?x=${encodeURIComponent(evil)}`, { extra: [`X-Evil: ${evil}`] });
    assert.ok(!c.head.includes("ZZZ") && !c.text.includes("ZZZ"));
    checkCast(c.text);
    const nf = await get(g, `/${evil}`, { extra: [`X-Evil: ${evil}`] });
    assert.equal(nf.status, 404);
    assert.ok(!nf.text.includes("ZZZ") && !nf.head.includes("ZZZ"));
    const peer = await watch(g, `/cast/live.h264`);
    await peer.until("video", () => peer.body().length > 0);
    peer.destroy();
  });
});

test("the sanitizers saw nothing", { skip: !SAN && "TG_TEST_SANITIZE is not set" }, () => {
  const text = existsSync(join(TMP, "san.err")) ? readFileSync(join(TMP, "san.err"), "utf8") : "";
  assert.ok(!/ThreadSanitizer|AddressSanitizer|LeakSanitizer|runtime error/.test(text), text.slice(0, 3000));
});
