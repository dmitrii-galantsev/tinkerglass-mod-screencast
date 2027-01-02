// Runs the committed viewer page in a headless Chromium against the test server, over the DevTools
// protocol (no browser library): passes when the <video> passes one second and the chip says live.
// `node viewer_browser.ts <chromium> [shot.png]` prints one JSON line; the host test of the same
// name runs it when TG_VIEWER_CHROMIUM names a browser.
import { spawn } from "node:child_process";
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { fixtureUnits, startViewerServer } from "./viewer_server.ts";

export interface BrowserResult {
  ok: boolean;
  player: string;
  currentTime: number;
  chip: string;
  stat: string;
  videoSize: string;
  log: string[];
  ms: number;
  /** one line per sample of a soak run */
  samples?: SoakSample[];
}

export interface SoakSample {
  s: number;
  currentTime: number;
  /** seconds held in the SourceBuffer, all ranges */
  buffered: number;
  ranges: number;
  heapMb: number;
  listeners: number;
  nodes: number;
  chip: string;
  drops: number;
}

const sleep = (ms: number) => new Promise((ok) => setTimeout(ok, ms));

export class Cdp {
  private id = 0;
  private readonly waiting = new Map<number, (v: unknown) => void>();
  readonly events: { method: string; params: Record<string, unknown> }[] = [];
  private readonly ws: WebSocket;
  private constructor(ws: WebSocket) {
    this.ws = ws;
    ws.addEventListener("message", (m) => {
      const msg = JSON.parse(String(m.data));
      if (msg.id) this.waiting.get(msg.id)?.(msg);
      else this.events.push(msg);
    });
  }
  static async open(url: string): Promise<Cdp> {
    const ws = new WebSocket(url);
    await new Promise<void>((ok, fail) => { ws.addEventListener("open", () => ok()); ws.addEventListener("error", () => fail(new Error("CDP socket"))); });
    return new Cdp(ws);
  }
  send(method: string, params: object = {}): Promise<{ result?: { result?: { value?: unknown } & Record<string, unknown>; data?: string } }> {
    const id = ++this.id;
    this.ws.send(JSON.stringify({ id, method, params }));
    return new Promise((ok) => this.waiting.set(id, ok as (v: unknown) => void));
  }
  close() { this.ws.close(); }
}

/** A headless Chromium on about:blank, driven over the DevTools protocol; `close` ends it. */
export async function launchPage(chromium: string, o: { w?: number; h?: number } = {}): Promise<{ cdp: Cdp; close: () => Promise<void> }> {
  const profile = mkdtempSync(join(tmpdir(), "tg-viewer-chromium-"));
  const proc = spawn(chromium, ["--headless=new", "--no-sandbox", "--disable-gpu", "--mute-audio", "--no-first-run",
    "--autoplay-policy=no-user-gesture-required", "--remote-debugging-port=0", `--user-data-dir=${profile}`,
    `--window-size=${o.w ?? 800},${o.h ?? 450}`, "about:blank"], { stdio: "ignore" });
  const close = async () => {
    proc.kill("SIGTERM");
    await sleep(300);
    if (proc.exitCode === null) proc.kill("SIGKILL");
    rmSync(profile, { recursive: true, force: true });
  };
  try {
    let wsUrl = "";
    for (let i = 0; i < 100 && !wsUrl; i++) {
      await sleep(100);
      try {
        const port = readFileSync(join(profile, "DevToolsActivePort"), "utf8").split("\n")[0];
        const list = await (await fetch(`http://127.0.0.1:${port}/json/list`)).json() as { type: string; webSocketDebuggerUrl: string }[];
        wsUrl = list.find((t) => t.type === "page")?.webSocketDebuggerUrl ?? "";
      } catch { /* not up yet */ }
    }
    if (!wsUrl) throw new Error("the browser did not answer on the DevTools port");
    const cdp = await Cdp.open(wsUrl);
    return { cdp, close: async () => { cdp.close(); await close(); } };
  } catch (e) {
    await close();
    throw e;
  }
}

export async function runBrowser(chromium: string, o: { shot?: string; timeoutMs?: number; path?: string; w?: number; h?: number;
  soakS?: number; dropAfter?: number } = {}): Promise<BrowserResult> {
  const started = Date.now();
  const server = await startViewerServer({ units: fixtureUnits(), fps: 30, w: 640, h: 360, dropAfter: o.dropAfter });
  const profile = mkdtempSync(join(tmpdir(), "tg-viewer-chromium-"));
  const proc = spawn(chromium, ["--headless=new", "--no-sandbox", "--disable-gpu", "--mute-audio", "--no-first-run",
    "--autoplay-policy=no-user-gesture-required", "--remote-debugging-port=0", `--user-data-dir=${profile}`,
    `--window-size=${o.w ?? 800},${o.h ?? 450}`, "about:blank"], { stdio: "ignore" });
  const log: string[] = [];
  let cdp: Cdp | null = null;
  try {
    let wsUrl = "";
    for (let i = 0; i < 100 && !wsUrl; i++) {
      await sleep(100);
      try {
        const port = readFileSync(join(profile, "DevToolsActivePort"), "utf8").split("\n")[0];
        const list = await (await fetch(`http://127.0.0.1:${port}/json/list`)).json() as { type: string; webSocketDebuggerUrl: string }[];
        wsUrl = list.find((t) => t.type === "page")?.webSocketDebuggerUrl ?? "";
      } catch { /* not up yet */ }
    }
    if (!wsUrl) throw new Error("the browser did not answer on the DevTools port");
    cdp = await Cdp.open(wsUrl);
    await cdp.send("Runtime.enable");
    await cdp.send("Page.enable");
    await cdp.send("Page.addScriptToEvaluateOnNewDocument", { source: `window.__chips = [];
      new MutationObserver(function () { var c = document.getElementById("chip"); if (c) window.__chips.push(Math.round(performance.now()) + " " + c.textContent); })
        .observe(document, { childList: true, characterData: true, subtree: true });
      ["playing","waiting","stalled","error","emptied","seeking"].forEach(function (n) { document.addEventListener(n, function (e) { window.__chips.push(Math.round(performance.now()) + " ev:" + n); }, true); });` });
    await cdp.send("Page.navigate", { url: `${server.url}${o.path ?? "/"}` });
    const probe = `JSON.stringify({ t: document.getElementById("video").currentTime, chip: document.getElementById("chip").textContent,
      stat: document.getElementById("stat").textContent, size: document.getElementById("video").videoWidth + "x" + document.getElementById("video").videoHeight,
      err: document.getElementById("video").error && document.getElementById("video").error.message,
      player: document.documentElement.dataset.player, canvas: document.getElementById("canvas").width, chips: window.__chips.join(" | "), dbg: (function(v){ var b=[]; for (var i=0;i<v.buffered.length;i++) b.push(v.buffered.start(i).toFixed(2)+"-"+v.buffered.end(i).toFixed(2));
        return "rs=" + v.readyState + " ns=" + v.networkState + " paused=" + v.paused + " rate=" + v.playbackRate + " buf=" + b.join(","); })(document.getElementById("video")) })`;
    let last = { t: 0, chip: "", stat: "", size: "", err: null as string | null, dbg: "", chips: "", player: "", canvas: 0 };
    let liveSince: number | null = null;
    const playing = (v: typeof last) => v.chip === "live" && /viewers? .*delay [\d.]+ m?s$/.test(v.stat) && (v.player === "mse" ? v.t > 1 : liveSince !== null && Date.now() - liveSince > 1500);
    const until = Date.now() + (o.timeoutMs ?? 45_000);
    while (Date.now() < until) {
      await sleep(300);
      const r = await cdp.send("Runtime.evaluate", { expression: probe });
      const value = r.result?.result?.value;
      if (typeof value === "string") last = JSON.parse(value);
      if (last.chip === "live" && last.player === "webcodecs" && last.canvas > 0) liveSince ??= Date.now();
      if (playing(last)) break;
    }
    const samples: SoakSample[] = [];
    if (o.soakS && playing(last)) {
      const t0 = Date.now();
      const soakProbe = `(function(){ var v=document.getElementById("video"), n=0; for (var i=0;i<v.buffered.length;i++) n+=v.buffered.end(i)-v.buffered.start(i);
        return JSON.stringify({ t: v.currentTime, b: n, r: v.buffered.length, chip: document.getElementById("chip").textContent }); })()`;
      while (Date.now() - t0 < o.soakS * 1000) {
        await sleep(10_000);
        await cdp.send("HeapProfiler.collectGarbage");
        const heap = await cdp.send("Runtime.getHeapUsage") as { result?: { usedSize?: number } };
        const dom = await cdp.send("Memory.getDOMCounters") as { result?: { nodes?: number; jsEventListeners?: number } };
        const v = JSON.parse(String((await cdp.send("Runtime.evaluate", { expression: soakProbe })).result?.result?.value ?? "{}"));
        samples.push({ s: Math.round((Date.now() - t0) / 1000), currentTime: +Number(v.t).toFixed(2), buffered: +Number(v.b).toFixed(2), ranges: v.r,
          heapMb: +((heap.result?.usedSize ?? 0) / 1e6).toFixed(2), listeners: dom.result?.jsEventListeners ?? -1, nodes: dom.result?.nodes ?? -1,
          chip: v.chip, drops: server.drops });
        console.error(JSON.stringify(samples[samples.length - 1]));
      }
    }
    for (const e of cdp.events) {
      if (e.method === "Runtime.exceptionThrown") log.push(`exception: ${JSON.stringify(e.params).slice(0, 300)}`);
      if (e.method === "Runtime.consoleAPICalled") log.push(`console: ${JSON.stringify(e.params).slice(0, 200)}`);
    }
    log.push(`state: ${last.dbg}`, `chips: ${last.chips}`);
    if (last.err) log.push(`video.error: ${last.err}`);
    if (o.shot) {
      const shot = await cdp.send("Page.captureScreenshot", { format: "png" });
      if (shot.result?.data) writeFileSync(o.shot, Buffer.from(shot.result.data, "base64"));
    }
    return { ok: playing(last), player: last.player, currentTime: last.t, chip: last.chip, stat: last.stat, videoSize: last.size, log, ms: Date.now() - started,
      ...(samples.length ? { samples } : {}) };
  } finally {
    cdp?.close();
    proc.kill("SIGTERM");
    await sleep(300);
    if (proc.exitCode === null) proc.kill("SIGKILL");
    await server.close();
    rmSync(profile, { recursive: true, force: true });
  }
}

if (process.argv[1] && import.meta.url.endsWith(process.argv[1].split("/").pop()!) && process.argv[2]) {
  const flag = (name: string) => Number(process.argv.find((a) => a.startsWith(`--${name}=`))?.split("=")[1]) || undefined;
  const [shot, path] = process.argv.slice(3).filter((a) => !a.startsWith("--"));
  const r = await runBrowser(process.argv[2], { shot, path, soakS: flag("soak"), dropAfter: flag("drop") });
  console.log(JSON.stringify(r));
  process.exit(r.ok ? 0 : 1);
}
