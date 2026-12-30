// Playing the remuxed fragments: MediaSource (or ManagedMediaSource on iPhone) with the live edge
// held, and the level patch when a browser refuses the stream's level. The controller is testable
// with a fake clock; only MsePlayer touches the DOM.

/** Ahead of the live edge by more than this: play faster. */
export const SPEED_AHEAD_S = 0.35;
/** Ahead by more than this: jump to the edge instead. */
export const SEEK_AHEAD_S = 1;
export const LIVE_SPEED = 1.1;
/** Buffer older than this behind the playhead is removed... */
export const KEEP_BEHIND_S = 5;
/** ...down to this much. A removal also takes every frame up to the next key frame after its end
 *  (MSE's coded frame removal), and the goggles send one at least every second (README), so the
 *  removal must end more than a GOP behind the playhead or it takes the frame being shown. */
export const TRIM_TO_S = 3;
/** Where a seek lands relative to the newest buffered byte. */
export const TARGET_BEHIND_S = 0.15;
/** Two seeks closer together than this are one; the buffer fills in between. */
const SEEK_EVERY_MS = 500;

/** Playback starts, and resumes after a stall, only with this much buffered ahead. */
export const CUSHION_S = 0.15;
/** Less than this ahead means the playhead has caught up with the data. */
export const STALL_S = 0.01;

/** A short cushion keeps the picture moving instead of waiting for every fragment; null leaves the video alone. */
export function cushionAction(ahead: number, held: boolean): "pause" | "play" | null {
  if (!held && ahead < STALL_S) return "pause";
  if (held && ahead >= CUSHION_S) return "play";
  return null;
}

export interface EdgeState { currentTime: number; bufferedStart: number; bufferedEnd: number }
export interface EdgeTrim { from: number; to: number }
export interface EdgeAction { rate: number; seekTo: number | null; trim: EdgeTrim | null }

/** What to do with the playhead, given where it is and what is buffered. Never seeks backwards. */
export function edgeAction(s: EdgeState): EdgeAction {
  const ahead = s.bufferedEnd - s.currentTime;
  const behind = s.currentTime - s.bufferedStart;
  let rate = 1;
  let seekTo: number | null = null;
  if (ahead > SEEK_AHEAD_S) {
    const target = s.bufferedEnd - TARGET_BEHIND_S;
    if (target > s.currentTime + 0.05) seekTo = target;
  } else if (ahead > SPEED_AHEAD_S) rate = LIVE_SPEED;
  const trim = behind > KEEP_BEHIND_S ? { from: s.bufferedStart, to: s.currentTime - TRIM_TO_S } : null;
  return { rate, seekTo, trim };
}

export interface EdgeHooks {
  currentTime: () => number;
  buffered: () => { start: number; end: number }[];
  setRate: (rate: number) => void;
  seek: (t: number) => void;
  trim: (from: number, to: number) => void;
}

/** Applies edgeAction to a player; one seek per SEEK_EVERY_MS. */
export class LiveEdge {
  private lastSeek = -Infinity;
  private readonly now: () => number;
  private readonly hooks: EdgeHooks;

  constructor(hooks: EdgeHooks, now: () => number = () => performance.now()) {
    this.hooks = hooks;
    this.now = now;
  }

  tick(): EdgeAction {
    const ranges = this.hooks.buffered();
    const last = ranges[ranges.length - 1];
    if (!last) return { rate: 1, seekTo: null, trim: null };
    const action = edgeAction({ currentTime: this.hooks.currentTime(), bufferedStart: ranges[0].start, bufferedEnd: last.end });
    this.hooks.setRate(action.rate);
    if (action.seekTo !== null && this.now() - this.lastSeek >= SEEK_EVERY_MS) {
      this.hooks.seek(action.seekTo);
      this.lastSeek = this.now();
    }
    if (action.trim) this.hooks.trim(action.trim.from, action.trim.to);
    return action;
  }
}

type SourceGlobals = { ManagedMediaSource?: typeof MediaSource; MediaSource?: typeof MediaSource };

/** How this browser can play: ManagedMediaSource (iPhone), MediaSource, or nothing. */
export function sourceKind(g: SourceGlobals = globalThis as SourceGlobals): "managed" | "media" | null {
  if (g.ManagedMediaSource) return "managed";
  return g.MediaSource ? "media" : null;
}

/** The class to construct; an iPhone has only ManagedMediaSource, no MediaSource at all. */
export function sourceClass(g: SourceGlobals = globalThis as SourceGlobals): typeof MediaSource | null {
  return g.ManagedMediaSource ?? g.MediaSource ?? null;
}

/** Whether this browser takes the codec, asked of the class that will play it. */
export function canPlay(codec: string, g: SourceGlobals = globalThis as SourceGlobals): boolean {
  return sourceClass(g)?.isTypeSupported(`video/mp4; codecs="${codec}"`) ?? false;
}

/** Fragments queued while the SourceBuffer is busy: past this the browser is not keeping up. */
export const QUEUE_MAX_BYTES = 8 << 20;

/** Everything queued as one append: a slow browser gets fewer, larger appends. */
export function takeQueued(queue: Uint8Array<ArrayBuffer>[]): Uint8Array<ArrayBuffer> | null {
  if (!queue.length) return null;
  if (queue.length === 1) return queue.shift()!;
  const out = new Uint8Array(queue.reduce((n, q) => n + q.length, 0));
  let at = 0;
  for (const q of queue) { out.set(q, at); at += q.length; }
  queue.length = 0;
  return out;
}

export const NO_MEDIA_SOURCE = "This browser cannot play the stream here.";

/** What to do about it on this system, for the card under NO_MEDIA_SOURCE. */
export function cardAdvice(userAgent: string, secure: boolean): string {
  if (/iPhone|iPad|iPod/.test(userAgent)) return "On iPhone: update to iOS 17.1 or newer, then open this address in Safari.";
  if (/Android/.test(userAgent)) return "On Android: open this address in Chrome.";
  return secure ? "Open this address in Chrome, Edge, Firefox or Safari." : "Open this address in a current Chrome, Edge, Firefox or Safari.";
}

export interface PlayerEvents {
  /** the first fragment was appended and the picture is there */
  playing?: () => void;
  /** the SourceBuffer refused a segment or the MediaSource ended */
  failed?: (why: string) => void;
}

const EDGE_TICK_MS = 50;

/** A SourceBuffer fed by whole fragments; appends one at a time, so a slow browser batches. */
export class MsePlayer {
  private readonly video: HTMLVideoElement;
  private readonly events: PlayerEvents;
  private source: MediaSource | null = null;
  private buffer: SourceBuffer | null = null;
  private queue: Uint8Array<ArrayBuffer>[] = [];
  private url: string | null = null;
  private codec = "";
  private edge: LiveEdge | null = null;
  private tick: ReturnType<typeof setInterval> | null = null;
  private held = false;
  private started = false;
  private queued = 0;
  /** ManagedMediaSource's hint; a live stream cannot wait, so it is only kept for the state */
  streaming = true;

  constructor(video: HTMLVideoElement, events: PlayerEvents = {}) {
    this.video = video;
    this.events = events;
  }

  /** Where the playhead is, in seconds of the remuxed timeline. */
  get currentTime(): number { return this.video.currentTime; }

  get buffered(): { start: number; end: number }[] {
    const b = this.video.buffered;
    const out: { start: number; end: number }[] = [];
    for (let i = 0; i < b.length; i++) out.push({ start: b.start(i), end: b.end(i) });
    return out;
  }

  /** The codec string of the avcC, so the SourceBuffer accepts the init segment. */
  get type(): string { return `video/mp4; codecs="${this.codec}"`; }

  async open(codec: string): Promise<void> {
    const Source = sourceClass();
    if (Source === null) throw new Error(NO_MEDIA_SOURCE);
    if (!canPlay(codec)) throw new Error(`this browser cannot play ${codec}`);
    this.codec = codec;
    // ManagedMediaSource does not open on a video that may go to AirPlay
    this.video.disableRemotePlayback = true;
    const source = new Source();
    this.source = source;
    source.addEventListener("startstreaming", () => { this.streaming = true; });
    source.addEventListener("endstreaming", () => { this.streaming = false; });
    this.url = URL.createObjectURL(source);
    this.video.src = this.url;
    try {
      await new Promise<void>((ok, fail) => {
        const t = setTimeout(() => fail(new Error("the MediaSource did not open")), 4000);
        source.addEventListener("sourceopen", () => { clearTimeout(t); ok(); }, { once: true });
      });
      this.buffer = source.addSourceBuffer(this.type);
    } catch (e) {
      this.close();
      throw e;
    }
    this.buffer.addEventListener("updateend", () => this.pump());
    this.buffer.addEventListener("error", () => this.events.failed?.("the browser refused the video"));
    this.video.addEventListener("playing", this.onPlaying);
    this.video.addEventListener("error", this.onError);
    this.edge = new LiveEdge({
      currentTime: () => this.video.currentTime,
      buffered: () => this.buffered,
      setRate: (r) => { if (this.video.playbackRate !== r) this.video.playbackRate = r; },
      seek: (t) => { this.video.currentTime = t; },
      trim: (from, to) => this.trim(from, to),
    });
    this.tick = setInterval(() => this.hold(), EDGE_TICK_MS);
    void this.video.play().catch(() => {});
  }

  private readonly onError = () => {
    this.events.failed?.(this.video.error?.message || `video error ${this.video.error?.code ?? ""}`.trim());
  };

  private readonly onPlaying = () => {
    if (this.started) return;
    this.started = true;
    this.events.playing?.();
  };

  /** One live-edge step; a browser that paused the video (a managed source, a hidden tab) is told to go on. */
  hold(): void {
    this.edge?.tick();
    const last = this.buffered[this.buffered.length - 1];
    if (!last) return;
    const act = cushionAction(last.end - this.video.currentTime, this.held);
    if (act === "pause") { this.held = true; this.video.pause(); }
    else if (act === "play") { this.held = false; void this.video.play().catch(() => {}); }
    else if (!this.held && this.video.paused) void this.video.play().catch(() => {});
  }

  /** The init segment first; then fragments in order. */
  push(segment: Uint8Array<ArrayBuffer>): void {
    if (!this.buffer) return;
    this.queue.push(segment);
    this.queued += segment.length;
    if (this.queued > QUEUE_MAX_BYTES) {
      this.queue = [];
      this.queued = 0;
      this.events.failed?.("the browser is not keeping up");
      return;
    }
    this.pump();
  }

  private pump(): void {
    const b = this.buffer;
    if (!b || b.updating) return;
    const next = takeQueued(this.queue);
    if (!next) return;
    this.queued = 0;
    try {
      b.appendBuffer(next);
    } catch (e) {
      this.events.failed?.((e as Error).message);
    }
  }

  trim(from: number, to: number): void {
    const b = this.buffer;
    if (!b || b.updating || to <= from) return;
    try { b.remove(from, to); } catch { /* the range went away between the read and the call */ }
  }

  close(): void {
    if (this.tick) clearInterval(this.tick);
    this.tick = null;
    this.edge = null;
    this.video.removeEventListener("playing", this.onPlaying);
    this.video.removeEventListener("error", this.onError);
    this.queue = [];
    this.queued = 0;
    if (this.url) URL.revokeObjectURL(this.url);
    this.url = null;
    if (this.buffer && this.buffer.updating) this.buffer.abort();
    this.buffer = null;
    if (this.source && this.source.readyState === "open") {
      try { this.source.endOfStream(); } catch { /* already ended */ }
    }
    this.source = null;
    this.video.removeAttribute("src");
    this.video.load();
  }
}
