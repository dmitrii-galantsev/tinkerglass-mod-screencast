// A whole Screen Cast session against a recorded stream (web/replay.ts instead of USB): what the
// panel sees of the bridge, the liveview refusing, cancellation, and the panel host's transport.
import assert from "node:assert/strict";
import { test } from "node:test";
import type { PanelClient } from "#tg/panel";
import { startCast, type Cast, type Pipe } from "../web/cast.ts";
import { Health } from "../web/health.ts";
import { startPanelCast } from "../web/panel-cast.ts";
import { accessUnits, replayStream } from "../web/replay.ts";
import { hello, PIXFMT, type Want } from "../web/wire.ts";

const nal = (...b: number[]) => [0, 0, 0, 1, ...b];
const stream = Uint8Array.from([
  ...nal(0x67, 0x64, 0, 0x34, 0xac), ...nal(0x68, 0xee, 0x3c), ...nal(0x65, 0xb8, 1, 2, 3),
  ...nal(0x61, 0x9a, 4), ...nal(0x61, 0x9a, 5),
]);
const sleep = (ms: number) => new Promise((ok) => setTimeout(ok, ms));

function opts(pipe: Pipe, health: Health, want: Want = { format: "h264" }, frames: { key: boolean }[] = []) {
  return {
    pipe, health, want, transport: "USB" as const,
    onFrame: (_d: Uint8Array, _i: unknown, _p: number, au: { key?: boolean } | null) => { frames.push({ key: !!au?.key }); },
  };
}

test("access units of a recording keep SPS/PPS with their IDR slice", () => {
  const au = accessUnits(stream);
  assert.equal(au.length, 3);
  assert.deepEqual([...au[0].subarray(0, 5)], [0, 0, 0, 1, 0x67]);
  assert.equal(au[1][4], 0x61);
});

test("a session starts at the first frame, learns the clock and reports live", async () => {
  const pipe = replayStream(accessUnits(stream), { fps: 60, deviceOffsetUs: 7_000_000 });
  let cast: Cast | undefined;
  try {
    const health = new Health(false);
    const frames: { key: boolean }[] = [];
    cast = await startCast(opts(pipe, health, { format: "h264" }, frames));
    await sleep(1300);
    const s = health.snapshot();
    assert.equal(s.state, "live");
    assert.equal(frames[0].key, true);
    assert.ok(frames.length > 20, `${frames.length} frames`);
    assert.ok(Math.abs(health.clock.offsetUs! - 7_000_000) < 20_000, `offset ${health.clock.offsetUs}`);
    assert.ok(s.bridge && s.bridge.sent === 60, "a STAT arrived");
    assert.ok(s.now && s.now.fps > 20);
    await cast.stop("done");
    assert.equal(health.snapshot().state, "ended");
  } finally {
    await cast?.stop("done");
  }
});

test("a second stop waits for the shutdown already under way", async () => {
  const iface = replayStream(accessUnits(stream), { fps: 60 });
  const slow: Pipe = { send: iface.send, recv: iface.recv, close: async () => { await sleep(300); await iface.close(); } };
  let cast: Cast | undefined;
  try {
    const health = new Health(false);
    cast = await startCast(opts(slow, health));
    void cast.stop("first");
    await cast.stop("second");
    assert.equal(health.snapshot().state, "ended");
    assert.equal(await cast.ended, "first");
  } finally {
    await cast?.stop();
  }
});

test("a refusing bridge fails the start with its reason", async () => {
  await assert.rejects(startCast(opts(replayStream(accessUnits(stream), { refuse: "liveview: cannot load libmdcclient.so" }), new Health(false))),
    /the goggles ended the cast: liveview: cannot load libmdcclient\.so/);
  await assert.rejects(startCast(opts(replayStream(accessUnits(stream), { refuse: "the USB video interface is in use by pcdisplay (pid 9): close it first" }), new Health(false))),
    /in use by pcdisplay/);
});

test("a drone source that announces NV12 and then refuses fails the start", async () => {
  await assert.rejects(startCast(opts(replayStream(accessUnits(stream), { pixfmt: PIXFMT.NV12, refuse: "drone: no video channel" }), new Health(false), { format: "nv12" })),
    /the goggles ended the cast: drone: no video channel/);
});

test("the demo's liveview recording refuses the drone source instead of showing nothing", async () => {
  await assert.rejects(startCast(opts(replayStream(accessUnits(stream), { fps: 60 }), new Health(false), { format: "nv12" })),
    /the drone source needs goggles/);
});

test("a USB failure after the first frame is a failed cast, a stop is not", async () => {
  const iface = replayStream(accessUnits(stream), { fps: 60 });
  let broken = false;
  const pipe: Pipe = { send: iface.send, recv: async () => { if (broken) throw new Error("LIBUSB_ERROR_NO_DEVICE"); return iface.recv(); }, close: iface.close };
  const cast = await startCast(opts(pipe, new Health(false)));
  broken = true;
  assert.match(await cast.ended, /^USB: LIBUSB_ERROR_NO_DEVICE/);
  assert.equal(cast.failed(), true);
  const ok = await startCast(opts(replayStream(accessUnits(stream), { fps: 60 }), new Health(false)));
  await ok.stop("stopped here");
  assert.equal(ok.failed(), false);
});

test("a replay held up by a paused timer resumes at a key frame instead of queuing every missed frame", async () => {
  const iface = replayStream(accessUnits(stream), { fps: 60 });
  await iface.send(hello(1, { format: "h264" }));
  await iface.recv();                                  // INFO
  const until = performance.now() + 1500;
  while (performance.now() < until) { /* the timer cannot run: a background tab */ }
  await sleep(30);
  await iface.close();                                 // what is queued stays readable
  const frames: Uint8Array[] = [];
  for (;;) {
    const r = await iface.recv().catch(() => null);
    if (!r) break;
    if (String.fromCharCode(...r.subarray(4, 8)) === "FRAM") frames.push(r.subarray(20));
  }
  assert.ok(frames.length > 0 && frames.length < 10, `${frames.length} frames queued`);
  assert.equal(frames[0][4], 0x67, "resumes at a key frame");
});

test("a bridge that goes silent after the start fails the cast and gives the interface back", async () => {
  const iface = replayStream(accessUnits(stream), { fps: 60 });
  let silent = false, closed = false;
  const pipe: Pipe = {
    send: iface.send,
    recv: async () => silent ? new Promise<Uint8Array>(() => {}) : iface.recv(),
    close: async () => { closed = true; await iface.close(); },
  };
  const cast = await startCast(opts(pipe, new Health(false)));
  silent = true;
  assert.match(await cast.ended, /sent nothing for 4 s/);
  assert.equal(cast.failed(), true);
  assert.equal(closed, true);
});

test("a failed USB write after the start fails the cast", async () => {
  const iface = replayStream(accessUnits(stream), { fps: 60 });
  let broken = false;
  const pipe: Pipe = { send: async (b) => { if (broken) throw new Error("LIBUSB_ERROR_PIPE"); return iface.send(b); }, recv: iface.recv, close: iface.close };
  const cast = await startCast(opts(pipe, new Health(false)));
  broken = true;
  assert.match(await cast.ended, /^USB: LIBUSB_ERROR_PIPE/);
  assert.equal(cast.failed(), true);
});

test("a start given up while waiting for the bridge ends at once and gives the interface back", async () => {
  const iface = replayStream(accessUnits(stream));
  const ctl = new AbortController();
  let closed = false;
  const pipe: Pipe = { send: iface.send, recv: () => new Promise<Uint8Array>(() => {}), close: async () => { closed = true; await iface.close(); } };
  const t0 = performance.now();
  setTimeout(() => ctl.abort(), 100);
  await assert.rejects(startCast({ ...opts(pipe, new Health(false)), signal: ctl.signal }), /cancelled/);
  assert.ok(performance.now() - t0 < 3000, `${performance.now() - t0} ms`);
  assert.equal(closed, true);
});

test("a start given up before it began writes nothing and closes the pipe", async () => {
  const ctl = new AbortController();
  ctl.abort();
  let writes = 0, closed = false;
  const pipe: Pipe = { send: async () => { writes++; }, recv: () => new Promise<Uint8Array>(() => {}), close: async () => { closed = true; } };
  const health = new Health(false);
  await assert.rejects(startCast({ ...opts(pipe, health), signal: ctl.signal }), /cancelled/);
  assert.equal(writes, 0);
  assert.equal(closed, true);
  assert.equal(health.snapshot().state, "ended");
});

function fakeClient(opts: {
  stream?: () => Pipe;
  launch?: (index: number, args?: string[], options?: { replace?: boolean }) => Promise<{ pid: number; alreadyRunning: boolean }>;
  writeRunFile?: (name: string, bytes: Uint8Array) => Promise<void>;
  readFile?: (path: string) => Promise<Uint8Array>;
}) {
  const launches: { index: number; args: string[]; replace?: boolean }[] = [];
  const written: { name: string; text: string }[] = [];
  const pids: (number | undefined)[] = [];
  let closed = 0;
  let link: Pipe | null = null;
  const client = {
    stream: {
      open: async (o: { pid?: number } = {}) => { pids.push(o.pid); link = (opts.stream ?? (() => replayStream(accessUnits(stream), { fps: 60 })))(); },
      send: async (b: Uint8Array) => link!.send(b),
      recv: async () => link!.recv(),
      close: async () => { closed++; await link?.close(); link = null; },
    },
    launch: async (index: number, args: string[] = [], o?: { replace?: boolean }) => {
      launches.push({ index, args, replace: o?.replace });
      return opts.launch ? opts.launch(index, args, o) : { pid: 42, alreadyRunning: false };
    },
    writeRunFile: async (name: string, bytes: Uint8Array) => {
      written.push({ name, text: new TextDecoder().decode(bytes) });
      if (opts.writeRunFile) await opts.writeRunFile(name, bytes);
    },
    readFile: (path: string) => opts.readFile ? opts.readFile(path) : Promise.reject(new Error("no file")),
  } as unknown as PanelClient;
  return { client, launches, written, pids, closed: () => closed };
}

test("the panel starts the bridge without replacing a running one and asks it for its link stream through a request file", async () => {
  const launches: { index: number; args: string[]; replace?: boolean }[] = [];
  const f = fakeClient({
    launch: async (index, args = [], o) => { launches.push({ index, args, replace: o?.replace }); return { pid: 7, alreadyRunning: true }; },
  });
  const lines: string[] = [];
  const cast = await startPanelCast({
    client: f.client, health: new Health(false), want: { format: "h264" },
    onFrame: () => {}, onLog: (l) => lines.push(l),
  });
  await sleep(300);
  try {
    assert.deepEqual(launches, [{ index: 0, args: [], replace: false }], "never replace: the other viewers would end");
    assert.equal(f.written.length, 1);
    assert.match(f.written[0].name, /^req-panel-\d+-\d+$/);
    assert.equal(f.written[0].text, "usb\n");
    assert.deepEqual(f.pids, [7], "the stream reaches the running bridge");
    assert.ok(lines.some((l) => /running bridge/.test(l)));
  } finally { await cast.stop("done"); }
});

test("a bridge that was not running is started for USB and no request is written", async () => {
  const f = fakeClient({});
  const cast = await startPanelCast({ client: f.client, health: new Health(false), want: { format: "h264" }, onFrame: () => {} });
  await cast.stop("done");
  assert.equal(f.written.length, 0);
  assert.deepEqual(f.launches, [{ index: 0, args: [], replace: false }]);
  assert.deepEqual(f.pids, [42], "the stream reaches the bridge the launch started");
});

test("a stream that cannot be opened after the launch fails the start", async () => {
  const f = fakeClient({ stream: () => { throw new Error("no such stream"); } });
  const health = new Health(false);
  await assert.rejects(startPanelCast({ client: f.client, health, want: { format: "h264" }, onFrame: () => {} }), /no such stream/);
  assert.equal(f.launches.length, 1);
  assert.equal(health.snapshot().state, "ended");
  assert.match(health.snapshot().detail, /no such stream/);
});

test("a request file that cannot be written fails the start with the reason and opens no stream", async () => {
  const f = fakeClient({
    launch: async () => ({ pid: 7, alreadyRunning: true }),
    writeRunFile: async () => { throw new Error("no space left"); },
  });
  await assert.rejects(startPanelCast({ client: f.client, health: new Health(false), want: { format: "h264" }, onFrame: () => {} }), /no space left/);
  assert.deepEqual(f.pids, []);
});

test("a launch failure carries the bridge's last log line and opens no stream", async () => {
  const log = new TextEncoder().encode("10 mode usb\n20 not serving: the network mod has no link to give (switch Network on)\n");
  const f = fakeClient({
    launch: async () => { throw new Error("waiting for ready timed out"); },
    readFile: async (path) => {
      assert.match(path, /run\/screencast\/bridge\.log$/);
      return log;
    },
  });
  const health = new Health(false);
  await assert.rejects(startPanelCast({ client: f.client, health, want: { format: "h264" }, onFrame: () => {} }),
    /waiting for ready timed out: not serving: the network mod has no link to give/);
  assert.deepEqual(f.pids, []);
  assert.match(health.snapshot().detail, /network mod has no link/);
});

test("a launch failure keeps its own reason when the bridge log cannot be read", async () => {
  const f = fakeClient({
    launch: async () => { throw new Error("control link closed"); },
    readFile: async () => { throw new Error("file not found"); },
  });
  await assert.rejects(startPanelCast({ client: f.client, health: new Health(false), want: { format: "h264" }, onFrame: () => {} }),
    /^Error: control link closed$/);
});

test("cancelling a pending stream open ends at once and closes the late stream", async () => {
  const controller = new AbortController();
  const f = fakeClient({});
  const health = new Health(false);
  const opening = Promise.withResolvers<void>();
  const started = Promise.withResolvers<void>();
  f.client.stream.open = () => { started.resolve(); return opening.promise; };
  const cast = startPanelCast({ client: f.client, health, want: { format: "h264" }, onFrame: () => {}, signal: controller.signal });
  await started.promise;
  controller.abort();
  await assert.rejects(Promise.race([cast, sleep(500)]), /cancelled/);
  assert.equal(health.snapshot().state, "ended");
  assert.equal(f.closed(), 0);
  opening.resolve();
  await sleep(0);
  assert.equal(f.closed(), 1);
});

test("cancelling while the launch waits opens no stream and starts nothing else", async () => {
  const controller = new AbortController();
  const f = fakeClient({
    launch: async () => {
      controller.abort();
      await new Promise<void>(() => {});
      return { pid: 42, alreadyRunning: false };
    },
  });
  await assert.rejects(startPanelCast({
    client: f.client, health: new Health(false), want: { format: "h264" }, onFrame: () => {}, signal: controller.signal,
  }), /cancelled/);
  assert.deepEqual(f.pids, []);
});
