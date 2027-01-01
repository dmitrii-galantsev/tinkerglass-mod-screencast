// The secure page's wait for the goggles (web/viewer/ask.ts) with a browser and a bridge that the test plays, on a fake clock.
import assert from "node:assert/strict";
import { test } from "node:test";
import { ASKED, BLOCKED, SILENT, untilAnswered, WELCOME } from "../web/viewer/ask.ts";
import type { Permission } from "../web/viewer/remote.ts";

interface World { state: Permission; reachable: boolean; at: [ms: number, what: (w: World) => void][]; press: () => void }

/** Runs until connected or endMs; a request while the browser asks dies after the bridge's 2 s. */
async function run(start: Permission, at: World["at"], { reachable = true, allowed = false, endMs = 60_000 } = {}) {
  let now = 0;
  let press = () => {};
  const w: World = { state: start, reachable, at, press: () => press() };
  const words: string[] = [];
  const requests: number[] = [];
  const timers: [number, () => void][] = at.map(([ms, what]) => [ms, () => what(w)]);
  const after = (ms: number) => new Promise<void>((ok) => timers.push([now + ms, ok]));
  let connected: number | null = null;
  void untilAnswered({
    permission: async () => w.state,
    answers: async (ms) => {
      requests.push(now);
      if (!w.reachable) { await after(Math.min(ms, 3000)); return false; }
      if (w.state === "granted" || allowed) return true;
      await after(2000);
      return false;
    },
    show: ([title]) => { words.push(title); return new Promise((ok) => { press = ok; }); },
    sleep: after,
  }).then(() => { connected = now; });
  while (connected === null && now < endMs) {
    await new Promise((ok) => setImmediate(ok));
    timers.sort((a, b) => a[0] - b[0]);
    const next = timers.shift();
    if (!next) break;
    now = next[0];
    next[1]();
  }
  return { connected, words, requests };
}
const press = (w: World) => w.press();
const becomes = (state: Permission) => (w: World) => { w.state = state; };

test("an answer after 10 s connects at once, asked only once and never called silent", async () => {
  const r = await run("prompt", [[1000, press], [11_000, becomes("granted")]]);
  assert.ok(r.connected !== null && r.connected >= 11_000 && r.connected <= 11_500, String(r.connected));
  assert.deepEqual(r.words, [WELCOME[0], ASKED[0]]);
  assert.equal(r.requests.length, 2, "the one that asks and the one that is allowed");
});

test("blocked: says how to allow it, and connects when it is", async () => {
  const r = await run("prompt", [[1000, press], [11_000, becomes("denied")], [20_000, becomes("granted")]]);
  assert.deepEqual(r.words, [WELCOME[0], ASKED[0], BLOCKED[0]]);
  assert.ok(r.connected !== null && r.connected <= 20_500, String(r.connected));
});

test("a question that was closed comes back with the button only", async () => {
  const r = await run("prompt", [[1000, press], [30_000, press], [31_000, becomes("granted")]]);
  assert.deepEqual(r.requests.filter((t) => t < 30_000).length, 1);
  assert.ok(r.connected !== null && r.connected <= 31_500, String(r.connected));
});

test("allowed, but out of reach: goes on trying and connects by itself", async () => {
  const r = await run("granted", [[20_000, (w) => { w.reachable = true; }]], { reachable: false });
  assert.deepEqual(r.words, [SILENT[0]]);
  assert.ok(r.connected !== null && r.connected <= 26_000, String(r.connected));
});

test("a browser that does not tell is asked again in the background", async () => {
  const r = await run("unknown", [[1000, press], [15_000, becomes("granted")]]);
  assert.deepEqual(r.words, [WELCOME[0], ASKED[0]]);
  assert.ok(r.requests.length > 3);
  assert.ok(r.connected !== null && r.connected <= 18_000, String(r.connected));
});

test("a browser that asks nothing connects at the press", async () => {
  for (const state of ["prompt", "unknown"] as const)
    assert.equal((await run(state, [[1000, press]], { allowed: true })).connected, 1000, state);
});
