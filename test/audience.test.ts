// The Audience routes of the bridge (bridge/audience.c, bridge/http.c): the status file as JSON, a pick
// forwarded to audience.sock. audience_test.c checks the reader and the socket without HTTP; these go
// through the real bridge (http_driver.c).
import assert from "node:assert/strict";
import { execFileSync, spawn, spawnSync, type ChildProcess } from "node:child_process";
import { once } from "node:events";
import { existsSync, mkdirSync, mkdtempSync, rmSync, utimesSync, writeFileSync } from "node:fs";
import { connect, createServer, type AddressInfo, type Server } from "node:net";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { setTimeout as pause } from "node:timers/promises";
import { fileURLToPath } from "node:url";
import contract from "../contract.json" with { type: "json" };
import { linuxC } from "../../../host/testing.ts";

const { after, before, test } = linuxC;

const HERE = dirname(fileURLToPath(import.meta.url));
const MOD = resolve(HERE, "..");
const ROOT = resolve(HERE, "../../..");
const TMP = mkdtempSync(join(tmpdir(), "screencast-audience-"));
const BIN = join(TMP, "http_driver");
const UNIT = join(TMP, "audience_test");
const loop = "127.0.0.1";
const api = contract.audience_api;
const STATUS = `tiles=4 cycle=17 selected=2 hop_ms=162
0 R 1 5658 live ntsc -52 140
1 R 2 5695 none - -90 0
2 R 5 5806 stale pal -71 2300
3 R 8 5917 live - -60 90
`;
const JSON_OF_STATUS = `{"tiles":[{"slot":0,"band":"R","ch":1,"mhz":5658,"state":"live","dbm":-52,"age_ms":140},{"slot":1,"band":"R","ch":2,"mhz":5695,"state":"none","dbm":-90,"age_ms":0},{"slot":2,"band":"R","ch":5,"mhz":5806,"state":"stale","dbm":-71,"age_ms":2300},{"slot":3,"band":"R","ch":8,"mhz":5917,"state":"live","dbm":-60,"age_ms":90}],"selected":2}`;

before(() => {
  const inc = ["-I", resolve(MOD, "bridge"), "-I", resolve(MOD, "gen"), "-I", join(ROOT, "device/lib/usbvideo"), "-I", join(ROOT, "device/sdk")];
  const b = resolve(MOD, "bridge");
  execFileSync("cc", ["-O1", "-Wall", "-Wextra", "-Werror", "-std=gnu11", "-pthread", ...inc, "-o", BIN, resolve(HERE, "http_driver.c"),
    join(b, "fanout.c"), join(b, "net.c"), join(b, "net_ask.c"), join(b, "http.c"), join(b, "audience.c"), join(b, "rate.c")], { stdio: "inherit" });
  execFileSync("cc", ["-O1", "-Wall", "-Wextra", "-Werror", "-std=gnu11", ...inc, "-o", UNIT, resolve(HERE, "audience_test.c")], { stdio: "inherit" });
});
after(() => rmSync(TMP, { recursive: true, force: true }));

test("the reader and the pick against a fake child, memfd greeting included (audience_test.c)", () => {
  const r = spawnSync(UNIT, { encoding: "utf8" });
  assert.equal(r.status, 0, r.stderr + r.stdout);
  assert.match(r.stdout, /ok\n$/);
});

const reserve = async () => {
  const s = createServer().listen(0, loop);
  await once(s, "listening");
  return s;
};

interface Goggles { dir: string; analog: string; http: number; proc: ChildProcess; stop: () => Promise<void> }
let runs = 0;
async function bridge(): Promise<Goggles> {
  const dir = join(TMP, `run${runs++}`);
  mkdirSync(join(dir, "network"), { recursive: true });
  mkdirSync(join(dir, api.run_dir), { recursive: true });
  const s = await Promise.all([reserve(), reserve()]);
  const [port, http] = s.map((x) => (x.address() as AddressInfo).port);
  await Promise.all(s.map(async (x) => { const closed = once(x, "close"); x.close(); await closed; }));
  const conf = join(dir, "screencast.conf");
  writeFileSync(conf, `port=${port}\ndiscovery=0\nhttp_port=${http}\n`);
  const network = join(dir, "network.sh");
  writeFileSync(network, `#!/bin/sh
case "$1" in
 status) printf 'state=up\\ninterface=lo\\naddress=127.0.0.1\\nlink=wifi\\nmode=ap\\npid=22\\nstart=33\\nconfigured=ap\\n';;
 *) exit 1;;
esac\n`, { mode: 0o700 });
  const env = { ...process.env, TG_CONFIG_FILE: conf, TG_NETWORK_BIN: network, TG_RUN_ROOT: dir, TG_RUN_DIR: dir, TG_LAUNCHED_BY: "menu",
    TG_TEST_HTTP: "1", TG_VIEWER_FILE: join(MOD, "assets/viewer.html"), TG_TEST_PERIOD_US: "20000" };
  const proc = spawn(BIN, ["--serve"], { env, stdio: "ignore" });
  const exited = once(proc, "exit");
  for (let i = 0; i < 250 && !existsSync(join(dir, "ready")); i++) await pause(20);
  assert.ok(existsSync(join(dir, "ready")), "the bridge started");
  return { dir, analog: join(dir, api.run_dir), http, proc, stop: async () => { proc.kill("SIGTERM"); await exited; } };
}

async function withBridge<T>(fn: (g: Goggles) => Promise<T>): Promise<T> {
  const g = await bridge();
  try {
    return await fn(g);
  } finally {
    await g.stop();
  }
}

interface Answer { status: number; headers: Map<string, string>; text: string }
async function ask(g: Goggles, method: string, target: string, extra: string[] = [], host = `${loop}:${g.http}`): Promise<Answer> {
  const s = connect(g.http, loop);
  const chunks: Buffer[] = [];
  s.on("data", (b: Buffer) => chunks.push(b));
  s.on("error", () => {});
  const closed = once(s, "close");
  await once(s, "connect");
  s.write([`${method} ${target} HTTP/1.1`, `Host: ${host}`, ...extra, "", ""].join("\r\n"));
  await Promise.race([closed, pause(4000)]);
  s.destroy();
  const raw = Buffer.concat(chunks);
  const at = raw.indexOf("\r\n\r\n");
  assert.ok(at > 0, "an answer");
  const [first, ...lines] = raw.subarray(0, at).toString("latin1").split("\r\n");
  const headers = new Map(lines.map((l) => [l.slice(0, l.indexOf(":")).toLowerCase(), l.slice(l.indexOf(":") + 1).trim()] as const));
  return { status: Number(first.split(" ")[1]), headers, text: raw.subarray(at + 4).toString("utf8") };
}

const CONTROL = ["X-Tinkerglass-Control: 1"];
const writeStatus = (g: Goggles, text = STATUS) => writeFileSync(join(g.analog, api.status), text);

/** A fake audience.sock: collects what clients send, one entry per connection. */
async function fakeChild(g: Goggles): Promise<{ lines: string[]; close: () => void }> {
  const lines: string[] = [];
  const server: Server = createServer((c) => {
    c.write("\u0001");
    c.on("data", (b) => lines.push(b.toString()));
    c.on("error", () => {});
  });
  server.listen(join(g.analog, api.socket));
  await once(server, "listening");
  return { lines, close: () => server.close() };
}

test("GET /cast/audience is the status fixture as the exact JSON, with the bridge's headers", async () => {
  await withBridge(async (g) => {
    writeStatus(g);
    const a = await ask(g, "GET", "/cast/audience");
    assert.equal(a.status, 200);
    assert.equal(a.text, JSON_OF_STATUS);
    assert.equal(a.headers.get("content-type"), "application/json");
    assert.equal(a.headers.get("cache-control"), "no-store");
    assert.equal(a.headers.get("content-length"), String(Buffer.byteLength(JSON_OF_STATUS)));
  });
});

test("no status file is 404; so is one that is not the contract's or that a dead child left behind", async () => {
  await withBridge(async (g) => {
    assert.equal((await ask(g, "GET", "/cast/audience")).status, 404);
    writeStatus(g, "tiles=2 cycle=1 selected=0 hop_ms=1\n0 R 1 5658 live ntsc -52 1\n");
    assert.equal((await ask(g, "GET", "/cast/audience")).status, 404, "a row is missing");
    writeStatus(g);
    assert.equal((await ask(g, "GET", "/cast/audience")).status, 200);
    const old = new Date(Date.now() - 2 * api.stale_ms);
    utimesSync(join(g.analog, api.status), old, old);
    assert.equal((await ask(g, "GET", "/cast/audience")).status, 404, "older than stale_ms");
  });
});

test("POST /cast/audience/pick?slot=3 puts `pick 3` on audience.sock and answers 204", async () => {
  await withBridge(async (g) => {
    writeStatus(g);
    const child = await fakeChild(g);
    try {
      const a = await ask(g, "POST", "/cast/audience/pick?slot=3", CONTROL);
      assert.equal(a.status, 204);
      assert.equal(a.text, "");
      for (let i = 0; i < 100 && !child.lines.length; i++) await pause(20);
      assert.deepEqual(child.lines, ["pick 3\n"]);
      const page = await ask(g, "POST", "/cast/audience/pick?slot=0", [...CONTROL, `Origin: http://${loop}:${g.http}`]);
      assert.equal(page.status, 204, "the page's own origin");
    } finally {
      child.close();
    }
  });
});

test("a slot that is not one of the tiles is 400, a missing audience 404", async () => {
  await withBridge(async (g) => {
    assert.equal((await ask(g, "POST", "/cast/audience/pick?slot=3", CONTROL)).status, 404, "no status");
    writeStatus(g);
    const child = await fakeChild(g);
    try {
      for (const bad of ["", "?slot=", "?slot=x", "?slot=-1", "?slot=4", "?slot=8", "?slot=99999999999999999999", "?slot=1x", "?other=1"]) {
        assert.equal((await ask(g, "POST", `/cast/audience/pick${bad}`, CONTROL)).status, 400, bad);
      }
      assert.deepEqual(child.lines, [], "nothing was forwarded");
    } finally {
      child.close();
    }
    assert.equal((await ask(g, "POST", "/cast/audience/pick?slot=1", CONTROL)).status, 404, "a status file but no socket");
  });
});

test("an unauthenticated POST is refused as the control routes refuse one: no control header, another origin", async () => {
  await withBridge(async (g) => {
    writeStatus(g);
    const child = await fakeChild(g);
    try {
      assert.equal((await ask(g, "POST", "/cast/audience/pick?slot=3")).status, 403, "no header");
      assert.equal((await ask(g, "POST", "/cast/audience/pick?slot=3", ["X-Tinkerglass-Control: 0"])).status, 403);
      assert.equal((await ask(g, "POST", "/cast/audience/pick?slot=3", [...CONTROL, "Origin: https://evil.example"])).status, 403, "another site");
      assert.equal((await ask(g, "POST", "/cast/audience/pick?slot=3", [...CONTROL, `Origin: http://${loop}`])).status, 403, "the same address, not the same origin");
      assert.equal((await ask(g, "POST", "/cast/audience/pick?slot=3", CONTROL, "evil.example")).status, 421, "a Host that is not the link's");
      assert.equal((await ask(g, "OPTIONS", "/cast/audience/pick?slot=3", ["Origin: https://evil.example", "Access-Control-Request-Headers: x-tinkerglass-control"])).status, 405,
        "no preflight, so a page cannot send the header");
      assert.equal((await ask(g, "GET", "/cast/audience/pick?slot=3", CONTROL)).status, 404, "only POST picks");
      await pause(200);
      assert.deepEqual(child.lines, [], "nothing reached the child");
    } finally {
      child.close();
    }
  });
});

test("every other POST stays refused", async () => {
  await withBridge(async (g) => {
    for (const path of ["/", "/cast/stream", "/cast/audience", "/api/cast"]) assert.equal((await ask(g, "POST", path, CONTROL)).status, 405, path);
  });
});
