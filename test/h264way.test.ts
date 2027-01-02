// Which way plays H.264 on the phone page (web/viewer/h264way.ts), and what the WebCodecs player asks
// the browser (web/player.ts). No browser: viewer-browser.test.ts has the real ones.
import assert from "node:assert/strict";
import { test } from "node:test";
import { accessUnit } from "../web/h264.ts";
import { H264Player } from "../web/player.ts";
import { H264Way, NO_PICTURE_MS, TRIAL_MS, type DecoderEvents } from "../web/viewer/h264way.ts";
import { fixtureUnits } from "./viewer_server.ts";

const DATA = new Uint8Array(1);

function rig(hasDecoder = true) {
  let clock = 0;
  const log: string[] = [];
  const way = new H264Way(hasDecoder, () => clock);
  let decoder!: DecoderEvents;
  const output = (name: string) => ({ push: (_: Uint8Array, pts: number) => { log.push(`${name} ${pts}`); }, close: () => { log.push(`${name} closed`); } });
  const open = () => way.open({
    webcodecs: (events) => { decoder = events; return output("webcodecs"); },
    media: () => output("mse"),
    shown: (pts) => log.push(`shown ${pts}`),
    failed: (why) => log.push(`failed: ${why}`),
    gaveUp: (why) => log.push(`gave up: ${why}`),
  });
  return { way, log, open, at: (ms: number) => { clock = ms; }, decoder: () => decoder };
}

test("a browser without a decoder plays with MediaSource", () => {
  const r = rig(false);
  r.open().push(DATA, 1);
  assert.deepEqual(r.log, ["mse 1"]);
});

test("a decoder that cannot be set up hands the running stream to MediaSource, for the next streams too", () => {
  const r = rig();
  const out = r.open();
  out.push(DATA, 1);
  r.decoder().failed("no");
  out.push(DATA, 2);
  r.decoder().failed("again");
  r.decoder().shown(1);
  out.close();
  assert.deepEqual(r.log, ["webcodecs 1", "webcodecs closed", "gave up: no", "mse 2", "mse closed"]);
  assert.equal(r.way.way, "mse");
  r.open().push(DATA, 3);
  assert.equal(r.log.at(-1), "mse 3");
});

test("a decoder that fails in the first second is given up, a later failure ends only the stream", () => {
  for (const [ms, last] of [[TRIAL_MS - 1, "gave up: broke"], [TRIAL_MS, "failed: broke"]] as const) {
    const r = rig();
    r.open().push(DATA, 1);
    r.at(500);
    r.decoder().shown(1);
    r.at(500 + ms);
    r.decoder().failed("broke");
    assert.equal(r.log.at(-1), last);
  }
});

test("a decoder that stays silent is given up at the data after three seconds", () => {
  const r = rig();
  const out = r.open();
  out.push(DATA, 1);
  r.at(NO_PICTURE_MS - 1);
  out.push(DATA, 2);
  r.at(NO_PICTURE_MS);
  out.push(DATA, 3);
  assert.deepEqual(r.log.slice(1), ["webcodecs 2", "webcodecs closed", "gave up: the decoder gave no picture", "mse 3"]);
});

test("a decoder that has shown a picture may pause", () => {
  const r = rig();
  const out = r.open();
  out.push(DATA, 1);
  r.decoder().shown(1);
  r.at(60_000);
  out.push(DATA, 2);
  assert.equal(r.log.at(-1), "webcodecs 2");
});

test("a decoder that reports a failure while it is closed does not start MediaSource twice", () => {
  const way = new H264Way(true, () => 0);
  const log: string[] = [];
  let decoder!: DecoderEvents;
  const out = way.open({
    webcodecs: (events) => { decoder = events; return { push: () => {}, close: () => events.failed("closed") }; },
    media: () => { log.push("media"); return { push: () => {}, close: () => {} }; },
    shown: () => {},
    failed: (why) => log.push(`failed: ${why}`),
  });
  out.push(DATA, 1);
  decoder.failed("no");
  assert.deepEqual(log, ["media"]);
});

test("a decoder that ends with its stream is not given up", () => {
  const r = rig();
  r.open().close();
  r.decoder().failed("closed");
  assert.equal(r.way.way, "webcodecs");
});

/** Pushes the clip's first key frame at a player whose browser is `decoder`; what was asked, configured and failed. */
async function setUp(o: { takes: (codec: string) => boolean; configure?: () => void }) {
  const asked: string[] = [];
  const configured: string[] = [];
  const failed: string[] = [];
  class Decoder {
    static async isConfigSupported(c: VideoDecoderConfig) { asked.push(c.codec); return { supported: o.takes(c.codec) }; }
    state = "unconfigured";
    configure(c: VideoDecoderConfig) { o.configure?.(); configured.push(c.codec); this.state = "configured"; }
    close() { this.state = "closed"; }
  }
  const g = globalThis as unknown as { VideoDecoder?: unknown; EncodedVideoChunk?: unknown };
  g.VideoDecoder = Decoder;
  g.EncodedVideoChunk = class {};
  try {
    const p = new H264Player({} as HTMLCanvasElement, (why) => failed.push(why));
    const key = fixtureUnits()[0];
    await p.push(key, 0, accessUnit(key));
    p.close();
  } finally {
    delete g.VideoDecoder;
    delete g.EncodedVideoChunk;
  }
  return { asked, configured, failed };
}

test("the player asks for the stream's codec, then for the same at level 4.2", async () => {
  assert.deepEqual(await setUp({ takes: () => true }), { asked: ["avc1.640034"], configured: ["avc1.640034"], failed: [] });
  assert.deepEqual(await setUp({ takes: (c) => c.endsWith("2a") }), { asked: ["avc1.640034", "avc1.64002a"], configured: ["avc1.64002a"], failed: [] });
});

test("a codec the browser refuses, and a decoder that throws when it is set up, are failures the page hears of", async () => {
  assert.match((await setUp({ takes: () => false })).failed.join(), /cannot decode/);
  assert.match((await setUp({ takes: () => true, configure: () => { throw new Error("no hardware"); } })).failed.join(), /no hardware/);
});
