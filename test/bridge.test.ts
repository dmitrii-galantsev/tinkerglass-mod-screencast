// The goggles-side bridge's session (bridge/screencast_bridge.c) with fake sources over a socketpair.
import assert from "node:assert/strict";
import { execFileSync, spawn } from "node:child_process";
import { createSocket } from "node:dgram";
import { once } from "node:events";
import { copyFileSync, existsSync, openSync, readdirSync, linkSync, mkdirSync, readFileSync, renameSync, rmSync, watch, writeFileSync } from "node:fs";
import { connect, createServer, type AddressInfo, type Socket } from "node:net";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { setTimeout as pause } from "node:timers/promises";
import { hello, quit, Reader, type Incoming } from "../web/wire.ts";
import { device } from "../../../host/core/src/contract.ts";
import contract from "../contract.json" with { type: "json" };
import { linuxC } from "../../../host/testing.ts";
import { tmpDir } from "../../../host/leftovers.ts";

const { after, before, test } = linuxC;

const HERE = dirname(fileURLToPath(import.meta.url));
const ROOT = resolve(HERE, "../../..");
const TMP = tmpDir("screencast-bridge-");
const BIN = join(TMP, "bridge");
const DRONE = join(TMP, "drone");
/** TG_TEST_SANITIZE=thread|address builds the bridge with that sanitizer (run it under `setarch -R` for thread);
 *  every bridge's stderr goes to TMP/san.err and the last test fails on a sanitizer report in it. */
const SAN = process.env.TG_TEST_SANITIZE;
if (SAN) {
  process.env.TSAN_OPTIONS = "history_size=4:second_deadlock_stack=1";
  process.env.ASAN_OPTIONS = "detect_leaks=1";
  process.env.UBSAN_OPTIONS = "print_stacktrace=1";
}
const STDIO: "ignore" | ["ignore", "ignore", number] = SAN ? ["ignore", "ignore", openSync(join(TMP, "san.err"), "a")] : "ignore";
before(() => {
  const san = SAN === "thread" ? ["-g", "-fsanitize=thread"] : SAN === "address" ? ["-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined"] : [];
  const cc = [...san, "-O1", "-Wall", "-Wextra", "-Werror", "-std=gnu11", "-pthread", "-I", resolve(HERE, "../bridge"),
    "-I", resolve(HERE, "../gen"), "-I", join(ROOT, "device/sdk")];
  execFileSync("cc", [...cc, "-o", BIN, resolve(HERE, "bridge_test.c"), resolve(HERE, "../bridge/fanout.c"), resolve(HERE, "../bridge/net.c"), resolve(HERE, "../bridge/net_ask.c"), resolve(HERE, "../bridge/http.c"), resolve(HERE, "../bridge/rate.c")]);
  execFileSync("cc", [...cc, "-o", DRONE, resolve(HERE, "drone_test.c")]);
});
after(() => rmSync(TMP, { recursive: true, force: true }));

test("a stale HELO, a refused request and a changed request; the interface and STAT's interval", () => {
  assert.equal(execFileSync(BIN, { timeout: 30000, stdio: ["ignore", "pipe", "ignore"] }).toString().trim(), "screencast bridge ok");
});

const loop = "127.0.0.1";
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

let runs = 0;
function goggles() {
  const dir = join(TMP, `run${runs++}`);
  const conf = join(dir, "screencast.conf"), network = join(dir, "network.sh");
  mkdirSync(join(dir, "network"), { recursive: true });
  writeFileSync(network, `#!/bin/sh
case "$1" in
 status) if [ -f "$TG_RUN_DIR/slow" ]; then touch "$TG_RUN_DIR/checking"; while [ ! -e "$TG_RUN_DIR/gate" ]; do sleep 0.02; done; fi
  if [ -f "$TG_RUN_DIR/status" ]; then . "$TG_RUN_DIR/status"; else printf 'state=up\\ninterface=lo\\naddress=127.0.0.1\\nlink=wifi\\nmode=hotspot\\npid=22\\nstart=33\\n'; fi; echo configured=hotspot;;
 *) echo "$*" >> "$TG_RUN_DIR/unexpected"; exit 1;;
esac\n`, { mode: 0o700 });
  const env = { ...process.env, TG_CONFIG_FILE: conf, TG_NETWORK_BIN: network, TG_RUN_ROOT: dir, TG_RUN_DIR: dir };
  const log = join(dir, "bridge.log"), ready = join(dir, "ready");
  const logText = () => (existsSync(log) ? readFileSync(log, "utf8") : "no log");
  return {
    dir, env, log, ready, logText,
    /** the Home status file, "" when there is none */
    status: () => (existsSync(join(dir, "status")) ? readFileSync(join(dir, "status"), "utf8") : ""),
    /** what bridge.lock says the bridge serves: usb, net, usb+net */
    lock: () => (existsSync(join(dir, "bridge.lock")) ? readFileSync(join(dir, "bridge.lock"), "utf8").trim() : ""),
    save: (port: number, discovery: number | null) => {
      writeFileSync(conf + ".tmp", `port=${port}\ndiscovery=${Number(discovery !== null)}\ndiscovery_port=${discovery ?? 1}\n`);
      renameSync(conf + ".tmp", conf);
    },
    /** a tap in the menu */
    tap: (more: Record<string, string> = {}) => spawn(BIN, ["--serve"], { env: { ...env, ...more, TG_LAUNCHED_BY: "menu" }, stdio: STDIO }),
    /** a launch request, as from tg run screencast or the panel */
    request: (more: Record<string, string> = {}) => spawn(BIN, ["--serve"], { env: { ...env, ...more, TG_LAUNCHED_BY: "request" }, stdio: STDIO }),
    /** tg run screencast --serve (a request that names the network) and --stop */
    serve: () => spawn(BIN, ["--serve", "--network"], { env: { ...env, TG_LAUNCHED_BY: "request" }, stdio: STDIO }),
    stop: () => spawn(BIN, ["--serve", "--stop"], { env: { ...env, TG_LAUNCHED_BY: "request" }, stdio: STDIO }),
    until: async (why: string, ok: () => boolean, ms = 5000) => {
      const end = Date.now() + ms;
      while (!ok() && Date.now() < end) await pause(25);
      assert.ok(ok(), `${why}: ${logText()}`);
    },
  };
}

test("an empty port is the default without a log line; a bad one is logged", { timeout: 20000 }, async () => {
  for (const [value, logged] of [["", false], ["abc", true]] as const) {
    const g = goggles();
    writeFileSync(join(g.dir, "screencast.conf"), `port=${value}\ndiscovery=0\n`);
    const bridge = g.tap();
    const exited = once(bridge, "exit");
    try {
      await g.until("startup", () => existsSync(g.ready));
      assert.equal(g.logText().includes("not a port from 1 to 65535"), logged, g.logText());
    } finally {
      if (bridge.exitCode === null && bridge.signalCode === null) bridge.kill();
      await exited;
    }
  }
});

test("a serving bridge moves its listeners without dropping a viewer; a launch request replaces it with USB", { timeout: 20000 }, async () => {
  const [first, next, discovery] = await freePorts(3);
  const g = goggles();
  g.save(first, null);
  const bridge = g.tap();
  const exited = once(bridge, "exit");
  try {
    await g.until("startup", () => existsSync(g.ready));
    const waiting = `pid=${bridge.pid}\ntone=blue\nvalue=LAN\ndetail=Waiting for a viewer on ${loop}:${first}\nshort=On\npill=cast blue -\n`;
    const pinned = () => g.status().replace(/^(pid=\d+\n)start=\d+\n/, "$1");
    await g.until("Home: waiting", () => pinned() === waiting);
    assert.match(g.status(), /^pid=\d+\nstart=\d+\n/, "pinned with the process's start time (tg_status_self)");
    const viewer = connect(first, loop);
    const probe = createSocket("udp4");
    try {
      await once(viewer, "connect");
      viewer.write(hello(42, { format: "h264" }));
      await once(viewer, "data", { signal: AbortSignal.timeout(3000) });
      await g.until("Home: casting", () => g.status().includes("viewer="));
      assert.equal(pinned(), `pid=${bridge.pid}\ntone=green\nvalue=LAN\ndetail=1 watching\nshort=Casting\n` +
        `pill=cast green 1\nviewer=${loop}\tH.264 TCP\n`);
      g.save(next, discovery);
      await g.until("new UDP listener", () => g.logText().includes(`discovery on UDP ${discovery}`));
      const reply = once(probe, "message", { signal: AbortSignal.timeout(2000) });
      probe.send("TGD?", discovery, loop);
      assert.equal(String((await reply)[0]), `TGD! ${loop} ${next}\n`);
      const fresh = connect(next, loop);
      try { await once(fresh, "connect"); } finally { fresh.destroy(); }
      const old = connect(first, loop);
      try { await assert.rejects(once(old, "connect"), { code: "ECONNREFUSED" }); } finally { old.destroy(); }
      await once(viewer, "data", { signal: AbortSignal.timeout(2000) });
      const blocker = await reserve();
      const taken = (blocker.address() as AddressInfo).port;
      try {
        g.save(taken, discovery);
        await g.until("taken port reported", () => g.logText().includes(`cannot listen on TCP port ${taken}`));
      } finally {
        const freed = once(blocker, "close");
        blocker.close();
        await freed;
      }
      await g.until("freed port bound without a new save", () => g.logText().includes(`listening on ${loop} TCP ${taken}`));
      assert.equal(g.logText().split(`cannot listen on TCP port ${taken}`).length, 2, "a failure is logged once");
      await once(viewer, "data", { signal: AbortSignal.timeout(2000) });
    } finally { viewer.destroy(); probe.close(); }
    // No link to offer the stream on: the new bridge must attempt USB (and fail), not simply stop the old bridge and report success.
    const replacement = g.request({ TG_TEST_NO_LINK: "1" });
    assert.equal((await once(replacement, "exit", { signal: AbortSignal.timeout(10000) }))[0], 1);
    assert.match(g.logText(), /mode usb \(asked\)/);
    assert.equal((await exited)[0], 0);
    assert.ok(!existsSync(join(g.dir, "network/unexpected")), "the network belongs to the switch");
    assert.ok(!existsSync(g.ready));
    assert.equal(g.status(), "", "stopped: Home shows the idle reading");
  } finally {
    if (bridge.exitCode === null && bridge.signalCode === null) bridge.kill();
    await exited;
  }
});

for (const [what, status] of [
  ["gives the link up", "printf 'state=down\\npid=0\\nstart=0\\n'"],
  ["cannot be asked", "exit 1"],
  ["does not answer", "exec sleep 30"],
]) test(`when the network mod ${what}, the bridge closes its listener and tells the viewer`, { timeout: 20000 }, async () => {
  const [port] = await freePorts(1);
  const g = goggles();
  g.save(port, null);
  const bridge = g.tap();
  const exited = once(bridge, "exit");
  try {
    await g.until("startup", () => existsSync(g.ready));
    const viewer = connect(port, loop);
    try {
      await once(viewer, "connect");
      const reader = new Reader(7);
      const done = new Promise<string>((ok, fail) => {
        viewer.on("data", (b: Buffer) => { for (const m of reader.push(new Uint8Array(b))) if (m.type === "done") ok(m.reason); });
        viewer.on("close", () => fail(new Error(`closed without DONE: ${g.logText()}`)));
      });
      viewer.write(hello(7, { format: "h264" }));
      await g.until("casting", () => g.logText().includes("casting the liveview stream"));
      // the address stays (DJI's Wi-Fi took the interface as it was): only the holder confirms the grant
      writeFileSync(join(g.dir, "network/status"), `${status}\n`);
      assert.equal(await done, "the bridge was stopped");
    } finally { viewer.destroy(); }
    assert.equal((await exited)[0], 0);
    assert.match(g.logText(), /does not confirm the link/);
    assert.equal(g.status(), "", "the grant ended: Home shows the idle reading");
    const refused = connect(port, loop);
    try { await assert.rejects(once(refused, "connect"), { code: "ECONNREFUSED" }); } finally { refused.destroy(); }
  } finally {
    if (bridge.exitCode === null && bridge.signalCode === null) bridge.kill();
    await exited;
  }
});

test("a USB bridge that does not exit is killed by its replacement; a tap stops a running bridge", { timeout: 30000 }, async () => {
  const g = goggles();
  const stuck = spawn(BIN, ["--hold-usb"], { env: g.env, stdio: STDIO });
  const gone = once(stuck, "exit");
  try {
    await g.until("holder", () => existsSync(join(g.dir, "held")));
    const replacement = g.request({ TG_TEST_NO_LINK: "1" });
    assert.equal((await once(replacement, "exit", { signal: AbortSignal.timeout(15000) }))[0], 1, g.logText());
    assert.equal((await gone)[1], "SIGKILL");
    assert.match(g.logText(), /mode usb \(asked\)/);
  } finally {
    if (stuck.exitCode === null && stuck.signalCode === null) stuck.kill("SIGKILL");
    await gone;
  }
  const [port] = await freePorts(1);
  g.save(port, null);
  const bridge = g.tap();
  const exited = once(bridge, "exit");
  try {
    await g.until("startup", () => existsSync(g.ready));
    const second = g.tap();
    assert.equal((await once(second, "exit", { signal: AbortSignal.timeout(10000) }))[0], 0);
    assert.equal((await exited)[0], 0);
  } finally {
    if (bridge.exitCode === null && bridge.signalCode === null) bridge.kill();
    await exited;
  }
});

test("a request that names the network serves it, replacing a running bridge, and --stop only stops", { timeout: 30000 }, async () => {
  const [port] = await freePorts(1);
  const g = goggles();
  g.save(port, null);
  const idle = g.stop();
  assert.equal((await once(idle, "exit", { signal: AbortSignal.timeout(5000) }))[0], 0, "nothing to stop");
  assert.ok(!existsSync(g.log) && !existsSync(g.ready), "a stop with no bridge starts nothing");
  const first = g.serve();
  const firstExit = once(first, "exit");
  let second: ReturnType<typeof g.serve> | undefined;
  try {
    await g.until("startup", () => existsSync(g.ready));
    assert.match(g.logText(), /mode network \(asked\)/);
    const viewer = connect(port, loop);
    try { await once(viewer, "connect"); } finally { viewer.destroy(); }
    second = g.serve();
    assert.equal((await firstExit)[0], 0, "a second request replaces the first, as any request does");
    await g.until("served again", () => existsSync(g.ready) && g.logText().includes(`listening on ${loop} TCP ${port}`));
    const secondExit = once(second, "exit");
    const stop = g.stop();
    assert.equal((await once(stop, "exit", { signal: AbortSignal.timeout(10000) }))[0], 0);
    assert.equal((await secondExit)[0], 0);
    assert.ok(!existsSync(g.ready));
    assert.equal(g.status(), "", "stopped: Home shows the idle reading");
    assert.ok(!existsSync(join(g.dir, "network/unexpected")), "the network belongs to the switch");
  } finally {
    for (const b of [first, second]) if (b && b.exitCode === null && b.signalCode === null) b.kill();
    await firstExit;
  }
});

test("--stop stops a bridge whose binary an install replaced", { timeout: 20000 }, async () => {
  const [port] = await freePorts(1);
  const g = goggles();
  g.save(port, null);
  const old = join(g.dir, "bridge");
  copyFileSync(BIN, old);
  const bridge = spawn(old, ["--serve", "--network"], { env: { ...g.env, TG_LAUNCHED_BY: "request" }, stdio: STDIO });
  const exited = once(bridge, "exit");
  try {
    await g.until("startup", () => existsSync(g.ready));
    rmSync(old);
    const stop = g.stop();
    assert.equal((await once(stop, "exit", { signal: AbortSignal.timeout(10000) }))[0], 0);
    assert.equal((await exited)[0], 0, g.logText());
  } finally {
    if (bridge.exitCode === null && bridge.signalCode === null) bridge.kill();
    await exited;
  }
});

const NET = { ...device.screencast_net, ...contract.cast_net };

/** A viewer's side of one connection: what arrived, what the frames' source counts say, the STAT sums. */
function watcher(sock: Socket, nonce: number, want: Parameters<typeof hello>[1] = { format: "h264" }) {
  const reader = new Reader(nonce);
  const w = {
    sock,
    msgs: [] as Incoming[],
    counters: [] as number[],
    dropped: 0,
    writeMaxUs: 0,
    frames: 0,
    done: undefined as string | undefined,
    closed: false,
  };
  sock.on("data", (b: Buffer) => {
    for (const m of reader.push(new Uint8Array(b))) {
      w.msgs.push(m);
      if (m.type === "frame") {
        w.frames++;
        w.counters.push(new DataView(m.data.buffer, m.data.byteOffset).getUint32(0, true));
      } else if (m.type === "stat") {
        w.dropped += m.stat.dropped;
        w.writeMaxUs = Math.max(w.writeMaxUs, m.stat.writeMaxUs);
      } else if (m.type === "done") w.done = m.reason;
    }
  });
  sock.on("close", () => { w.closed = true; });
  sock.on("error", () => { w.closed = true; });
  const send = () => sock.write(hello(nonce, want));
  return Object.assign(w, { send, until: async (ok: () => boolean, why: string, ms = 5000) => {
    const end = Date.now() + ms;
    while (!ok() && Date.now() < end) await pause(20);
    assert.ok(ok(), why);
  } });
}
type Watch = ReturnType<typeof watcher>;

async function viewer(port: number, nonce: number, want?: Parameters<typeof hello>[1]): Promise<Watch> {
  const c = connect(port, loop);
  await once(c, "connect");
  const v = watcher(c, nonce, want);
  v.send();
  return v;
}
const pidOf = (p: { pid?: number }) => p.pid as number;
const countDir = (path: string) => (existsSync(path) ? readdirSync(path).length : -1);

test("an idle connection holds no viewer and closes after hello_s; the fifth viewer is refused with the cap", { timeout: 30000 }, async () => {
  const [port] = await freePorts(1);
  const g = goggles();
  g.save(port, null);
  const bridge = g.tap();
  const exited = once(bridge, "exit");
  const socks: Socket[] = [];
  try {
    await g.until("startup", () => existsSync(g.ready));
    const idle = [0, 1, 2].map(() => connect(port, loop));
    const idleClosed = idle.map((c) => once(c, "close"));
    socks.push(...idle);
    await Promise.all(idle.map((c) => once(c, "connect")));
    const idleAt = Date.now();
    await g.until("the idle connections' threads", () => g.logText().split("PC connected").length >= 4);
    // three connections hold threads, no viewer place: four viewers still join, and the fifth is refused with the cap named
    const vs: Watch[] = [];
    for (let n = 1; n <= 4; n++) vs.push(await viewer(port, n));
    socks.push(...vs.map((v) => v.sock));
    for (const v of vs) await v.until(() => v.frames > 0, `viewer ${v.sock.localPort} has frames: ${g.logText()}`);
    await g.until("four viewers on Home", () => (g.status().match(/^viewer=/gm) ?? []).length === 4);
    const fifth = await viewer(port, 5);
    socks.push(fifth.sock);
    await fifth.until(() => fifth.done !== undefined, `fifth refused: ${g.logText()}`);
    assert.match(fifth.done!, new RegExp(`the network allows ${NET.viewers_max}`));
    assert.deepEqual(fifth.msgs.map((m) => m.type), ["info", "done"], "INFO, then DONE with the reason");
    assert.equal(fifth.frames, 0);
    assert.equal((g.status().match(/^viewer=/gm) ?? []).length, 4, "the refused viewer never held a place");
    // the idle ones are closed by the bridge after hello_s, not before
    await Promise.all(idleClosed.map((c) => Promise.race([c, pause(NET.hello_s * 1000 + 3000).then(() => assert.fail(`still open: ${g.logText()}`))])));
    const took = Date.now() - idleAt;
    assert.ok(took >= NET.hello_s * 1000 - 100, `closed after ${took} ms`);
    assert.match(g.logText(), new RegExp(`no PC within ${NET.hello_s} s`));
    for (const v of vs) assert.equal(v.done, undefined, "the viewers watched on");
  } finally {
    for (const c of socks) c.destroy();
    bridge.kill();
    await exited;
  }
});

test("a viewer that stops reading ends after the stall time; the others lose no frame and their writes stay quick", { timeout: 40000 }, async () => {
  const [port] = await freePorts(1);
  const g = goggles();
  g.save(port, null);
  const bridge = g.tap({ TG_TEST_FRAME_BYTES: "64000", TG_TEST_PERIOD_US: "12000" });
  const exited = once(bridge, "exit");
  const socks: Socket[] = [];
  try {
    await g.until("startup", () => existsSync(g.ready));
    const a = await viewer(port, 1), b = await viewer(port, 2), stalled = await viewer(port, 3);
    socks.push(a.sock, b.sock, stalled.sock);
    stalled.sock.pause();
    await a.until(() => a.frames > 20 && b.frames > 20, "both read");
    const before = a.frames;
    await g.until("the stalled viewer ends", () => g.logText().includes("session ended: the PC stopped reading"), 20000);
    await a.until(() => a.frames > before + 20 && b.frames > before + 20, "the others read on past it");
    for (const v of [a, b]) {
      for (let i = 1; i < v.counters.length; i++) assert.equal(v.counters[i], v.counters[i - 1] + 1, `no frame lost: ${v.counters[i - 1]} then ${v.counters[i]}`);
      assert.equal(v.dropped, 0, "nothing skipped");
      assert.ok(v.writeMaxUs < 300000, `write delay stayed flat: ${v.writeMaxUs} us`);
      assert.equal(v.done, undefined);
    }
  } finally {
    for (const c of socks) c.destroy();
    bridge.kill();
    await exited;
  }
});

test("the drone source has one shape and one source runs at a time, over TCP", { timeout: 30000 }, async () => {
  const [port] = await freePorts(1);
  const g = goggles();
  g.save(port, null);
  const bridge = g.tap();
  const exited = once(bridge, "exit");
  const socks: Socket[] = [];
  try {
    await g.until("startup", () => existsSync(g.ready));
    const nv = await viewer(port, 1, { format: "nv12", scale: 4 });
    socks.push(nv.sock);
    await nv.until(() => nv.frames > 0, `NV12 frames: ${g.logText()}`);
    const info = nv.msgs.find((m) => m.type === "info");
    assert.ok(info && info.type === "info" && info.info.pixfmt === 2 && info.info.w === 360 && info.info.h === 270, JSON.stringify(info));
    const refused = async (nonce: number, want: Parameters<typeof hello>[1]) => {
      const v = await viewer(port, nonce, want);
      socks.push(v.sock);
      await v.until(() => v.done !== undefined, `refused: ${g.logText()}`);
      assert.equal(v.frames, 0);
      return v.done!;
    };
    assert.match(await refused(2, { format: "h264" }), /the cast runs the drone source for 1 viewers: ask for that, or stop them/);
    assert.match(await refused(3, { format: "nv12", scale: 2 }), /the drone source runs at 360x270, 30 fps for another viewer: ask for that/);
    const same = await viewer(port, 4, { format: "nv12" });
    socks.push(same.sock);
    await same.until(() => same.frames > 0, "the default shape joins the running one");
    assert.match(await refused(5, { format: "nv12", scale: 4 }), /at most 2/);
    nv.sock.destroy();
    same.sock.destroy();
    await g.until("the source closed after linger", () => g.logText().includes("session ended") && (g.status().match(/^viewer=/gm) ?? []).length === 0);
    await pause(NET.linger_ms + 500);
    const h = await viewer(port, 6);
    socks.push(h.sock);
    await h.until(() => h.frames > 0, "the liveview opens once the drone source is closed");
    assert.match(await refused(7, { format: "nv12", scale: 4 }), /the cast runs the liveview for 1 viewers: ask for that, or stop them/);
  } finally {
    for (const c of socks) c.destroy();
    bridge.kill();
    await exited;
  }
});

/** The PC on the link stream as a unix socket server: the bridge's fake tg_stream_accept connects to it. */
async function usbServer(path: string) {
  const conns: Socket[] = [];
  const server = createServer((c) => { conns.push(c); }).listen(path);
  await once(server, "listening");
  return {
    path, conns,
    next: async (n: number) => { const end = Date.now() + 5000; while (conns.length <= n && Date.now() < end) await pause(20); return conns[n]; },
    close: () => { for (const c of conns) c.destroy(); server.close(); },
  };
}

test("a network bridge accepts StreamOpen even before it reads the request file", async () => {
  const [port] = await freePorts(1);
  const g = goggles();
  g.save(port, null);
  mkdirSync(join(g.dir, "screencast"));
  const bridge = g.tap({ TG_TEST_REAL_STREAM: "1" });
  const exited = once(bridge, "exit");
  let pc: Socket | undefined;
  try {
    await g.until("startup", () => existsSync(g.ready));
    pc = connect(join(g.dir, "screencast", device.files.stream_socket));
    await once(pc, "connect");
    writeFileSync(join(g.dir, "req-test-1-1"), "usb\n");
    const u = watcher(pc, 9);
    u.send();
    await u.until(() => u.frames > 2, "frames on the link stream");
    assert.match(g.logText(), /link stream send buffer \d+ KB/);
  } finally {
    pc?.destroy();
    bridge.kill();
    await exited;
  }
});

test("USB joins a running network bridge through a request file and leaves without ending the network viewers", { timeout: 40000 }, async () => {
  const [port] = await freePorts(1);
  const g = goggles();
  g.save(port, null);
  const usb = await usbServer(join(g.dir, "usb.sock"));
  const bridge = g.tap({ TG_TEST_USB_SOCK: usb.path });
  const exited = once(bridge, "exit");
  const socks: Socket[] = [];
  try {
    await g.until("startup", () => existsSync(g.ready));
    assert.equal(g.lock(), "net");
    const n1 = await viewer(port, 1);
    socks.push(n1.sock);
    await n1.until(() => n1.frames > 0, "network viewer watches");
    for (const round of [0, 1]) {
      writeFileSync(join(g.dir, `req-test-1-${round}`), "usb\n");
      const pc = await usb.next(round);
      assert.ok(pc, `the bridge took the interface: ${g.logText()}`);
      const u = watcher(pc, 50 + round);
      u.send();
      await u.until(() => u.frames > 3, `the USB PC gets frames: ${g.logText()}`);
      assert.equal(g.lock(), "usb+net");
      await g.until("Home lists both", () => g.status().includes("value=USB + LAN") && g.status().includes("viewer=USB\tH.264 USB") && g.status().includes(`viewer=${loop}\tH.264 TCP`));
      if (round === 0) {
        // a second request while the interface is served is answered, not queued behind it
        writeFileSync(join(g.dir, "req-test-2-0"), "usb\n");
        await g.until("the second usb request answered", () => g.logText().includes("usb: this bridge already offers the link stream"));
      }
      const seen = n1.frames;
      pc.write(quit());
      await u.until(() => u.done === "the PC quit", `USB ends: ${g.logText()}`);
      await g.until("the lock goes back to net", () => g.lock() === "net");
      await n1.until(() => n1.frames > seen + 10, "the network viewer watches on");
      assert.equal(n1.done, undefined, "the network viewer was not ended");
      assert.ok(existsSync(g.ready), "the bridge stays ready while it serves the network");
      await g.until("Home: LAN again", () => g.status().includes("value=LAN") && !g.status().includes("viewer=USB"));
    }
  } finally {
    for (const c of socks) c.destroy();
    usb.close();
    bridge.kill();
    await exited;
  }
});

test("a USB-only bridge reads request files: net starts the network, a second usb request is answered", { timeout: 40000 }, async () => {
  const [port] = await freePorts(1);
  const g = goggles();
  g.save(port, null);
  const usb = await usbServer(join(g.dir, "usb.sock"));
  const bridge = g.request({ TG_TEST_USB_SOCK: usb.path });
  const exited = once(bridge, "exit");
  const socks: Socket[] = [];
  try {
    const pc = await usb.next(0);
    assert.ok(pc, g.logText());
    const u = watcher(pc, 9);
    u.send();
    await u.until(() => u.frames > 3, `USB frames: ${g.logText()}`);
    assert.equal(g.lock(), "usb");
    writeFileSync(join(g.dir, "req-test-1-1"), "usb\n");
    await g.until("a second usb request answered", () => g.logText().includes("usb: this bridge already offers"));
    writeFileSync(join(g.dir, "req-test-1-2"), "net\n");
    await g.until("the network served", () => g.logText().includes(`listening on ${loop} TCP ${port}`));
    assert.equal(g.lock(), "usb+net");
    const n1 = await viewer(port, 1);
    socks.push(n1.sock);
    await n1.until(() => n1.frames > 0, "a TCP viewer beside the USB one");
    await g.until("Home lists both", () => g.status().includes("value=USB + LAN"));
    pc.write(quit());
    await u.until(() => u.done === "the PC quit", "USB ends");
    await g.until("the lock says net", () => g.lock() === "net");
    await pause(500);
    assert.equal(bridge.exitCode, null, "the bridge stays while it serves the network");
    const seen = n1.frames;
    await n1.until(() => n1.frames > seen + 5, "the TCP viewer watches on");
  } finally {
    for (const c of socks) c.destroy();
    usb.close();
    bridge.kill();
    await exited;
  }
});

test("a usb request that arrives as the last PC leaves gets the next PC", { timeout: 30000 }, async () => {
  const [port] = await freePorts(1);
  const g = goggles();
  g.save(port, null);
  const usb = await usbServer(join(g.dir, "usb.sock"));
  const bridge = g.tap({ TG_TEST_USB_SOCK: usb.path });
  const exited = once(bridge, "exit");
  try {
    await g.until("startup", () => existsSync(g.ready));
    writeFileSync(join(g.dir, "req-test-1-1"), "usb\n");
    const first = watcher(await usb.next(0), 1);
    first.send();
    await first.until(() => first.frames > 2, `USB frames: ${g.logText()}`);
    first.sock.write(quit());
    await first.until(() => first.done === "the PC quit", "the first PC leaves");
    writeFileSync(join(g.dir, "req-test-1-2"), "usb\n");
    const second = watcher(await usb.next(1), 2);
    second.send();
    await second.until(() => second.frames > 2, `the next PC is served: ${g.logText()}`);
  } finally {
    usb.close();
    bridge.kill();
    await exited;
  }
});

/** A PC that opens the bridge's own link stream. */
async function usbPc(g: ReturnType<typeof goggles>, nonce: number) {
  const pc = connect(join(g.dir, "screencast", device.files.stream_socket));
  await once(pc, "connect");
  return watcher(pc, nonce);
}

for (const [name, kind] of [["a USB-only", "request"], ["a network", "tap"]] as const) {
  test(`${name} bridge gives the link stream to the newest PC and tells the one before it`, { timeout: 30000 }, async () => {
    const [port] = await freePorts(1);
    const g = goggles();
    g.save(port, null);
    mkdirSync(join(g.dir, "screencast"));
    const bridge = g[kind]({ TG_TEST_REAL_STREAM: "1" });
    const exited = once(bridge, "exit");
    const socks: Socket[] = [];
    try {
      await g.until("startup", () => existsSync(g.ready));
      const net = kind === "tap" ? await viewer(port, 1) : null;
      if (net) socks.push(net.sock);
      let before: Watch | undefined;
      for (const n of [2, 3, 4]) {
        const u = await usbPc(g, n);
        socks.push(u.sock);
        writeFileSync(join(g.dir, `req-test-1-${n}`), "usb\n");
        u.send();
        await u.until(() => u.frames > 3, `PC ${n} gets frames: ${g.logText()}`);
        const old = before;
        if (old) {
          await old.until(() => old.done !== undefined, `the one before is told: ${g.logText()}`);
          assert.equal(old.done, "a newer viewer took the USB stream");
        }
        before = u;
      }
      if (net) {
        const seen = net.frames;
        await net.until(() => net.frames > seen + 5, "the network viewer watches on");
        assert.equal(net.done, undefined);
      }
      await pause(300);
      assert.equal(before!.done, undefined, "the newest stays");
      before!.sock.write(quit());
      await before!.until(() => before!.done === "the PC quit", "the last one leaves");
      if (!net) assert.equal((await exited)[0], 0);
    } finally {
      for (const c of socks) c.destroy();
      if (bridge.exitCode === null && bridge.signalCode === null) { bridge.kill(); await exited; }
    }
  });
}

test("a newcomer on USB that is gone, silent or refused leaves the PC that watches alone", { timeout: 40000 }, async () => {
  const g = goggles();
  mkdirSync(join(g.dir, "screencast"));
  const bridge = g.request({ TG_TEST_REAL_STREAM: "1" });
  const exited = once(bridge, "exit");
  const socks: Socket[] = [];
  const open = async (n: number, want?: Parameters<typeof hello>[1]) => {
    const pc = connect(join(g.dir, "screencast", device.files.stream_socket));
    socks.push(pc);
    await once(pc, "connect");
    return watcher(pc, n, want);
  };
  try {
    await g.until("startup", () => existsSync(g.ready));
    const first = await open(1);
    first.send();
    await first.until(() => first.frames > 3, "the first watches");
    const undisturbed = async (what: string) => {
      const seen = first.frames;
      await first.until(() => first.frames > seen + 20, `frames after ${what}: ${g.logText()}`);
      assert.equal(first.done, undefined, what);
    };
    (await open(2)).sock.destroy();
    await undisturbed("one that left without a word");
    const brief = await open(3);
    brief.sock.end(hello(3, { format: "h264" }));
    brief.sock.destroy();
    await pause(300);
    await undisturbed("one that left after its HELO");
    const silent = await open(4);
    await undisturbed("a silent one");
    const wrong = await open(5, { format: "h264", fps: 7 } as Parameters<typeof hello>[1]);
    wrong.send();
    await wrong.until(() => wrong.done !== undefined, `refused: ${g.logText()}`);
    assert.match(wrong.done!, /scale and fps must be 0/);
    await undisturbed("a refused one");
    const drone = await open(7, { format: "nv12", scale: 4 });
    drone.send();
    await drone.until(() => drone.done !== undefined, `refused: ${g.logText()}`);
    assert.match(drone.done!, /the cast runs the liveview for 1 viewers: ask for that, or stop them/);
    await undisturbed("one that wants the other source");
    await silent.until(() => silent.closed, "the silent one is closed after hello_s", NET.hello_s * 1000 + 2000);
    await undisturbed("the silent one's end");
    const last = await open(8);
    last.send();
    await last.until(() => last.frames > 3 && first.done !== undefined, `one that can be served takes it: ${g.logText()}`);
    assert.equal(first.done, "a newer viewer took the USB stream");
  } finally {
    for (const c of socks) c.destroy();
    bridge.kill();
    await exited;
  }
});

test("a PC on USB that stops reading, or never says HELO, makes way at once; alone it is given up after the stall time", { timeout: 40000 }, async () => {
  const g = goggles();
  mkdirSync(join(g.dir, "screencast"));
  const bridge = g.request({ TG_TEST_REAL_STREAM: "1", TG_TEST_FRAME_BYTES: "64000", TG_TEST_PERIOD_US: "12000" });
  const exited = once(bridge, "exit");
  const socks: Socket[] = [];
  const next = async (n: number) => {
    const u = await usbPc(g, n);
    socks.push(u.sock);
    u.send();
    const t0 = Date.now();
    await u.until(() => u.frames > 3, `PC ${n} gets frames: ${g.logText()}`);
    assert.ok(Date.now() - t0 < 2500, `after ${Date.now() - t0} ms`);
    return u;
  };
  try {
    await g.until("startup", () => existsSync(g.ready));
    socks.push((await usbPc(g, 1)).sock);             // opens the stream, says nothing
    await pause(300);
    const stuck = await next(2);
    stuck.sock.pause();
    await pause(1000);                                // the buffers are full: the bridge waits in a write
    const last = await next(3);
    await g.until("the stuck one is ended", () => g.logText().includes("session ended: a newer viewer took the USB stream"));
    last.sock.pause();
    const t0 = Date.now();
    assert.equal((await exited)[0], 0);
    assert.match(g.logText(), /session ended: the PC stopped reading/);
    assert.ok(Date.now() - t0 < device.limits.screencast_send_stall_ms + 3000, `given up after ${Date.now() - t0} ms`);
  } finally {
    for (const c of socks) c.destroy();
    if (bridge.exitCode === null && bridge.signalCode === null) { bridge.kill(); await exited; }
  }
});

test("a USB-only bridge leaves when its PC does", { timeout: 20000 }, async () => {
  const g = goggles();
  const usb = await usbServer(join(g.dir, "usb.sock"));
  const bridge = g.request({ TG_TEST_USB_SOCK: usb.path });
  const exited = once(bridge, "exit");
  try {
    const pc = await usb.next(0);
    const u = watcher(pc, 3);
    u.send();
    await u.until(() => u.frames > 2, `USB frames: ${g.logText()}`);
    pc.write(quit());
    assert.equal((await Promise.race([exited, pause(8000).then(() => assert.fail(`still running: ${g.logText()}`))]))[0], 0);
    assert.ok(!existsSync(g.ready) && g.status() === "");
  } finally {
    usb.close();
    if (bridge.exitCode === null && bridge.signalCode === null) bridge.kill();
    await exited;
  }
});

test("a stop gives every viewer DONE within stop_ms and leaves nothing running", { timeout: 40000 }, async () => {
  const [port] = await freePorts(1);
  const g = goggles();
  g.save(port, null);
  const usb = await usbServer(join(g.dir, "usb.sock"));
  const bridge = g.tap({ TG_TEST_USB_SOCK: usb.path });
  const exited = once(bridge, "exit");
  const socks: Socket[] = [];
  try {
    await g.until("startup", () => existsSync(g.ready));
    const vs: Watch[] = [];
    for (let n = 1; n <= 3; n++) vs.push(await viewer(port, n));
    socks.push(...vs.map((v) => v.sock));
    writeFileSync(join(g.dir, "req-test-1-1"), "usb\n");
    const pc = await usb.next(0);
    const u = watcher(pc, 77);
    u.send();
    for (const v of [...vs, u]) await v.until(() => v.frames > 3, `frames: ${g.logText()}`);
    const idle = connect(port, loop);
    socks.push(idle);
    await once(idle, "connect");
    const t0 = Date.now();
    bridge.kill("SIGTERM");
    const code = (await exited)[0];
    const took = Date.now() - t0;
    assert.equal(code, 0, g.logText());
    assert.ok(took < NET.stop_ms + 1500, `stopped in ${took} ms`);
    for (const v of [...vs, u]) {
      await v.until(() => v.closed || v.done !== undefined, "ended", 3000);
      assert.equal(v.done, "the bridge was stopped", `every viewer is told: ${g.logText()}`);
    }
    assert.ok(!existsSync(g.ready) && g.status() === "");
  } finally {
    for (const c of socks) c.destroy();
    usb.close();
    if (bridge.exitCode === null && bridge.signalCode === null) bridge.kill("SIGKILL");
    await exited;
  }
});

test("threads and descriptors come back to where they were once the viewers are gone", { timeout: 40000 }, async () => {
  const [port] = await freePorts(1);
  const g = goggles();
  g.save(port, null);
  const bridge = g.tap();
  const exited = once(bridge, "exit");
  const pid = pidOf(bridge);
  const socks: Socket[] = [];
  try {
    await g.until("startup", () => existsSync(g.ready));
    // one viewer first: a sanitizer's runtime starts threads and descriptors of its own on first use
    const warm = await viewer(port, 99);
    await warm.until(() => warm.frames > 2, "frames");
    warm.sock.destroy();
    await g.until("the warm viewer gone", () => (g.status().match(/^viewer=/gm) ?? []).length === 0);
    await pause(NET.linger_ms + 800);
    const t0 = countDir(`/proc/${pid}/task`), f0 = countDir(`/proc/${pid}/fd`);
    assert.ok(t0 > 0 && f0 > 0);
    for (let round = 0; round < 2; round++) {
      const vs: Watch[] = [];
      for (let n = 1; n <= 3; n++) vs.push(await viewer(port, n));
      for (const v of vs) await v.until(() => v.frames > 2, "frames");
      assert.ok(countDir(`/proc/${pid}/task`) >= t0 + 3, "a thread per viewer and the source's");
      for (const v of vs) v.sock.destroy();
      await g.until("viewers gone", () => (g.status().match(/^viewer=/gm) ?? []).length === 0);
      await g.until("threads and descriptors back", () => countDir(`/proc/${pid}/task`) === t0 && countDir(`/proc/${pid}/fd`) === f0, 8000);
    }
  } finally {
    for (const c of socks) c.destroy();
    bridge.kill();
    await exited;
  }
});

test("bridge_listen: a listener bound on the link, moved on a config change, closed with the link, its threads from the one pool", { timeout: 40000 }, async () => {
  const [port, first, second] = await freePorts(3);
  const g = goggles();
  const conf = (listen: number) => {
    writeFileSync(join(g.dir, "screencast.conf.tmp"), `port=${port}\ndiscovery=0\ntest_port=${listen}\n`);
    renameSync(join(g.dir, "screencast.conf.tmp"), join(g.dir, "screencast.conf"));
  };
  conf(first);
  const bridge = g.tap({ TG_TEST_LISTEN: String(first + 1), TG_TEST_LISTEN_HOLD_MS: "0" });
  const exited = once(bridge, "exit");
  const socks: Socket[] = [];
  try {
    await g.until("startup", () => existsSync(g.ready) && g.logText().includes(`listening on ${loop} TCP ${first}`));
    const hear = async (p: number) => {
      const c = connect(p, loop);
      socks.push(c);
      const got = once(c, "data");
      await once(c, "connect");
      return String((await got)[0]);
    };
    assert.equal(await hear(first), `hello ${loop}\n`);
    conf(second);
    await g.until("rebound", () => g.logText().includes(`listening on ${loop} TCP ${second}`));
    assert.equal(await hear(second), `hello ${loop}\n`);
    const old = connect(first, loop);
    try { await assert.rejects(once(old, "connect"), { code: "ECONNREFUSED" }); } finally { old.destroy(); }
    // the link goes: the listener goes with it
    writeFileSync(join(g.dir, "network/status"), "printf 'state=down\\npid=0\\nstart=0\\n'\n");
    assert.equal((await exited)[0], 0);
    const gone = connect(second, loop);
    try { await assert.rejects(once(gone, "connect"), { code: "ECONNREFUSED" }); } finally { gone.destroy(); }
  } finally {
    for (const c of socks) c.destroy();
    if (bridge.exitCode === null && bridge.signalCode === null) bridge.kill();
    await exited;
  }
});

test("every transport's connections draw on the same connections_max", { timeout: 40000 }, async () => {
  const [port, extra] = await freePorts(2);
  const g = goggles();
  writeFileSync(join(g.dir, "screencast.conf"), `port=${port}\ndiscovery=0\ntest_port=${extra}\n`);
  const bridge = g.tap({ TG_TEST_LISTEN: String(extra), TG_TEST_LISTEN_HOLD_MS: "6000" });
  const exited = once(bridge, "exit");
  const socks: Socket[] = [];
  try {
    await g.until("startup", () => existsSync(g.ready) && g.logText().includes(`TCP ${extra}`));
    // connections_max - 1 connections to the other listener hold a thread each; one cast connection takes the last
    for (let i = 0; i < NET.connections_max - 1; i++) {
      const c = connect(extra, loop);
      socks.push(c);
      await once(c, "connect");
    }
    await g.until("all held", () => g.logText().split("viewer connected").length === NET.connections_max);
    const last = await viewer(port, 1);
    socks.push(last.sock);
    await last.until(() => last.frames > 0, "the last slot serves a viewer");
    const over = connect(port, loop);
    socks.push(over);
    const overClosed = once(over, "close");
    await once(over, "connect");
    await g.until("a connection over the pool is dropped", () => g.logText().includes("too many connections: dropped one"));
    await overClosed;
  } finally {
    for (const c of socks) c.destroy();
    bridge.kill();
    await exited;
  }
});

test("a request that names the network fails without a link and never falls back to USB", { timeout: 20000 }, async () => {
  const g = goggles();
  g.save(47800, null);
  mkdirSync(join(g.dir, "network"), { recursive: true });
  writeFileSync(join(g.dir, "network/status"), "printf 'state=down\\npid=0\\nstart=0\\n'\n");
  const bridge = g.serve();
  assert.equal((await once(bridge, "exit", { signal: AbortSignal.timeout(10000) }))[0], 1);
  assert.match(g.logText(), /not serving: the network mod has no link to give/);
  assert.doesNotMatch(g.logText(), /mode usb/);
  assert.ok(!existsSync(g.ready));
  assert.equal(g.status(), "");
  const tapped = g.tap();
  const exited = once(tapped, "exit");
  try {
    await g.until("a tap still falls back to USB", () => g.logText().includes("mode usb (the network mod has no link to give)"));
  } finally {
    tapped.kill();
    await exited;
  }
});

test("a launch that fails before its own log says why in the running bridge's", { timeout: 20000 }, async () => {
  const g = goggles();
  writeFileSync(g.log, "1 an earlier bridge\n");
  writeFileSync(join(g.dir, "other"), "");
  linkSync(join(g.dir, "other"), join(g.dir, "bridge.lock"));
  const bridge = g.serve();
  assert.equal((await once(bridge, "exit", { signal: AbortSignal.timeout(5000) }))[0], 1);
  assert.match(g.logText(), /^1 an earlier bridge\n\d+ not serving: cannot use \S+bridge\.lock: not a regular file of its own\n$/);
});

test("an unknown argument is a usage error", async () => {
  const g = goggles();
  const bad = spawn(BIN, ["--serve", "--bogus"], { env: g.env, stdio: STDIO });
  assert.equal((await once(bad, "exit", { signal: AbortSignal.timeout(5000) }))[0], 2);
});

test("connections at any rate write at most the per-minute quota of log lines (I7)", { timeout: 20000 }, async () => {
  const [port] = await freePorts(1);
  const g = goggles();
  g.save(port, null);
  const bridge = g.tap();
  const exited = once(bridge, "exit");
  try {
    await g.until("startup", () => existsSync(g.ready));
    // A connection the listen backlog cannot hold loses its SYN, and the kernel retries it only after 1 s: a client
    // that gives up after 100 ms and connects again does not make the test wait for a loaded machine.
    const deadline = Date.now() + 15000;
    for (let made = 0; made < 2 * device.screencast_net.log_lines_per_min;) {
      assert.ok(Date.now() < deadline, `${made} connections in 15 s: ${g.logText()}`);
      const c = connect(port, loop);
      try {
        const up = await Promise.race([once(c, "connect").then(() => true), pause(100).then(() => false)]);
        c.destroy();
        if (up) {
          await once(c, "close");
          made++;
        }
      } finally { c.destroy(); }
    }
    const lines = () => g.logText().trim().split("\n").length;
    await g.until("the quota reached", () => lines() >= device.screencast_net.log_lines_per_min);
    await pause(500);
    // each connection makes two or three lines: the quota, not the connections, sets how many reach the file
    assert.equal(lines(), device.screencast_net.log_lines_per_min, g.logText());
  } finally {
    bridge.kill();
    await exited;
  }
});

test("a request file still being written (core.link's .part) is left to its writer; a FIFO or a stale empty file does not stop the loop", { timeout: 20000 }, async () => {
  const [port] = await freePorts(1);
  const g = goggles();
  g.save(port, null);
  const bridge = g.tap();
  const exited = once(bridge, "exit");
  try {
    await g.until("startup", () => existsSync(g.ready));
    const part = join(g.dir, "req-web-1-1.part");
    writeFileSync(part, "usb\n");
    execFileSync("mkfifo", [join(g.dir, "req-fifo-1-1")]);
    writeFileSync(join(g.dir, "req-test-1-2"), "bogus\n");
    await g.until("the next request read", () => g.logText().includes("ignored a request file: bogus"));
    assert.ok(existsSync(part), `the writer's file is still there to rename: ${g.logText()}`);
    assert.ok(!g.logText().includes("waiting for a PC"), g.logText());
    assert.ok(!existsSync(join(g.dir, "req-fifo-1-1")), g.logText());
    renameSync(part, join(g.dir, "req-web-1-1"));
    await g.until("the renamed request taken", () => !existsSync(join(g.dir, "req-web-1-1")) && g.logText().includes("waiting for a PC"));
  } finally {
    bridge.kill();
    await exited;
  }
});

test("viewers that come and go at the rate of connections write Home's status at most once a second (I7)", { timeout: 30000 }, async () => {
  const [port] = await freePorts(1);
  const g = goggles();
  g.save(port, null);
  const bridge = g.tap();
  const exited = once(bridge, "exit");
  try {
    await g.until("startup", () => existsSync(g.ready));
    const warm = await viewer(port, 99);
    await warm.until(() => warm.frames > 0, "frames");
    warm.sock.destroy();
    let writes = 0;
    const watcherOfDir = watch(g.dir, (_e, name) => { if (name === "status") writes++; });
    const t0 = Date.now();
    try {
      for (let n = 1; n <= 20; n++) {
        const v = await viewer(port, n);
        await v.until(() => v.frames > 0, "frames");
        v.sock.destroy();
        await once(v.sock, "close");
      }
      await pause(1500);
    } finally { watcherOfDir.close(); }
    const seconds = (Date.now() - t0) / 1000;
    assert.ok(writes <= Math.ceil(seconds) + 2, `${writes} status writes in ${seconds.toFixed(1)} s for 20 viewers`);
    await g.until("the status settles on no viewer", () => g.status().includes("pill=cast blue -"));
  } finally {
    bridge.kill();
    await exited;
  }
});

test("a slow link check does not hold up accepting a viewer or answering discovery", { timeout: 20000 }, async () => {
  const [port, discovery] = await freePorts(2);
  const g = goggles();
  g.save(port, discovery);
  const bridge = g.tap();
  const exited = once(bridge, "exit");
  const gate = join(g.dir, "network/gate");
  try {
    await g.until("startup", () => existsSync(g.ready) && g.logText().includes(`discovery on UDP ${discovery}`));
    writeFileSync(join(g.dir, "network/slow"), "");
    await g.until("a slow check running", () => existsSync(join(g.dir, "network/checking")), 3000);
    const t0 = Date.now();
    const viewer = connect(port, loop);
    const probe = createSocket("udp4");
    try {
      await once(viewer, "connect");
      viewer.write(hello(42, { format: "h264" }));
      const reply = once(probe, "message", { signal: AbortSignal.timeout(3000) });
      probe.send("TGD?", discovery, loop);
      await Promise.all([once(viewer, "data", { signal: AbortSignal.timeout(3000) }), reply]);
      const took = Date.now() - t0;
      // the check is still held at the gate: only a bridge that does not wait for it has answered by now
      assert.ok(took < 300, `served after ${took} ms while the check was held`);
    } finally { viewer.destroy(); probe.close(); }
  } finally {
    writeFileSync(gate, "");
    bridge.kill();
    await exited;
  }
});

test("the drone source keeps its average rate with at most one frame of burst and stops without the fallback", () => {
  assert.equal(execFileSync(DRONE, { timeout: 30000, stdio: ["ignore", "pipe", "ignore"] }).toString().trim(), "drone source ok");
});

test("the sanitizer saw nothing", { skip: !SAN }, () => {
  const err = readFileSync(join(TMP, "san.err"), "utf8");
  const at = err.search(/Sanitizer|runtime error|WARNING: Thread|ERROR: /);
  assert.equal(at, -1, err.slice(Math.max(0, at - 200), at + 3000));
});
