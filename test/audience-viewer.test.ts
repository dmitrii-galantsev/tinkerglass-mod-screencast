// The viewer's Audience tiles (web/viewer/audience.ts): the geometry and labels always, and in a real
// browser (TG_VIEWER_CHROMIUM names one) a click inside tile 5 of an 8-tile mosaic posts slot=5.
import assert from "node:assert/strict";
import { test } from "node:test";
import { bars, label, parseAudience, pictureRect, tileRect, type Tile } from "../web/viewer/audience.ts";
import { fixtureUnits, startViewerServer } from "./viewer_server.ts";
import { launchPage } from "./viewer_browser.ts";

const tile = (slot: number, o: Partial<Tile> = {}): Tile => ({ slot, band: "R", ch: slot + 1, mhz: 5658 + slot * 37, state: "live", dbm: -52, age_ms: 100, ...o });
const eight = { tiles: Array.from({ length: 8 }, (_, i) => tile(i)), selected: 2 };

test("tiles sit where the contract says: 2x2 of 320x240 up to four (three: one big, two small), else 4x2 of 160x240", () => {
  assert.deepEqual([0, 1, 2].map((i) => tileRect(i, 3)), [
    { x: 0, y: 80, w: 428, h: 320 }, { x: 428, y: 80, w: 212, h: 160 }, { x: 428, y: 240, w: 212, h: 160 }]);
  assert.deepEqual([0, 1, 2, 3].map((i) => tileRect(i, 4)), [
    { x: 0, y: 0, w: 320, h: 240 }, { x: 320, y: 0, w: 320, h: 240 }, { x: 0, y: 240, w: 320, h: 240 }, { x: 320, y: 240, w: 320, h: 240 }]);
  assert.deepEqual(tileRect(1, 2), { x: 320, y: 0, w: 320, h: 240 });
  assert.deepEqual([0, 3, 4, 5, 7].map((i) => tileRect(i, 8)), [
    { x: 0, y: 0, w: 160, h: 240 }, { x: 480, y: 0, w: 160, h: 240 }, { x: 0, y: 240, w: 160, h: 240 }, { x: 160, y: 240, w: 160, h: 240 }, { x: 480, y: 240, w: 160, h: 240 }]);
  assert.deepEqual(tileRect(0, 5), { x: 0, y: 0, w: 160, h: 240 }, "five tiles are already the narrow grid");
});

test("the picture is letterboxed like object-fit: contain", () => {
  assert.deepEqual(pictureRect(800, 600, 640, 480), { x: 0, y: 0, w: 800, h: 600 });
  assert.deepEqual(pictureRect(390, 844, 640, 480), { x: 0, y: (844 - 292.5) / 2, w: 390, h: 292.5 });
  assert.deepEqual(pictureRect(1600, 600, 640, 480), { x: 400, y: 0, w: 800, h: 600 });
});

test("a tile reads as its channel, MHz and bars; no signal has no bars", () => {
  assert.equal(label(tile(4, { ch: 5, mhz: 5806 })), "R5 5806");
  assert.deepEqual([-50, -60, -70, -80, -95].map((dbm) => bars(tile(0, { dbm }))), [4, 3, 2, 1, 0]);
  assert.equal(bars(tile(0, { state: "none", dbm: -40 })), 0);
  assert.equal(bars(tile(0, { state: "stale", dbm: -60 })), 3, "the last picture keeps its signal");
});

test("only the bridge's own answer is drawn", () => {
  assert.deepEqual(parseAudience(eight)?.tiles.length, 8);
  assert.equal(parseAudience(eight)?.selected, 2);
  assert.equal(parseAudience(null), null);
  assert.equal(parseAudience({ tiles: [], selected: 0 }), null);
  assert.equal(parseAudience({ tiles: Array.from({ length: 9 }, (_, i) => tile(i)), selected: 0 }), null);
  assert.equal(parseAudience({ tiles: [tile(1)], selected: 0 }), null, "slots count from 0");
  assert.equal(parseAudience({ tiles: [{ ...tile(0), state: "dead" }], selected: 0 }), null);
  assert.equal(parseAudience({ tiles: [{ ...tile(0), band: "<b>" }], selected: 0 }), null);
});

const chromium = process.env.TG_VIEWER_CHROMIUM;

test("a click inside tile 5 of an 8-tile mosaic posts slot=5, with the control header; labels and states are drawn",
  { skip: !chromium && "TG_VIEWER_CHROMIUM is not set" }, async () => {
    const server = await startViewerServer({ units: fixtureUnits(), fps: 30, w: 640, h: 480, audience: eight });
    const page = await launchPage(chromium!, { w: 800, h: 600 });
    try {
      const { cdp } = page;
      await cdp.send("Runtime.enable");
      await cdp.send("Page.enable");
      await cdp.send("Page.navigate", { url: `${server.url}/` });
      const value = async (expression: string) => (await cdp.send("Runtime.evaluate", { expression })).result?.result?.value;
      let n = 0;
      for (let i = 0; i < 100 && n < 8; i++) {
        await new Promise((ok) => setTimeout(ok, 200));
        n = Number(await value(`document.querySelectorAll("#aud button").length`));
      }
      assert.equal(n, 8, "the tiles appear once the stream plays and the bridge has an audience");
      assert.equal(await value(`document.getElementById("aud").hidden`), false);
      assert.equal(await value(`document.querySelector('#aud button[data-slot="5"] .txt').textContent`), label(eight.tiles[5]));
      // the viewport is 4:3 like the picture: tile 5 is x 160..320, y 240..480 of 640x480 scaled to it
      const vw = Number(await value(`innerWidth`)), vh = Number(await value(`innerHeight`));
      const box = pictureRect(vw, vh, 640, 480);
      const r = tileRect(5, 8);
      const x = box.x + (r.x + r.w / 2) * (box.w / 640), y = box.y + (r.y + r.h / 2) * (box.h / 480);
      const rect = JSON.parse(String(await value(`JSON.stringify(document.querySelector('#aud button[data-slot="5"]').getBoundingClientRect())`)));
      assert.ok(Math.abs(rect.left + rect.width / 2 - x) < 1 && Math.abs(rect.top + rect.height / 2 - y) < 1, `the tile is where the contract puts it: ${JSON.stringify(rect)} vs ${x},${y}`);
      const fullscreen0 = await value(`document.fullscreenElement === null`);
      for (const type of ["mousePressed", "mouseReleased"]) await cdp.send("Input.dispatchMouseEvent", { type, x, y, button: "left", clickCount: 1 });
      for (let i = 0; i < 50 && !server.picks.length; i++) await new Promise((ok) => setTimeout(ok, 100));
      assert.deepEqual(server.picks, [{ target: "/cast/audience/pick?slot=5", control: "1" }]);
      assert.equal(fullscreen0, await value(`document.fullscreenElement === null`), "the tap was the tile's, not the page's");
      for (let i = 0; i < 20 && !(await value(`document.getElementById("aud").hidden`)); i++) await new Promise((ok) => setTimeout(ok, 50));
      assert.equal(await value(`document.getElementById("aud").hidden`), true, "the tiles step aside while the picture changes");
    } finally {
      await page.close();
      await server.close();
    }
  });

test("without an audience nothing is drawn and nothing is posted", { skip: !chromium && "TG_VIEWER_CHROMIUM is not set" }, async () => {
  const server = await startViewerServer({ units: fixtureUnits(), fps: 30, w: 640, h: 480 });
  const page = await launchPage(chromium!, { w: 800, h: 600 });
  try {
    const { cdp } = page;
    await cdp.send("Runtime.enable");
    await cdp.send("Page.enable");
    await cdp.send("Page.navigate", { url: `${server.url}/` });
    await new Promise((ok) => setTimeout(ok, 4000));
    const v = await cdp.send("Runtime.evaluate", { expression: `document.querySelectorAll("#aud button").length + "/" + document.getElementById("aud").hidden` });
    assert.equal(v.result?.result?.value, "0/true");
    assert.deepEqual(server.picks, []);
  } finally {
    await page.close();
    await server.close();
  }
});
