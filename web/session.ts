// One H.264 screen session shared by CastView (the Screen Cast panel) and ScreenView (the web
// app's /screen page): owns the player, the USB or HTTP stream, health and the start/stop/dispose
// lifecycle, so both views keep the same teardown guarantees.
import type { PanelClient } from "#tg/panel";
import { Health, type Snapshot } from "./health.ts";
import { accessUnit, type AccessUnit } from "./h264.ts";
import { openHttpCast } from "./httpcast.ts";
import { startPanelCast } from "./panel-cast.ts";
import { canDecodeH264, H264_UNSUPPORTED, CastPlayer, type PlayerEvents } from "./player.ts";
import { PIXFMT, type Info } from "./wire.ts";

export type SessionTransport = { kind: "usb"; client: PanelClient } | { kind: "lan"; base: string };

export interface SessionPlayer {
  readonly queue: number;
  push(data: Uint8Array, ptsUs: number, au: AccessUnit | null): void | Promise<void>;
  close(): void;
}

export interface SessionStream {
  info: Info;
  ended: Promise<string>;
  stop(why?: string): Promise<void>;
}

export interface SessionOpenOptions {
  signal: AbortSignal;
  health: Health;
  onFrame: (data: Uint8Array, ptsUs: number, au: AccessUnit | null) => void;
  onLog?: (line: string) => void;
  /** the analog picture over HTTP: as SessionOptions */
  codec?: "jpeg" | "h264";
  pick?: boolean;
  fps?: 30 | 60;
}

export type SessionOpen = (transport: SessionTransport, options: SessionOpenOptions) => Promise<SessionStream>;

export interface SessionState {
  ok: boolean;
  starting: boolean;
  running: boolean;
  info: Info | null;
  note: string;
  snap: Snapshot | null;
}

export interface SessionOptions {
  /** H.264 decode support; normally canDecodeH264() */
  canDecode?: boolean;
  /** canvas for the default H264Player (when no player factory is given) */
  getCanvas?: () => HTMLCanvasElement | undefined;
  /** custom player (tests); default draws with WebCodecs on the canvas */
  createPlayer?: (fail: (why: string) => void, events: PlayerEvents) => SessionPlayer;
  /** custom stream opener (tests); default starts the panel bridge or opens the HTTP cast */
  open?: SessionOpen;
  /** refresh interval in ms; null leaves polling to refresh() (tests) */
  pollMs?: number | null;
  onChange?: (state: SessionState) => void;
  log?: (line: string) => void;
  /** the analog picture's codec over HTTP (default H.264 where WebCodecs decodes it, else JPEG); pick: picked
   * by hand, so the bridge moves the source to it (contract h264); fps: 30 or 60 (the default) */
  codec?: "jpeg" | "h264";
  pick?: boolean;
  fps?: 30 | 60;
}

async function defaultOpen(transport: SessionTransport, o: SessionOpenOptions): Promise<SessionStream> {
  if (transport.kind === "usb") {
    return startPanelCast({
      client: transport.client, health: o.health, want: { format: "h264" },
      onFrame: (data, _info, ptsUs, au) => o.onFrame(data, ptsUs, au),
      onLog: o.onLog,
      signal: o.signal,
    });
  }
  let pixfmt = 0;
  return openHttpCast({
    base: transport.base,
    source: "auto",
    // the app decodes H.264 with WebCodecs (a secure context): the analog picture at full size
    codec: o.codec ?? (canDecodeH264() ? "h264" : "jpeg"),
    pick: o.pick,
    fps: o.fps ?? 60,
    init: { targetAddressSpace: "local" },
    signal: o.signal,
    onLog: o.onLog,
    onInfo: (info) => { pixfmt = info.pixfmt; },
    onFrame: (data, ptsUs) => {
      o.health.rx(data.length);
      if (pixfmt === PIXFMT.MJPEG) {
        o.health.frame(data.length, true, ptsUs);
        o.onFrame(data, ptsUs, null);
        return;
      }
      const au = accessUnit(data);
      o.health.frame(data.length, au.key, ptsUs);
      o.onFrame(data, ptsUs, au);
    },
    onStat: (stat) => o.health.stat(stat),
  });
}

export class CastSession {
  readonly health = new Health(true);

  private readonly transport: SessionTransport;
  private readonly open: SessionOpen;
  private readonly ok: boolean;
  private readonly pollMs: number | null;
  private player: SessionPlayer | null = null;
  private stream: SessionStream | null = null;
  private pending: AbortController | null = null;
  private attempt = 0;
  private disposed = false;
  private disposing: Promise<void> | null = null;
  private ticker: ReturnType<typeof setInterval> | undefined;
  private starting = false;
  private running = false;
  private info: Info | null = null;
  private note: string;
  private snap: Snapshot | null = null;

  constructor(transport: SessionTransport, private readonly options: SessionOptions = {}) {
    this.transport = transport;
    this.open = options.open ?? defaultOpen;
    this.ok = options.canDecode ?? canDecodeH264();
    this.pollMs = options.pollMs === undefined ? 250 : options.pollMs;
    this.note = this.ok ? "" : H264_UNSUPPORTED;
    if (this.pollMs !== null && this.pollMs > 0)
      this.ticker = setInterval(() => this.refresh(), this.pollMs);
  }

  get state(): SessionState {
    return { ok: this.ok, starting: this.starting, running: this.running, info: this.info, note: this.note, snap: this.snap };
  }

  private emit() {
    if (!this.disposed) this.options.onChange?.(this.state);
  }

  /** Update the health snapshot and tell the view. */
  refresh() {
    if (this.disposed) return;
    if (this.player) this.health.decodeQueue(this.player.queue);
    this.snap = this.health.snapshot();
    this.emit();
  }

  private live(my: number) {
    return !this.disposed && my === this.attempt;
  }

  private closePlayer(player: SessionPlayer | null) {
    player?.close();
    if (this.player === player) this.player = null;
  }

  private makePlayer(my: number): SessionPlayer | null {
    const fail = (why: string) => {
      if (!this.live(my)) return;
      void this.stop(why, why);
    };
    const events: PlayerEvents = {
      shown: (ptsUs) => { if (this.live(my)) this.health.shown(ptsUs); },
      skipped: () => { if (this.live(my)) this.health.skipped(); },
    };
    if (this.options.createPlayer) return this.options.createPlayer(fail, events);
    const canvas = this.options.getCanvas?.();
    if (!canvas) return null;
    return new CastPlayer(canvas, fail, events);
  }

  async start(): Promise<void> {
    if (this.disposed || this.starting || this.running) return;
    this.note = "";
    if (!this.ok) { this.note = H264_UNSUPPORTED; this.emit(); return; }
    const my = ++this.attempt;
    this.starting = true;
    this.health.reset();
    this.refresh();
    const ac = new AbortController();
    this.pending = ac;
    const player = this.makePlayer(my);
    this.player = player;
    this.emit();
    try {
      const started = await this.open(this.transport, {
        signal: ac.signal,
        health: this.health,
        onFrame: (data, ptsUs, au) => {
          if (!this.live(my)) return;
          void player?.push(data, ptsUs, au);
        },
        onLog: this.options.log,
        codec: this.options.codec,
        pick: this.options.pick,
        fps: this.options.fps,
      });
      if (!this.live(my)) { await started.stop("page left").catch(() => {}); return; }
      this.pending = null;
      this.starting = false;
      this.stream = started;
      this.health.start(started.info);
      this.info = started.info;
      this.running = true;
      void started.ended.then((why) => {
        if (!this.live(my)) return;
        this.note = why;
        this.health.end(why);
        this.stream = null;
        this.running = false;
        this.info = null;
        this.closePlayer(player);
        this.refresh();
      });
      this.refresh();
    } catch (e) {
      if (this.live(my)) {
        this.note = e instanceof Error ? e.message : String(e);
        this.stream = null;
        this.starting = false;
        this.running = false;
        this.info = null;
        this.closePlayer(player);
        this.refresh();
      }
    } finally {
      if (my === this.attempt && !this.disposed) {
        this.starting = false;
        if (this.pending === ac) this.pending = null;
        this.emit();
      }
    }
  }

  /** Cancel now. A pending opener stops its late stream when start() settles,
   * not necessarily before this promise resolves. */
  async stop(why = "stopped", message = ""): Promise<void> {
    if (this.disposed) return;
    const my = ++this.attempt;
    this.pending?.abort();
    this.pending = null;
    const stream = this.stream;
    const player = this.player;
    this.stream = null;
    this.starting = false;
    this.running = false;
    this.info = null;
    this.note = message;
    this.closePlayer(player);
    this.refresh();
    try {
      await stream?.stop(why);
      if (stream) this.health.end(why);
    } catch (e) {
      if (this.live(my)) {
        this.note = e instanceof Error ? e.message : String(e);
        this.refresh();
      }
    }
    this.refresh();
  }

  /** Release the current stream now. A pending start() releases its late stream
   * before that start settles. */
  dispose(): Promise<void> {
    if (this.disposing) return this.disposing;
    this.disposed = true;
    this.attempt++;
    if (this.ticker !== undefined) { clearInterval(this.ticker); this.ticker = undefined; }
    this.pending?.abort();
    this.pending = null;
    const stream = this.stream;
    const player = this.player;
    this.stream = null;
    this.player = null;
    this.starting = false;
    this.running = false;
    this.info = null;
    player?.close();
    this.disposing = (async () => {
      if (stream) await stream.stop("page left").catch(() => {});
    })();
    return this.disposing;
  }
}
