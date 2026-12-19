// The bridge's HTTP stream (GET /cast/stream) as a one-way session: the same records as USB and
// TCP, read from a fetch() body with wire.ts's Reader. PING becomes GET /api/ping; closing the
// response is the QUIT. For the phone page and the https app's player.
import { newNonce, Reader, type Info, type Stat, VERSION } from "./wire.ts";

/** `GET /api/cast`: who watches, what runs and where the streams are. */
export interface CastInfo {
  app: string;
  version: string;
  wire: number;
  state: "idle" | "live";
  source: "h264" | "nv12" | "mjpeg" | null;
  /** the codec viewers get now */
  codec?: "h264" | "jpeg" | "nv12" | null;
  /** what is cast: the goggles' screen (liveview), the drone's camera, or the Analog mod's picture */
  picture?: "liveview" | "drone" | "analog" | null;
  w: number;
  h: number;
  fps: number;
  viewers: number;
  viewers_max: number;
  usb: boolean;
  stream: string;
  raw: string;
}

export interface Ping { t: number; deviceUs: number; rttMs: number }

/** What fetch() takes, plus Local Network Access's address space (not in TypeScript's lib yet). */
export type CastRequestInit = RequestInit & { targetAddressSpace?: "local" | "private" | "loopback" };

/** The `fetch` to use and the options every request carries (the https app passes `targetAddressSpace: "local"`). */
export interface FetchOptions {
  fetch?: typeof fetch;
  init?: CastRequestInit;
}

const fetchOptions = (o: FetchOptions | typeof fetch): FetchOptions => (typeof o === "function" ? { fetch: o } : o);

export interface HttpCastOptions {
  /** "http://192.168.4.1:47802", or "" for the page's own origin */
  base?: string;
  fetch?: typeof fetch;
  /** carried to the stream request; use the same object for castState and pingDevice */
  init?: CastRequestInit;
  nonce?: number;
  /** /cast/stream's src: "auto" picks the clean analog picture (MJPEG) when there is one, else H264 */
  source?: "auto" | "analog" | "h264";
  /** the analog picture's codec: JPEG (the default) or H.264, which needs a decoder for it */
  codec?: "jpeg" | "h264";
  /** the codec was picked by hand: the bridge moves the source to it (unless another viewer picked first) */
  pick?: boolean;
  /** the analog picture's frame rate: 30 (the default) or 60 */
  fps?: 30 | 60;
  signal?: AbortSignal;
  onInfo?: (info: Info) => void;
  onFrame?: (data: Uint8Array, ptsUs: number, seq: number) => void;
  onStat?: (stat: Stat) => void;
  onLog?: (line: string) => void;
}

export interface HttpCast {
  info: Info;
  ended: Promise<string>;
  failed: () => boolean;
  stop: (why?: string) => Promise<void>;
  bytes: () => number;
  /** frames and counters from here on; a reconnecting page keeps the handlers across sessions */
  onFrame?: (data: Uint8Array, ptsUs: number, seq: number) => void;
  onStat?: (stat: Stat) => void;
}

/** The bridge answers INFO within this long, or the stream is not there. */
const INFO_MS = 5000;

export async function castState(base = "", o: FetchOptions | typeof fetch = {}): Promise<CastInfo> {
  const { fetch: f = fetch, init } = fetchOptions(o);
  const r = await f(`${base}/api/cast`, { ...init, cache: "no-store" });
  if (!r.ok) throw new Error(`/api/cast answered ${r.status}`);
  return await r.json() as CastInfo;
}

/** One round trip of `/api/ping`; `t` is the page's clock in µs, which the bridge echoes. */
export async function pingDevice(base = "", o: FetchOptions | typeof fetch = {}, now = () => performance.now()): Promise<Ping> {
  const { fetch: f = fetch, init } = fetchOptions(o);
  const t = Math.round(now() * 1000);
  const sent = now();
  // no request headers of its own: from the https app any header outside the CORS safelist means an
  // OPTIONS preflight, which the bridge answers 405
  const r = await f(`${base}/api/ping?t=${t}`, { ...init, cache: "no-store" });
  if (!r.ok) throw new Error(`/api/ping answered ${r.status}`);
  const body = await r.json() as { t: number; device_us: number };
  return { t: body.t, deviceUs: body.device_us, rttMs: now() - sent };
}

/** Reconnect delays in ms: 1 s, then doubling to 5 s. */
export function retrySchedule(attempt: number): number {
  return Math.min(1000 * 2 ** attempt, 5000);
}

/** Opens the stream and resolves once the bridge's INFO answers this nonce. */
export async function openHttpCast(o: HttpCastOptions = {}): Promise<HttpCast> {
  const base = o.base ?? "";
  const f = o.fetch ?? fetch;
  const nonce = o.nonce ?? newNonce();
  const reader = new Reader(nonce);
  const abort = new AbortController();
  const outer = [o.signal, o.init?.signal].filter((x): x is AbortSignal => !!x);
  const signal = outer.length ? AbortSignal.any([...outer, abort.signal]) : abort.signal;
  let bytes = 0;
  let running = true;
  let failed = false;
  let end!: (why: string) => void;
  const ended = new Promise<string>((ok) => { end = ok; });
  let gotInfo!: (info: Info) => void;
  const firstInfo = new Promise<Info>((ok) => { gotInfo = ok; });
  let info: Info | null = null;
  let whyFailed = "";

  const self: HttpCast = {
    info: null as unknown as Info, ended, failed: () => failed,
    stop: (why?: string) => stop(why), bytes: () => bytes, onFrame: o.onFrame, onStat: o.onStat,
  };

  const stop = async (why = "stopped") => {
    if (!running) return;
    running = false;
    abort.abort();
    end(why);
  };

  const drain = async () => {
    let response: Response;
    try {
      const q = new URLSearchParams();
      if (o.source) q.set("src", o.source);
      if (o.codec) q.set("codec", o.codec);
      if (o.codec && o.pick) q.set("pick", "1");
      if (o.fps) q.set("fps", String(o.fps));
      const src = q.size ? `&${q}` : "";
      response = await f(`${base}/cast/stream?nonce=${nonce}${src}`, { ...o.init, signal, cache: "no-store" });
    } catch (e) {
      return fail(`the stream did not open: ${(e as Error).message}`);
    }
    if (!response.ok || !response.body) return fail(`the stream answered ${response.status}`);
    const body = response.body.getReader();
    try {
      for (;;) {
        const { value, done } = await body.read();
        if (done) break;
        if (!running) break;
        bytes += value.length;
        for (const m of reader.push(value)) {
          if (m.type === "info") { if (!info) { info = m.info; self.info = info; o.onInfo?.(info); } gotInfo(m.info); }
          else if (m.type === "frame" && info) self.onFrame?.(m.data, m.ptsUs, m.seq);
          else if (m.type === "stat") self.onStat?.(m.stat);
          else if (m.type === "done") { if (info) return void stop(`the goggles ended the cast: ${m.reason}`);
            return fail(m.reason || "the goggles refused the stream"); }
        }
      }
      if (!info) fail("the stream ended before its INFO");
      else if (running) void stop("the stream ended");
    } catch (e) {
      if (running) fail((e as Error).message);
    }
  };

  function fail(why: string) {
    failed = true;
    whyFailed ||= why;
    void stop(why);
    if (!info) gotInfo({ version: VERSION, w: 0, h: 0, fps: 0, pixfmt: 0 });
  }

  void drain();
  let timer: ReturnType<typeof setTimeout> | undefined;
  const which = await Promise.race([
    firstInfo,
    new Promise<"timeout">((ok) => { timer = setTimeout(() => ok("timeout"), INFO_MS); }),
  ]);
  clearTimeout(timer);
  if (which === "timeout" || !info) {
    await stop("no answer from the bridge");
    throw new Error(whyFailed || "the Screen Cast bridge did not answer on /cast/stream");
  }
  if (reader.skipped) o.onLog?.(`skipped ${reader.skipped} bytes before the INFO`);
  self.info = info;
  return self;
}
