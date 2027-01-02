// The live edge and the reconnect: the playhead with a fake clock, and a session that asks again
// with backoff after the bridge dropped it, resuming at a key frame.
import assert from "node:assert/strict";
import { test } from "node:test";
import { readFileSync } from "node:fs";
import { openHttpCast, castState, pingDevice, retrySchedule, type CastRequestInit } from "../web/httpcast.ts";
import { accessUnits } from "../web/replay.ts";
import { splitAnnexB } from "../web/h264.ts";
import { avcC, parseBoxes } from "../web/viewer/fmp4.ts";
import { Fragments } from "../web/viewer/fragments.ts";
import { endedForSwitch, SWITCH_WHY } from "../web/viewer/codecswitch.ts";
import { ClockSync, clockOffsetUs, delayText, latencyMs, median } from "../web/viewer/latency.ts";
import { canPlay, cardAdvice, CUSHION_S, cushionAction, edgeAction, KEEP_BEHIND_S, LIVE_SPEED, LiveEdge, SEEK_AHEAD_S, sourceClass, takeQueued, TRIM_TO_S } from "../web/viewer/mse.ts";
import { CurrentStream, FIRST_PICTURE_MS, FROZEN_MS, keepPlaying, POLL_MAX, POLL_MS, STABLE_MS, Watchdog } from "../web/viewer/session.ts";
import { startViewerServer } from "./viewer_server.ts";

/** A player whose clock, rate, seeks and trims the test drives. */
function fakePlayer(start = 0) {
  let time = start;
  const seeks: number[] = [];
  const trims: { from: number; to: number }[] = [];
  let rate = 1;
  let ranges = [{ start: 0, end: 0 }];
  let clock = 0;
  const edge = new LiveEdge({
    currentTime: () => time,
    buffered: () => ranges,
    setRate: (r) => { rate = r; },
    seek: (t) => { seeks.push(t); time = t; },
    trim: (from, to) => { trims.push({ from, to }); ranges = [{ start: to, end: ranges[0].end }]; },
  }, () => clock);
  return {
    edge,
    seeks, trims,
    get rate() { return rate; },
    set time(t: number) { time = t; },
    get time() { return time; },
    set buffered(r: { start: number; end: number }[]) { ranges = r; },
    tick(ms = 1000) { clock += ms; return edge.tick(); },
  };
}

test("a 2 s backlog jumps to the edge", () => {
  const p = fakePlayer(10);
  p.buffered = [{ start: 0, end: 12 }];
  const a = p.tick();
  assert.ok(a.seekTo !== null);
  assert.ok(Math.abs(a.seekTo! - 11.85) < 0.01, `seek to ${a.seekTo}`);
  assert.equal(p.seeks.length, 1, "a playhead ahead by less is not seeked again");
  p.tick(100);
  assert.equal(p.seeks.length, 1);
});

test("a 0.4 s lead plays a little faster and a small one does not", () => {
  assert.equal(edgeAction({ currentTime: 10, bufferedStart: 9, bufferedEnd: 10.4 }).rate, LIVE_SPEED);
  assert.equal(edgeAction({ currentTime: 10, bufferedStart: 9, bufferedEnd: 10.2 }).rate, 1);
  assert.equal(edgeAction({ currentTime: 10, bufferedStart: 9, bufferedEnd: 10.4 }).seekTo, null);
});

test("the playhead never seeks backwards", () => {
  // a stale buffered range and a playhead past it: no seek
  const a = edgeAction({ currentTime: 20, bufferedStart: 1, bufferedEnd: 12 });
  assert.equal(a.seekTo, null);
  assert.equal(a.rate, 1);
  assert.ok(SEEK_AHEAD_S > 0);
});

test("buffer older than 5 s is trimmed and a fresh one is not", () => {
  const old = edgeAction({ currentTime: 10, bufferedStart: 10 - KEEP_BEHIND_S - 2, bufferedEnd: 10.1 });
  assert.ok(old.trim);
  // the goggles send a key frame at least every second; MSE's removal runs on to the next one
  assert.ok(old.trim!.to <= 10 - 1 - 1, `a removal up to ${old.trim!.to} could reach the frame on screen`);
  assert.equal(old.trim!.to, 10 - TRIM_TO_S);
  assert.equal(edgeAction({ currentTime: 10, bufferedStart: 7, bufferedEnd: 10.1 }).trim, null);
});

test("a seek is not repeated within half a second", () => {
  const p = fakePlayer(10);
  p.buffered = [{ start: 0, end: 12 }];
  p.tick(0);
  assert.equal(p.seeks.length, 1);
  p.buffered = [{ start: 11.9, end: 14 }];
  p.tick(200);
  assert.equal(p.seeks.length, 1, "too soon");
  p.tick(600);
  assert.equal(p.seeks.length, 2, "after the pause");
});

test("the reconnect delays start at 1 s and stop growing at 5 s", () => {
  assert.deepEqual([0, 1, 2, 3, 4, 6].map(retrySchedule), [1000, 2000, 4000, 5000, 5000, 5000]);
});

test("a dropped stream is asked for again with the backoff and resumes at a key frame", async () => {
  const dying = await startViewerServer({ fps: 60, dropAfter: 40 });
  try {
    const sleeps: number[] = [];
    const chips: string[] = [];
    const sessions: { key: boolean; pts: number }[][] = [];
    let stopped = false;
    let clock = 0;
    await keepPlaying({
      open: () => openHttpCast({ base: dying.url }),
      play: async (cast) => {
        const frames: { key: boolean; pts: number }[] = [];
        sessions.push(frames);
        cast.onFrame = (data, ptsUs) => frames.push({ key: splitAnnexB(data).some((n) => n.type === 5), pts: ptsUs });
        const why = await cast.ended;
        clock += 100;
        if (sessions.length >= 3) stopped = true;
        return why;
      },
      state: () => castState(dying.url),
      sleep: async (ms) => { sleeps.push(ms); clock += ms; },
      now: () => clock,
      visible: () => true,
      chip: (_s, words) => chips.push(words),
      stopped: () => stopped,
    });
    assert.equal(sessions.length, 3);
    assert.ok(dying.drops >= 3);
    for (const frames of sessions) {
      assert.ok(frames.length >= 39, `${frames.length} frames before the drop`);
      assert.equal(frames[0].key, true, "every session starts at a key frame");
    }
    assert.deepEqual(sleeps.slice(0, 2), [1000, 2000], "the delay grows after sessions that ended at once");
    assert.ok(chips.includes("reconnecting"));
    assert.ok(chips.includes("again in 1 s"));
  } finally {
    await dying.close();
  }
});

test("with nothing to play the page polls /api/cast every 2 s and goes on when it is live", async () => {
  const polls: number[] = [];
  let at = 0;
  let live = false;
  const server = await startViewerServer({ refuse: "nothing yet" });
  try {
    let stopped = false;
    await keepPlaying({
      open: () => openHttpCast({ base: server.url }),
      play: (cast) => cast.ended,
      state: async () => {
        polls.push(at);
        live = polls.length >= 4;
        if (live) stopped = true;
        return { ...(await castState(server.url)), state: live ? "live" : "idle" };
      },
      sleep: async (ms) => { at += ms; },
      now: () => at,
      visible: () => true,
      chip: () => {},
      stopped: () => stopped,
    });
    assert.equal(polls.length, 4);
    assert.deepEqual(polls.map((t, i) => polls[i + 1] - t).slice(0, 3), [POLL_MS, POLL_MS, POLL_MS]);
  } finally {
    await server.close();
  }
});

test("a lone page whose stream played and ended opens again within 2 s, though the bridge is idle", async () => {
  // the bridge opens a source only for a viewer: waiting for "live" here would wait forever
  const opens: number[] = [];
  const polls: number[] = [];
  let clock = 0;
  await keepPlaying({
    open: async () => { opens.push(clock); return {} as never; },
    play: async () => { clock += STABLE_MS + 5000; return "the goggles ended the cast: analog: the H.264 encoder stopped"; },
    state: async () => { polls.push(clock); return { state: "idle" } as never; },
    sleep: async (ms) => { clock += ms; },
    now: () => clock,
    visible: () => true,
    chip: () => {},
    stopped: () => opens.length >= 3,
  });
  assert.equal(polls.length, 0, "no polling after a stream that played");
  const gaps = opens.slice(1).map((t, i) => t - opens[i] - (STABLE_MS + 5000));
  assert.deepEqual(gaps, [1000, 1000]);
});

test("a pick made while the goggles have not answered yet asks again at once with it", async () => {
  const stream = new CurrentStream();
  const asked: string[] = [];
  const sleeps: number[] = [];
  let codec = "jpeg";
  await keepPlaying({
    open: () => stream.open((signal) => {
      asked.push(codec);
      if (asked.length > 1) return Promise.resolve({ stop: async () => {} } as never);
      setTimeout(() => { codec = "h264"; stream.stop(`${SWITCH_WHY} the picked settings`); });
      return new Promise((_, no) => signal.addEventListener("abort", () => no(signal.reason)));
    }),
    play: async () => "played",
    state: async () => ({ state: "live" }) as never,
    sleep: async (ms) => { sleeps.push(ms); },
    visible: () => true,
    chip: () => {},
    stopped: () => asked.length > 1,
    again: endedForSwitch,
  });
  assert.deepEqual(asked, ["jpeg", "h264"]);
  assert.deepEqual(sleeps, []);
});

test("an opened stream is stopped itself, and a failed one leaves nothing to stop", async () => {
  const stream = new CurrentStream();
  const ends: string[] = [];
  await stream.open(async () => ({ stop: async (why: string) => { ends.push(why); } }) as never);
  stream.stop("hidden");
  assert.deepEqual(ends, ["hidden"]);
  await assert.rejects(stream.open(async () => { throw new Error("refused"); }), /refused/);
  stream.stop("again");
  assert.deepEqual(ends, ["hidden"]);
});

test("a refused page that sees nothing live opens again after POLL_MAX polls", async () => {
  const opens: number[] = [];
  const polls: number[] = [];
  let clock = 0;
  await keepPlaying({
    open: async () => { opens.push(clock); return {} as never; },
    play: async () => { clock += 50; return "the goggles ended the cast: nothing yet"; },
    state: async () => { polls.push(clock); return { state: "idle" } as never; },
    sleep: async (ms) => { clock += ms; },
    now: () => clock,
    visible: () => true,
    chip: () => {},
    stopped: () => opens.length >= 2,
  });
  assert.equal(polls.length, POLL_MAX);
  assert.equal(opens[1] - opens[0], 50 + 1000 + POLL_MAX * POLL_MS);
});

test("a stream that is refused at once keeps the backoff growing", async () => {
  const server = await startViewerServer({ refuse: "4 viewers already" });
  try {
    const sleeps: number[] = [];
    const chips: string[] = [];
    let n = 0;
    let clock = 0;
    await keepPlaying({
      open: () => openHttpCast({ base: server.url }),
      play: async (cast) => { n++; clock += 50; return await cast.ended; },
      state: () => castState(server.url),
      sleep: async (ms) => { sleeps.push(ms); clock += ms; },
      now: () => clock,
      visible: () => true,
      chip: (_s, w) => chips.push(w),
      stopped: () => n >= 5,
    });
    assert.deepEqual(chips.filter((w) => w.startsWith("again")), ["again in 1 s", "again in 2 s", "again in 4 s", "again in 5 s"]);
    assert.ok(chips.some((w) => /4 viewers already/.test(w)), "the reason is shown");
  } finally {
    await server.close();
  }
});

test("a hidden page holds no stream and goes on when shown", async () => {
  const server = await startViewerServer();
  try {
    let shown = false;
    let opens = 0;
    let sleeps = 0;
    let stopped = false;
    await keepPlaying({
      open: async () => { opens++; stopped = true; return await openHttpCast({ base: server.url }); },
      play: async (cast) => { await cast.stop("test"); return "test"; },
      state: () => castState(server.url),
      sleep: async () => { if (++sleeps === 3) shown = true; },
      visible: () => shown,
      chip: () => {},
      stopped: () => stopped,
    });
    assert.equal(opens, 1);
    assert.ok(sleeps >= 3, "it idled while hidden");
  } finally {
    await server.close();
  }
});

/** The segments of a fragments object over the recorded clip. */
function fragmentsOver(units: Uint8Array[], fps = 30) {
  const out: Uint8Array[] = [];
  const f = new Fragments((s) => out.push(s), { w: 640, h: 360, fps });
  units.forEach((u, i) => f.push(u, 5_000_000 + i * Math.round(1e6 / fps)));
  f.flush();
  return { f, out };
}

const trunSizes = (seg: Uint8Array) => {
  const moof = parseBoxes(seg).find((b) => b.type === "moof")!;
  const traf = parseBoxes(seg, moof.data, moof.start + moof.size).find((b) => b.type === "traf")!;
  const kids = parseBoxes(seg, traf.data, traf.start + traf.size);
  const tfdt = kids.find((b) => b.type === "tfdt")!;
  const trun = kids.find((b) => b.type === "trun")!;
  const dv = new DataView(seg.buffer, seg.byteOffset, seg.byteLength);
  const n = dv.getUint32(trun.data + 4);
  let dur = 0;
  for (let i = 0; i < n; i++) dur += dv.getUint32(trun.data + 12 + i * 16);
  return { n, dur, tfdt: Number(dv.getBigUint64(tfdt.data + 4)) };
};

test("fragments start with the init at a key frame and leave neither a hole nor an overlap", () => {
  const units = accessUnits(new Uint8Array(readFileSync(new URL("./fixtures/clip.h264", import.meta.url))));
  // a delta frame first: nothing is emitted until the key frame
  const lead = [units[1], ...units];
  const out: Uint8Array[] = [];
  const f = new Fragments((s) => out.push(s), { w: 640, h: 360, fps: 30 });
  lead.forEach((u, i) => f.push(u, 5_000_000 + i * 33_333));
  f.flush();
  assert.ok(avcC(out[0]), "the first segment is the init");
  assert.equal(f.epochUs, 5_000_000 + 33_333, "time 0 is the first key frame");
  let end = 0;
  let samples = 0;
  for (const seg of out.slice(1)) {
    const t = trunSizes(seg);
    assert.equal(t.tfdt, end, "each fragment starts where the last one ended");
    end += t.dur;
    samples += t.n;
  }
  assert.equal(samples, units.length - 1, "all but the newest unit, which waits for its duration");
  assert.ok(Math.abs(end - (units.length - 1) * 33_333 * 0.09) < 5, `${end} ticks`);
});

test("the level patch path: the lowered codec and init are the stream's with 4.2", () => {
  const units = accessUnits(new Uint8Array(readFileSync(new URL("./fixtures/clip.h264", import.meta.url))));
  const { f } = fragmentsOver(units);
  assert.equal(f.codec!.slice(-2), "34", "the clip says level 5.2");
  assert.equal(f.loweredCodec!.slice(-2), "2a");
  assert.equal(avcC(f.loweredInit!)![3], 42);
});

test("the latency estimate follows the stamps and the clocks", () => {
  // the device clock runs 3 s ahead of the page; a ping with a 20 ms round trip
  const ping = { t: 1_000_000, deviceUs: 1_000_000 + 3_000_000 + 10_000, rttMs: 20 };
  assert.equal(clockOffsetUs(ping), 3_000_000);
  const sync = new ClockSync();
  sync.add(ping);
  sync.add({ ...ping, rttMs: 400, deviceUs: ping.deviceUs + 190_000 });
  assert.equal(sync.offsetUs, 3_000_000, "the slow ping does not replace the quick one");
  // a frame stamped at device time 4.1 s shown when the page clock reads 1.5 s: 3 + 1.5 - 4.1 = 0.4 s
  assert.equal(Math.round(latencyMs(1_500_000, sync.offsetUs, 4_100_000)!), 400);
  assert.equal(latencyMs(1_500_000, null, 4_100_000), null, "no estimate before a ping");
  assert.equal(median([90, 20, 30]), 30, "one late picture does not move it");
  assert.equal(median([]), null);
  assert.deepEqual([23.4, 999, 1240].map(delayText), ["23 ms", "999 ms", "1.2 s"]);
});

test("the card says what to do on this system", () => {
  assert.match(cardAdvice("Mozilla/5.0 (iPhone; CPU iPhone OS 16_0 like Mac OS X)", false), /iOS 17\.1/);
  assert.match(cardAdvice("Mozilla/5.0 (Linux; Android 14)", false), /Chrome/);
  assert.match(cardAdvice("Mozilla/5.0 (X11; Linux x86_64)", false), /Chrome/);
});

test("fetch options reach the stream, /api/cast and /api/ping", async () => {
  const server = await startViewerServer();
  try {
    const seen: { url: string; init: CastRequestInit }[] = [];
    const recording: typeof fetch = (input, init) => { seen.push({ url: String(input), init: init ?? {} }); return fetch(input, init); };
    const init: CastRequestInit = { targetAddressSpace: "local", credentials: "omit" };
    await castState(server.url, { fetch: recording, init });
    await pingDevice(server.url, { fetch: recording, init });
    const cast = await openHttpCast({ base: server.url, fetch: recording, init });
    await cast.stop("test");
    assert.equal(seen.length, 3);
    for (const r of seen) {
      assert.equal(r.init.targetAddressSpace, "local", `${r.url} carries targetAddressSpace`);
      assert.equal(r.init.credentials, "omit", `${r.url} carries the rest of the options`);
      assert.equal(r.init.cache, "no-store");
    }
    assert.ok(seen[2].init.signal, "the stream keeps its own abort signal");
    await castState(server.url, recording);
    assert.equal(seen.length, 4, "a bare fetch function still works");
  } finally {
    await server.close();
  }
});

test("a playhead that caught up waits for a small cushion, then goes on", () => {
  assert.equal(cushionAction(0.005, false), "pause");
  assert.equal(cushionAction(0.08, false), null, "data ahead: keep playing");
  assert.equal(cushionAction(0.1, true), null, "held until the cushion is there");
  assert.equal(cushionAction(CUSHION_S, true), "play");
});

test("an iPhone, which has ManagedMediaSource and no MediaSource, is asked about the codec through the managed one", () => {
  const asked: string[] = [];
  const managed = { isTypeSupported: (t: string) => { asked.push(t); return true; } } as unknown as typeof MediaSource;
  assert.equal(sourceClass({ ManagedMediaSource: managed }), managed);
  assert.equal(canPlay("avc1.640034", { ManagedMediaSource: managed }), true);
  assert.deepEqual(asked, ['video/mp4; codecs="avc1.640034"']);
  assert.equal(canPlay("avc1.640034", {}), false, "no source at all");
});

test("fragments queued behind a busy SourceBuffer go in as one append", () => {
  const q = [Uint8Array.of(1, 2), Uint8Array.of(3), Uint8Array.of(4, 5)];
  assert.deepEqual([...takeQueued(q)!], [1, 2, 3, 4, 5]);
  assert.equal(q.length, 0);
  assert.equal(takeQueued(q), null);
});

test("a stamp that goes back continues the timeline instead of landing in the past", () => {
  const units = accessUnits(new Uint8Array(readFileSync(new URL("./fixtures/clip.h264", import.meta.url))));
  const out: Uint8Array[] = [];
  const f = new Fragments((s) => out.push(s), { w: 640, h: 360, fps: 30 });
  // 30 frames, then the bridge's clock starts over (a source restart), 30 more
  units.forEach((u, i) => f.push(u, i < 30 ? 9_000_000 + i * 33_333 : 1_000_000 + (i - 30) * 33_333));
  f.flush();
  let end = 0;
  let n = 0;
  for (const seg of out.slice(1)) {
    const t = trunSizes(seg);
    assert.equal(t.tfdt, end, "each fragment starts where the last one ended");
    end += t.dur;
    n += t.n;
  }
  assert.equal(n, units.length - 1);
  assert.ok(Math.abs(end - (units.length - 1) * 3000) < 10, `${end} ticks: one frame each, no jump`);
});

test("a key frame with another SPS ends the session instead of feeding the old init segment", () => {
  const units = accessUnits(new Uint8Array(readFileSync(new URL("./fixtures/clip.h264", import.meta.url))));
  const out: Uint8Array[] = [];
  const why: string[] = [];
  const f = new Fragments((s) => out.push(s), { w: 640, h: 360, fps: 30 }, (w) => why.push(w));
  units.slice(0, 15).forEach((u, i) => f.push(u, i * 33_333));
  const other = units[15].slice();
  const sps = splitAnnexB(other).find((n) => n.type === 7)!;
  other[sps.start + 3] ^= 1;
  f.push(other, 15 * 33_333);
  assert.deepEqual(why, ["the stream changed"]);
  assert.equal(out.filter((s) => avcC(s)).length, 1, "no second init segment from the changed stream");
});

test("the watchdog ends a session with no picture or a frozen one, and lets a moving one run", () => {
  let now = 0;
  const w = new Watchdog(() => now);
  now = FIRST_PICTURE_MS - 1;
  assert.equal(w.check(null), null);
  now = FIRST_PICTURE_MS;
  assert.equal(w.check(null), "no picture");
  const m = new Watchdog(() => now);
  for (let i = 0; i < 20; i++) { now += 2000; assert.equal(m.check(i), null, "moving"); }
  now += FROZEN_MS - 1;
  assert.equal(m.check(19), null);
  now += 1;
  assert.equal(m.check(19), "the picture stopped");
});

test("no request carries a header of its own: from the https app that would be a preflight the bridge refuses", async () => {
  const server = await startViewerServer();
  try {
    const seen: RequestInit[] = [];
    const recording: typeof fetch = (input, init) => { seen.push(init ?? {}); return fetch(input, init); };
    await castState(server.url, recording);
    await pingDevice(server.url, recording);
    const cast = await openHttpCast({ base: server.url, fetch: recording });
    await cast.stop("test");
    assert.equal(seen.length, 3);
    for (const init of seen) assert.equal(init.headers, undefined);
  } finally {
    await server.close();
  }
});

test("a stream refused before its INFO says why at once", async () => {
  const began = Date.now();
  await assert.rejects(openHttpCast({ fetch: async () => new Response("busy", { status: 503 }) }), /answered 503/);
  const closed = (async () => new Response(new ReadableStream({ start: (c) => c.close() }))) as typeof fetch;
  await assert.rejects(openHttpCast({ fetch: closed }), /ended before its INFO/);
  assert.ok(Date.now() - began < 1000, "not after the 5 s INFO timeout");
});
