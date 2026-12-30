// The plain-HTTP page's codec switch (web/viewer/codecswitch.ts): JPEG until the link, not the
// picture, holds it below switch_fps for switch_ms, then H.264 for the rest of the page's session;
// and the reconnect loop coming back at once after a switch (web/viewer/session.ts).
import assert from "node:assert/strict";
import { test } from "node:test";
import type { HttpCast } from "../web/httpcast.ts";
import { CodecSwitch, endedForSwitch, FPS_FALLBACK, FpsFallback, observeAutomatic, SWITCH_FPS, SWITCH_MS, SWITCH_WHY } from "../web/viewer/codecswitch.ts";
import { CODEC_KEY, FPS_KEY, loadPrefs, savePrefs, streamRequest, type Prefs } from "../web/viewer/prefs.ts";
import { AGAIN_MAX, keepPlaying } from "../web/viewer/session.ts";
import { PIXFMT, type Stat } from "../web/wire.ts";

/** one second's STAT: frames the bridge encoded, skipped and sent to this page */
function stat(encoded: number, skipped: number, sent: number, intervalMs = 1000): Stat {
  return {
    deviceUs: 0, intervalMs, inFrames: encoded, sent, dropped: skipped, queue: 0, bytes: sent * 10_000,
    minFrame: 0, maxFrame: 0, keys: sent, lagUs: 0, writeMaxUs: 0,
  } as Stat;
}

/** feeds one STAT a second from t (ms) on; the second at which it switched, or null */
function run(sw: { observe(s: Stat, pixfmt: number, t: number): boolean }, seconds: Stat[], pixfmt: number = PIXFMT.MJPEG, t0 = 0): number | null {
  let t = t0;
  for (const [i, s] of seconds.entries()) {
    t += s.intervalMs;
    if (sw.observe(s, pixfmt, t)) return i + 1;
  }
  return null;
}

test("the contract's switch: 20 fps for 5 s", () => {
  assert.equal(SWITCH_FPS, 20);
  assert.equal(SWITCH_MS, 5000);
  assert.equal(SWITCH_WHY, "switching to");
  assert.equal(FPS_FALLBACK, 48);
});

test("a link that holds 30 fps of a 30 fps picture never switches", () => {
  const sw = new CodecSwitch();
  assert.equal(run(sw, Array(60).fill(stat(30, 0, 30))), null);
  assert.equal(sw.codec, "jpeg");
});

test("a link that carries 12 of 30 fps switches to H.264 after 5 s, not before", () => {
  const sw = new CodecSwitch();
  assert.equal(run(sw, Array(4).fill(stat(12, 18, 12))), null, "4 s is not enough");
  assert.equal(sw.observe(stat(12, 18, 12), PIXFMT.MJPEG, 5000), true, "the 5th low second switches");
  assert.equal(sw.codec, "h264");
});

test("frames the page's socket dropped count as low too", () => {
  const sw = new CodecSwitch();
  assert.equal(run(sw, Array(10).fill(stat(30, 0, 15))), 5);
});

test("a slow picture (snow, 11 fps from the source) is not the link's fault: no switch", () => {
  const sw = new CodecSwitch();
  assert.equal(run(sw, Array(60).fill(stat(11, 0, 11))), null);
  assert.equal(sw.codec, "jpeg");
});

test("one good second restarts the 5 s window", () => {
  const sw = new CodecSwitch();
  const seconds = [...Array(4).fill(stat(12, 18, 12)), stat(25, 0, 25), ...Array(4).fill(stat(12, 18, 12))];
  assert.equal(run(sw, seconds), null);
  assert.equal(sw.observe(stat(12, 18, 12), PIXFMT.MJPEG, 10_000), true, "5 low seconds after the good one");
});

test("an H.264 stream (the liveview, or a source already switched) never starts the window", () => {
  const sw = new CodecSwitch();
  assert.equal(run(sw, Array(10).fill(stat(12, 18, 12)), PIXFMT.H264), null);
  assert.equal(sw.codec, "jpeg");
  assert.equal(run(sw, [...Array(3).fill(stat(12, 18, 12))], PIXFMT.MJPEG, 0), null);
  assert.equal(sw.observe(stat(12, 18, 12), PIXFMT.H264, 4000), false, "a stream of another codec resets it");
  assert.equal(run(sw, Array(4).fill(stat(12, 18, 12)), PIXFMT.MJPEG, 4000), null);
});

test("once on H.264 the page never goes back, whatever the link does (no flapping)", () => {
  const sw = new CodecSwitch();
  assert.equal(run(sw, Array(5).fill(stat(10, 20, 10))), 5);
  // the bridge could still serve JPEG (another page's source); the page keeps asking for H.264
  assert.equal(run(sw, [...Array(30).fill(stat(30, 0, 30)), ...Array(30).fill(stat(10, 20, 10))]), null);
  assert.equal(sw.codec, "h264");
});

test("a page with WebCodecs starts on H.264 and stays", () => {
  const sw = new CodecSwitch("h264");
  assert.equal(run(sw, Array(10).fill(stat(10, 20, 10))), null);
  assert.equal(sw.codec, "h264");
});

test("the reasons a switch ends a stream with, the page's own and the bridge's", () => {
  assert.equal(endedForSwitch(`${SWITCH_WHY} H.264`), true);
  assert.equal(endedForSwitch(`the goggles ended the cast: ${SWITCH_WHY} 60 fps`), true);
  assert.equal(endedForSwitch(`${SWITCH_WHY} the picked settings`), true);
  assert.equal(endedForSwitch("the stream ended"), false);
  assert.equal(endedForSwitch("analog: the H.264 encoder stopped"), false);
});

test("after a switch the page opens again at once; a bridge that keeps refusing gets the backoff", async () => {
  const opens: number[] = [];
  const sleeps: number[] = [];
  const sw = `${SWITCH_WHY} H.264`;
  const reasons = [sw, `the goggles ended the cast: ${SWITCH_WHY} JPEG`, sw, sw, "the stream ended"];
  let clock = 0;
  let i = 0;
  await keepPlaying({
    open: async () => { opens.push(clock); return {} as HttpCast; },
    play: async () => reasons[i++],
    state: async () => ({ state: "live" }) as never,
    sleep: async (ms) => { sleeps.push(ms); clock += ms; },
    now: () => clock,
    visible: () => true,
    chip: () => {},
    stopped: () => i >= reasons.length,
    again: endedForSwitch,
  });
  assert.equal(AGAIN_MAX, 3);
  assert.equal(opens.length, 5);
  assert.deepEqual(opens.slice(0, 4), [0, 0, 0, 0], "three switches in a row come back without a wait");
  assert.deepEqual(sleeps, [1000], "the fourth in a row waits like any other end");
});

test("60 fps falls back to 30 once a JPEG link delivers fewer than 48 of the 60 offered for 5 s, and never goes back", () => {
  const fb = new FpsFallback();
  assert.equal(fb.fps, 60);
  assert.equal(run(fb, Array(60).fill(stat(60, 0, 58))), null, "a link that holds 58 of 60 stays at 60");
  assert.equal(run(fb, Array(4).fill(stat(40, 20, 40))), null);
  assert.equal(fb.observe(stat(40, 20, 40), PIXFMT.MJPEG, 5000), true);
  assert.equal(fb.fps, 30);
  assert.equal(run(fb, Array(60).fill(stat(30, 0, 30))), null, "at 30 it does not look again");
  assert.equal(fb.fps, 30);
});

test("a 30 fps picture (Analog before 60 fps, snow) does not make 60 fall back; H.264 holds its bitrate at 60", () => {
  const fb = new FpsFallback();
  assert.equal(run(fb, Array(30).fill(stat(30, 0, 30))), null);
  assert.equal(run(fb, Array(30).fill(stat(11, 0, 11))), null);
  assert.equal(run(fb, Array(30).fill(stat(40, 20, 40)), PIXFMT.H264), null);
  assert.equal(fb.fps, 60);
});

test("one low link chooses H.264 at 60, not H.264 and the 30 fps fallback together", () => {
  const codec = new CodecSwitch();
  const fps = new FpsFallback();
  const prefs = { codec: "auto" as const, fps: null };
  for (let second = 1; second <= 4; second++) {
    assert.equal(observeAutomatic(codec, fps, prefs, stat(10, 50, 10), PIXFMT.MJPEG, second * 1000), null);
  }
  assert.equal(observeAutomatic(codec, fps, prefs, stat(10, 50, 10), PIXFMT.MJPEG, 5000), "H.264");
  assert.equal(codec.codec, "h264");
  assert.equal(fps.fps, 60);
  assert.deepEqual(streamRequest(prefs, { codec: codec.codec, fps: fps.fps }), { codec: "h264", pick: false, fps: 60 });
});

test("the viewer's own drops do not inflate a 30 fps picture's offered rate to 60", () => {
  const codec = new CodecSwitch();
  const fps = new FpsFallback();
  const prefs = { codec: "jpeg" as const, fps: null };
  for (let second = 1; second <= 5; second++) {
    assert.equal(observeAutomatic(codec, fps, prefs, stat(30, 30, 0), PIXFMT.MJPEG, second * 1000, 30), null);
  }
  assert.equal(fps.fps, 60);
  const high = new FpsFallback();
  for (let second = 1; second <= 4; second++) {
    assert.equal(observeAutomatic(codec, high, prefs, stat(30, 30, 0), PIXFMT.MJPEG, second * 1000, 60), null);
  }
  assert.equal(observeAutomatic(codec, high, prefs, stat(30, 30, 0), PIXFMT.MJPEG, 5000, 60), "30 fps");
});

/** an in-memory localStorage */
function memStore() {
  const m = new Map<string, string>();
  return { getItem: (k: string) => m.get(k) ?? null, setItem: (k: string, v: string) => void m.set(k, v), removeItem: (k: string) => void m.delete(k), m };
}

test("the picks persist per page; Auto and an unpicked rate keep nothing stored", () => {
  const st = memStore();
  assert.deepEqual(loadPrefs(st), { codec: "auto", fps: null });
  assert.deepEqual(loadPrefs(null), { codec: "auto", fps: null });
  savePrefs(st, { codec: "jpeg", fps: 30 });
  assert.equal(st.m.get(CODEC_KEY), "jpeg");
  assert.equal(st.m.get(FPS_KEY), "30");
  assert.deepEqual(loadPrefs(st), { codec: "jpeg", fps: 30 });
  savePrefs(st, { codec: "auto", fps: null });
  assert.equal(st.m.size, 0);
  st.setItem(CODEC_KEY, "vp9");
  st.setItem(FPS_KEY, "25");
  assert.deepEqual(loadPrefs(st), { codec: "auto", fps: null }, "anything else reads as not picked");
});

test("a pick overrides the page's own choice and is sent as picked; Auto sends the page's choice unpicked", () => {
  const auto = { codec: "jpeg" as const, fps: 60 as const };
  const p = (codec: Prefs["codec"], fps: Prefs["fps"]) => streamRequest({ codec, fps }, auto);
  assert.deepEqual(p("auto", null), { codec: "jpeg", pick: false, fps: 60 });
  assert.deepEqual(streamRequest({ codec: "auto", fps: null }, { codec: "h264", fps: 30 }), { codec: "h264", pick: false, fps: 30 });
  assert.deepEqual(p("h264", null), { codec: "h264", pick: true, fps: 60 });
  assert.deepEqual(p("jpeg", 30), { codec: "jpeg", pick: true, fps: 30 });
  assert.deepEqual(p("auto", 60), { codec: "jpeg", pick: false, fps: 60 });
});
