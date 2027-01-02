// The page in WebKit and Chromium, opened by the machine's address over plain HTTP as a phone opens it
// (localhost would be a secure context). TG_VIEWER_PLAYWRIGHT is the path of an installed playwright.
import assert from "node:assert/strict";
import { networkInterfaces } from "node:os";
import { test } from "node:test";
import { pathToFileURL } from "node:url";
import contract from "../contract.json" with { type: "json" };
import { fixtureUnits, startViewerServer, type ViewerServerOptions } from "./viewer_server.ts";

interface Page {
  goto: (url: string) => Promise<unknown>;
  addInitScript: (source: string) => Promise<unknown>;
  waitForFunction: (source: string, arg?: unknown, o?: { timeout: number }) => Promise<unknown>;
  evaluate: <T>(source: string) => Promise<T>;
  screenshot: (o: { path: string }) => Promise<unknown>;
}
interface Browser { newPage: (o: object) => Promise<Page>; close: () => Promise<void> }
type Engine = "webkit" | "chromium";

const playwright = process.env.TG_VIEWER_PLAYWRIGHT;
const address = Object.values(networkInterfaces()).flat().find((i) => i?.family === "IPv4" && !i.internal)?.address;
const skip = !playwright ? "TG_VIEWER_PLAYWRIGHT is not set" : !address && "this machine has no address but localhost";

/** Plays until the page says live and knows its delay; `before` runs in the page ahead of its own script. */
async function play(engine: Engine, o: { name?: string; before?: string; hash?: string; userAgent?: string; stream?: ViewerServerOptions } = {}) {
  const { default: engines } = await import(pathToFileURL(playwright!).href) as { default: Record<Engine, { launch: () => Promise<Browser> }> };
  const server = await startViewerServer({ units: fixtureUnits(), fps: 30, w: 640, h: 360, host: "0.0.0.0", ...o.stream });
  const browser = await engines[engine].launch();
  try {
    const page = await browser.newPage({ viewport: { width: 393, height: 700 }, ...(o.userAgent ? { userAgent: o.userAgent } : {}) });
    if (o.before) await page.addInitScript(o.before);
    await page.goto(`http://${address}:${server.port}/${o.hash ?? ""}`);
    await page.waitForFunction(`document.getElementById("chip").textContent === "live" && /delay \\d/.test(document.getElementById("stat").textContent)`, null, { timeout: 20_000 });
    if (process.env.TG_VIEWER_SHOTS) await page.screenshot({ path: `${process.env.TG_VIEWER_SHOTS}/${engine}-${o.name ?? "plain"}.png` });
    const seen = await page.evaluate<{ secure: boolean; player: string; stat: string; faster: string | null }>(
      `({ secure: isSecureContext, player: document.documentElement.dataset.player, stat: document.getElementById("stat").textContent,
        faster: document.getElementById("notice").hidden ? null : document.getElementById("notice").href })`);
    return { ...seen, streams: server.requests.filter((r) => r.includes("/cast/stream")).length };
  } finally {
    await browser.close();
    await server.close();
  }
}

// headless Chromium names itself HeadlessChrome
const CHROME = "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/161.0.0.0 Safari/537.36";
const BREAKS_AT_SET_UP = "VideoDecoder.prototype.configure = () => { throw new Error('no hardware'); };";
const BREAKS_AFTER_A_PICTURE = `const Real = VideoDecoder;
  window.VideoDecoder = class extends Real {
    constructor(o) { super({ error: o.error, output: (f) => { o.output(f); if (!window.broke) { window.broke = true; o.error(new Error("broke")); } } }); }
  };`;

test("WebKit plays with WebCodecs on a plain page", { skip }, async () => {
  const r = await play("webkit");
  assert.equal(r.secure, false);
  assert.equal(r.player, "webcodecs", JSON.stringify(r));
  assert.match(r.stat, /WebCodecs/);
  assert.equal(r.faster, null, "nothing better to offer");
});

test("Chromium has no decoder on a plain page and plays with MediaSource", { skip }, async () => {
  const r = await play("chromium", { userAgent: CHROME });
  assert.equal(r.secure, false);
  assert.equal(r.player, "mse", JSON.stringify(r));
  assert.match(r.stat, /MediaSource/);
  const page = contract.viewer.secure_page;
  if (page) assert.ok(r.faster?.startsWith(`${page}#goggles=${address}:`), String(r.faster));
  else assert.equal(r.faster, null);
});

test("#mse skips the decoder", { skip }, async () => {
  assert.equal((await play("webkit", { name: "mse", hash: "#mse" })).player, "mse");
});

for (const [when, before] of [["at set-up", BREAKS_AT_SET_UP], ["after its first picture", BREAKS_AFTER_A_PICTURE]]) {
  test(`a decoder that breaks ${when} hands over to MediaSource on the same connection`, { skip }, async () => {
    const r = await play("webkit", { name: `broken ${when}`, before });
    assert.equal(r.player, "mse", JSON.stringify(r));
    assert.equal(r.streams, 1);
    assert.ok(Number(/delay (\d+) ms/.exec(r.stat)?.[1]) >= 50, `not the decoder's delay: ${r.stat}`);
  });
}
