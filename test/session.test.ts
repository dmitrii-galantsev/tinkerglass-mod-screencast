// The shared H.264 session controller (web/session.ts): start/stop and teardown guards for both
// CastView and the web app's ScreenView. No WebCodecs or canvas: fake player and stream opener.
import assert from "node:assert/strict";
import { test } from "node:test";
import type { PanelClient } from "#tg/panel";
import type { AccessUnit } from "../web/h264.ts";
import type { PlayerEvents } from "../web/player.ts";
import { CastSession, type SessionOpenOptions, type SessionPlayer, type SessionStream } from "../web/session.ts";
import { PIXFMT, VERSION } from "../web/wire.ts";

const tick = () => new Promise<void>((ok) => setTimeout(ok, 0));

function deferred<T>() {
  let resolve!: (value: T) => void;
  let reject!: (error: unknown) => void;
  const promise = new Promise<T>((ok, bad) => { resolve = ok; reject = bad; });
  return { promise, resolve, reject };
}

function streamFixture() {
  let finish!: (why: string) => void;
  const ended = new Promise<string>((ok) => { finish = ok; });
  const stops: (string | undefined)[] = [];
  const stream: SessionStream = {
    info: { version: VERSION, w: 960, h: 540, fps: 30, pixfmt: PIXFMT.H264 },
    ended,
    stop: async (why) => { stops.push(why); finish(why ?? "stopped"); },
  };
  return { stream, ended, stops, finish: (why: string) => finish(why) };
}

function playerFixture(events: PlayerEvents) {
  const pushed: AccessUnit[] = [];
  let closes = 0;
  const player: SessionPlayer = {
    queue: 0,
    push: (_data, ptsUs, au) => { pushed.push(au); events.shown?.(ptsUs); },
    close: () => { closes++; },
  };
  return { player, pushed, closes: () => closes };
}

function setup(openBehaviour?: (options: SessionOpenOptions, signal: AbortSignal) => Promise<SessionStream>) {
  const opened: { signal: AbortSignal; options: SessionOpenOptions }[] = [];
  const players: ReturnType<typeof playerFixture>[] = [];
  let fail: ((why: string) => void) | undefined;
  const states: { starting: boolean; running: boolean; note: string }[] = [];
  const session = new CastSession({ kind: "usb", client: {} as PanelClient }, {
    canDecode: true,
    pollMs: null,
    createPlayer: (onFail, events) => {
      fail = onFail;
      const p = playerFixture(events);
      players.push(p);
      return p.player;
    },
    open: async (_transport, options) => {
      opened.push({ signal: options.signal, options });
      return openBehaviour ? openBehaviour(options, options.signal) : (await deferred<SessionStream>()).promise;
    },
    onChange: (s) => states.push({ starting: s.starting, running: s.running, note: s.note }),
  });
  return { session, opened, players, states, fail: () => fail };
}

test("session starts, pushes frames, and a natural end closes the player without calling stop", async () => {
  const fixture = streamFixture();
  const pending = deferred<SessionStream>();
  const s = setup(() => pending.promise);
  const starting = s.session.start();
  assert.equal(s.session.state.starting, true);
  assert.equal(s.session.state.running, false);
  pending.resolve(fixture.stream);
  await starting;
  assert.equal(s.session.state.starting, false);
  assert.equal(s.session.state.running, true);
  assert.deepEqual(s.session.state.info, fixture.stream.info);

  s.opened[0].options.health.rx(1);
  s.opened[0].options.health.frame(1, true, 42);
  s.opened[0].options.onFrame(new Uint8Array([0, 0, 0, 1, 0x65]), 42, { key: true });
  await tick();
  assert.equal(s.players[0].pushed.length, 1);
  assert.equal(s.players[0].pushed[0].key, true);

  fixture.finish("the goggles ended the cast: stopped");
  await tick();
  assert.equal(s.session.state.running, false);
  assert.equal(s.session.state.note, "the goggles ended the cast: stopped");
  assert.equal(s.players[0].closes(), 1);
  assert.deepEqual(fixture.stops, [], "the ended event itself does not stop the stream");
  assert.equal(s.session.health.snapshot().frames, 1);

  await s.session.stop();
  assert.deepEqual(fixture.stops, [], "no stream left to stop twice");
  assert.equal(s.players[0].closes(), 1);
  await s.session.dispose();
});

test("session stop aborts a pending start and tears down the late stream once", async () => {
  const fixture = streamFixture();
  const pending = deferred<SessionStream>();
  const s = setup(() => pending.promise);
  const starting = s.session.start();
  assert.equal(s.opened[0].signal.aborted, false);
  const stopping = s.session.stop("stopped here");
  await stopping;
  assert.equal(s.opened[0].signal.aborted, true);
  assert.equal(s.session.state.starting, false);
  assert.equal(s.session.state.running, false);
  assert.equal(s.players[0].closes(), 1);

  pending.resolve(fixture.stream);
  await starting;
  await tick();
  assert.deepEqual(fixture.stops, ["page left"], "the late stream is released, not shown");
  assert.equal(s.session.state.running, false);
  assert.equal(s.players[0].closes(), 1);
  s.opened[0].options.onFrame(new Uint8Array([0, 0, 0, 1, 0x65]), 1, { key: true });
  assert.equal(s.players[0].pushed.length, 0, "frames after a stop are ignored");
  await s.session.dispose();
});

test("session dispose tears down a running stream and emits nothing afterwards", async () => {
  const fixture = streamFixture();
  const pending = deferred<SessionStream>();
  const s = setup(() => pending.promise);
  const starting = s.session.start();
  pending.resolve(fixture.stream);
  await starting;
  const before = s.states.length;
  const disposing = s.session.dispose();
  assert.equal(s.session.dispose(), disposing, "dispose is idempotent");
  await disposing;
  assert.deepEqual(fixture.stops, ["page left"]);
  assert.equal(s.players[0].closes(), 1);
  fixture.finish("finished later");
  await tick();
  assert.equal(s.states.length, before, "no state updates after dispose");
  assert.equal(s.session.state.running, false);
});

test("session dispose during a pending start releases the late stream and ignores later frames", async () => {
  const fixture = streamFixture();
  const pending = deferred<SessionStream>();
  const s = setup(() => pending.promise);
  const starting = s.session.start();
  const before = s.states.length;
  await s.session.dispose();
  assert.equal(s.opened[0].signal.aborted, true);
  assert.equal(s.players[0].closes(), 1);
  pending.resolve(fixture.stream);
  await starting;
  await tick();
  assert.deepEqual(fixture.stops, ["page left"]);
  s.opened[0].options.onFrame(new Uint8Array([0, 0, 0, 1, 0x65]), 1, { key: true });
  assert.equal(s.players[0].pushed.length, 0);
  assert.equal(s.states.length, before);
});

test("session decoder failure stops once and keeps the reason", async () => {
  const fixture = streamFixture();
  const pending = deferred<SessionStream>();
  const s = setup(() => pending.promise);
  const starting = s.session.start();
  pending.resolve(fixture.stream);
  await starting;
  s.fail()!("the H.264 decoder stopped: broken frame");
  await tick();
  assert.equal(s.session.state.running, false);
  assert.equal(s.session.state.note, "the H.264 decoder stopped: broken frame");
  assert.deepEqual(fixture.stops, ["the H.264 decoder stopped: broken frame"]);
  assert.equal(s.players[0].closes(), 1);
  await s.session.stop("stopped");
  assert.equal(fixture.stops.length, 1, "a later stop does not stop the stream twice");
  await s.session.dispose();
});

test("session stop while running clears the note and reports the health as ended", async () => {
  const fixture = streamFixture();
  const pending = deferred<SessionStream>();
  const s = setup(() => pending.promise);
  const starting = s.session.start();
  pending.resolve(fixture.stream);
  await starting;
  s.session.health.rx(100);
  await s.session.stop("done");
  assert.deepEqual(fixture.stops, ["done"]);
  assert.equal(s.session.state.running, false);
  assert.equal(s.session.state.note, "");
  assert.equal(s.players[0].closes(), 1);
  assert.equal(s.session.state.snap?.state, "ended");
  await s.session.dispose();
});
