// The bridge's HTTP endpoints for the viewer's host tests, from a recorded (or synthetic) Annex B
// stream: no goggles, no bridge, no network beyond loopback. section 2 of the cast plan is the spec.
import { createServer, type IncomingMessage, type ServerResponse } from "node:http";
import { readFileSync } from "node:fs";
import { accessUnits } from "../web/replay.ts";
import { PIXFMT, VERSION } from "../web/wire.ts";

const START = [0, 0, 0, 1];

/** An Annex B stream with a key frame every `gop` access units, starting with SPS and PPS. */
export function syntheticUnits(n = 60, gop = 15): Uint8Array[] {
  const out: Uint8Array[] = [];
  const nal = (type: number, size: number, salt: number) => {
    const b = new Uint8Array(5 + size);
    b.set(START);
    b[4] = type;
    for (let i = 0; i < size; i++) b[5 + i] = (i * 7 + salt) & 0xff;
    return b;
  };
  for (let i = 0; i < n; i++) {
    const key = i % gop === 0;
    const parts = key ? [nal(0x67, 6, 1), nal(0x68, 3, 2), nal(0x65, 20, i)] : [nal(0x61, 12, i)];
    const size = parts.reduce((a, p) => a + p.length, 0);
    const au = new Uint8Array(size);
    let at = 0;
    for (const p of parts) { au.set(p, at); at += p.length; }
    out.push(au);
  }
  return out;
}

function record(tag: string, ...body: Uint8Array[]): Uint8Array {
  const n = body.reduce((a, b) => a + b.length, 0);
  const out = new Uint8Array(8 + n);
  new DataView(out.buffer).setUint32(0, 4 + n);
  for (let i = 0; i < 4; i++) out[4 + i] = tag.charCodeAt(i);
  let at = 8;
  for (const b of body) { out.set(b, at); at += b.length; }
  return out;
}

const u32 = (...v: number[]) => {
  const b = new Uint8Array(4 * v.length);
  v.forEach((x, i) => new DataView(b.buffer).setUint32(4 * i, x));
  return b;
};
const u64 = (v: number) => {
  const b = new Uint8Array(8);
  new DataView(b.buffer).setBigUint64(0, BigInt(Math.round(v)));
  return b;
};

/** The committed 640x360 clip as access units: real H.264 for a browser. */
export function fixtureUnits(): Uint8Array[] {
  return accessUnits(new Uint8Array(readFileSync(new URL("./fixtures/clip.h264", import.meta.url))));
}

export interface ViewerServerOptions {
  w?: number;
  h?: number;
  /** bind address; loopback by default */
  host?: string;
  /** the access units to play, looped; syntheticUnits() by default */
  units?: Uint8Array[];
  fps?: number;
  /** the page served at `/`; the committed viewer.html by default */
  html?: string;
  /** close `/cast/stream` after this many frames, as a bridge that died would */
  dropAfter?: number;
  /** answer refusals instead of the stream: INFO then DONE with this text */
  refuse?: string;
  port?: number;
  /** what GET /cast/audience answers (404 when absent), with /api/cast saying the analog picture is shown */
  audience?: unknown;
  /** one baseline JPEG, sent round and round as the analog picture (INFO says MJPEG) instead of the H.264 clip */
  jpeg?: Uint8Array;
}

export interface ViewerServer {
  url: string;
  port: number;
  /** what it answered, in order, for assertions */
  requests: string[];
  /** every stream that was cut short by dropAfter */
  drops: number;
  /** the POST /cast/audience/pick requests: target, and whether the control header came with it */
  picks: { target: string; control: string | undefined }[];
  /** the frames the last stream sent */
  sent: () => number;
  close: () => Promise<void>;
}

const MIME: Record<string, string> = { ".html": "text/html", ".js": "text/javascript", ".h264": "video/h264" };

/** The committed viewer page, or a placeholder before `tg dev viewer` made one. */
function committedHtml(): string {
  try { return readFileSync(new URL("../assets/viewer.html", import.meta.url), "utf8"); }
  catch { return "<!doctype html><title>Screen Cast</title><video muted playsinline autoplay></video>"; }
}

/** Starts the server; resolves with its loopback URL once it listens. */
export async function startViewerServer(o: ViewerServerOptions = {}): Promise<ViewerServer> {
  const units = o.units ?? syntheticUnits();
  const fps = o.fps ?? 30;
  const html = o.html ?? committedHtml();
  const requests: string[] = [];
  let drops = 0;
  let sent = 0;
  const picks: ViewerServer["picks"] = [];
  const timers = new Set<ReturnType<typeof setInterval>>();
  const server = createServer((req, res) => {
    requests.push(`${req.method} ${req.url}`);
    const url = new URL(req.url ?? "/", "http://localhost");
    if (req.method === "POST" && url.pathname === "/cast/audience/pick" && o.audience !== undefined) {
      picks.push({ target: req.url ?? "", control: req.headers["x-tinkerglass-control"] as string | undefined });
      res.writeHead(204, { "Cache-Control": "no-store" }).end();
      return;
    }
    if (req.method !== "GET") { res.writeHead(405).end(); return; }
    if (url.pathname === "/cast/audience") {
      if (o.audience === undefined) res.writeHead(404, { "Cache-Control": "no-store" }).end("no audience\n");
      else res.writeHead(200, { "Content-Type": "application/json", "Cache-Control": "no-store" }).end(JSON.stringify(o.audience));
      return;
    }
    if (url.pathname === "/") { res.writeHead(200, { "Content-Type": MIME[".html"], "Cache-Control": "no-store" }).end(html); return; }
    if (url.pathname === "/api/cast") {
      res.writeHead(200, { "Content-Type": "application/json", "Cache-Control": "no-store" })
        .end(JSON.stringify({
          app: "screencast", version: "0.5.0", wire: VERSION, state: "live", source: o.jpeg ? "mjpeg" : "h264", ...(o.audience !== undefined ? { picture: "analog" } : {}),
          w: o.w ?? 1920, h: o.h ?? 1080, fps, viewers: 1, viewers_max: 4, usb: false,
          stream: "/cast/stream", raw: "/cast/live.h264",
        }));
      return;
    }
    if (url.pathname === "/api/ping") {
      const t = Number(url.searchParams.get("t") ?? 0);
      res.writeHead(200, { "Content-Type": "application/json", "Cache-Control": "no-store" })
        .end(JSON.stringify({ t, device_us: Math.round(performance.now() * 1000) }));
      return;
    }
    if (url.pathname === "/cast/stream") { stream(req, res, url); return; }
    if (url.pathname === "/cast/live.h264") { raw(res); return; }
    res.writeHead(404, { "Cache-Control": "no-store" }).end();
  });

  function stream(req: IncomingMessage, res: ServerResponse, url: URL) {
    const nonce = Number(url.searchParams.get("nonce") ?? 0) >>> 0;
    res.writeHead(200, { "Content-Type": "application/octet-stream", "Cache-Control": "no-store",
      "X-Content-Type-Options": "nosniff", Connection: "close" });
    const write = (b: Uint8Array) => { if (!res.destroyed) res.write(b); };
    write(record("INFO", u32(VERSION, nonce, o.w ?? 1920, o.h ?? 1080, fps, o.jpeg ? PIXFMT.MJPEG : PIXFMT.H264)));
    if (o.refuse) { write(record("DONE", new TextEncoder().encode(o.refuse))); res.end(); return; }
    let at = 0, seq = 0, bytes = 0, min = Infinity, max = 0, keys = 0, since = 0, closed = false;
    sent = 0;
    const timer = setInterval(() => {
      if (closed) return;
      const au = o.jpeg ?? units[at++ % units.length];
      write(record("FRAM", u64(performance.now() * 1000), u32(seq), au));
      seq++; sent++; bytes += au.length; min = Math.min(min, au.length); max = Math.max(max, au.length);
      if (o.jpeg || au[4] === 0x67) keys++;
      if (++since >= fps) {
        write(record("STAT", u64(performance.now() * 1000), u32(1000, fps, since, 0, 0, bytes, min, max, keys, 400, 800)));
        since = 0; bytes = 0; max = 0; keys = 0; min = Infinity;
      }
      if (o.dropAfter !== undefined && sent >= o.dropAfter) {
        drops++;
        closed = true;
        clearInterval(timer);
        timers.delete(timer);
        res.destroy();
      }
    }, 1000 / fps);
    timers.add(timer);
    const end = () => { closed = true; clearInterval(timer); timers.delete(timer); };
    req.on("close", end);
    res.on("close", end);
  }

  function raw(res: ServerResponse) {
    res.writeHead(200, { "Content-Type": MIME[".h264"], "Cache-Control": "no-store" });
    for (const au of units) if (!res.destroyed) res.write(au);
    res.end();
  }

  await new Promise<void>((ok) => server.listen(o.port ?? 0, o.host ?? "127.0.0.1", ok));
  const address = server.address();
  const port = typeof address === "object" && address ? address.port : 0;
  return {
    url: `http://127.0.0.1:${port}`,
    port,
    requests,
    get drops() { return drops; },
    picks,
    sent: () => sent,
    close: async () => {
      for (const t of timers) clearInterval(t);
      timers.clear();
      const closed = new Promise<void>((ok) => server.close(() => ok()));
      server.closeAllConnections();
      await closed;
    },
  };
}
