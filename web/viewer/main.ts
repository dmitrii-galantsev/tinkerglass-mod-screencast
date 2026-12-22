// The phone page: fetch the bridge's HTTP stream and play it. A secure context with WebCodecs
// (the https app) decodes into a canvas; everywhere else the Annex B access units are remuxed to
// fMP4 and played with MediaSource (ManagedMediaSource on iPhone). It holds the live edge and
// reconnects by itself.
import { castState, openHttpCast, pingDevice, type CastInfo, type HttpCast } from "../httpcast.ts";
import { accessUnit } from "../h264.ts";
import { canDecodeH264, H264Player } from "../player.ts";
import { JpegPlayer } from "../jpeg.ts";
import { PIXFMT, type Stat } from "../wire.ts";
import { BATCH_FRAMES, Fragments } from "./fragments.ts";
import { avcC, codecOfAvcC, LEVEL_1080P, patchAvcCLevel, patchInitLevel } from "./fmp4.ts";
import { ClockSync, latencyMs } from "./latency.ts";
import { CodecSwitch, endedForSwitch, FpsFallback, observeAutomatic, SWITCH_WHY } from "./codecswitch.ts";
import { addControls } from "./controls.ts";
import { loadPrefs, pageStore, savePrefs, streamRequest } from "./prefs.ts";
import { AudienceView, pollAudience } from "./audience.ts";
import { MsePlayer, NO_MEDIA_SOURCE, sourceKind } from "./mse.ts";
import { keepPlaying, Watchdog, type ChipState } from "./session.ts";

const FLUSH_MS = 100;
/** up to this many pixels a picture is sent one frame per MP4 fragment */
const SMALL_PICTURE = 1280 * 720;
const INFO_EVERY_MS = 2000;

const byId = <T extends HTMLElement>(id: string) => document.getElementById(id) as T;

function text(el: HTMLElement, s: string) {
  if (el.textContent !== s) el.textContent = s;
}

/** Appends fragments in order once the MediaSource is open; opens at the first init segment. */
class Sink {
  private player: MsePlayer | null = null;
  private pending: Uint8Array<ArrayBuffer>[] = [];
  private opening = false;
  private closed = false;
  private readonly video: HTMLVideoElement;
  private readonly onPlaying: () => void;
  private readonly onFail: (why: string) => void;
  private readonly onError: (why: string) => void;
  private readonly lower: boolean;

  /** `lower` starts at level 4.2 at once: this browser took 5.2 as a type and then failed on it. */
  constructor(video: HTMLVideoElement, onPlaying: () => void, onFail: (why: string) => void, onError: (why: string) => void, lower = false) {
    this.onError = onError;
    this.lower = lower;
    this.video = video;
    this.onPlaying = onPlaying;
    this.onFail = onFail;
  }

  get currentTime(): number { return this.player?.currentTime ?? 0; }

  push(segment: Uint8Array<ArrayBuffer>): void {
    if (this.closed) return;
    this.pending.push(segment);
    void this.pump();
  }

  private async pump(): Promise<void> {
    if (this.closed || this.opening) return;
    if (!this.player) {
      const head = this.pending[0];
      const c = head && avcC(head);
      if (!head || !c) return;
      this.opening = true;
      const player = new MsePlayer(this.video, { playing: this.onPlaying, failed: (why) => this.onError(why) });
      try {
        if (this.lower) throw new Error("lowered");
        await player.open(codecOfAvcC(c));
      } catch {
        try {
          await player.open(codecOfAvcC(patchAvcCLevel(c, LEVEL_1080P)));
          this.pending[0] = patchInitLevel(head, LEVEL_1080P);
        } catch (e) {
          this.opening = false;
          this.closed = true;
          player.close();
          this.onFail((e as Error).message);
          return;
        }
      }
      this.opening = false;
      if (this.closed) { player.close(); return; }
      this.player = player;
    }
    while (this.pending.length && this.player) this.player.push(this.pending.shift()!);
  }

  close(): void {
    this.closed = true;
    this.pending = [];
    this.player?.close();
    this.player = null;
  }
}

export function main(): void {
  const video = byId<HTMLVideoElement>("video");
  const canvas = byId<HTMLCanvasElement>("canvas");
  const chip = byId("chip");
  const statLine = byId("stat");
  const card = byId("card");
  const setChip = (state: ChipState, words: string) => { chip.dataset.state = state; text(chip, words); };

  // #mse forces the MediaSource path where WebCodecs would be chosen (a browser check on localhost).
  // The analog source's JPEG frames need neither: they are drawn with createImageBitmap on the canvas.
  const webCodecs = isSecureContext && canDecodeH264() && location.hash !== "#mse";
  document.documentElement.dataset.player = webCodecs ? "webcodecs" : "mse";
  video.hidden = webCodecs;
  canvas.hidden = !webCodecs;

  document.addEventListener("click", () => {
    if (document.fullscreenElement) void document.exitFullscreen();
    else if (video.requestFullscreen && !webCodecs) void video.requestFullscreen().catch(() => {});
    else if (document.documentElement.requestFullscreen) void document.documentElement.requestFullscreen().catch(() => {});
    else (video as unknown as { webkitEnterFullscreen?: () => void }).webkitEnterFullscreen?.();
  });

  const sync = new ClockSync();
  // WebCodecs plays H.264 at once; the plain-HTTP page starts with JPEG and switches when the link can't
  // carry it, and from 60 fps to 30 the same way; a pick made on the page overrides either
  const store = pageStore();
  const prefs = loadPrefs(store);
  const codecSwitch = new CodecSwitch(webCodecs ? "h264" : "jpeg");
  const fpsFallback = new FpsFallback();
  let playing: HttpCast | null = null;
  let codecWord = "";
  let mbit = "";
  let viewers = "";
  let delay = "";
  let fps = "";
  let shownCount = 0;
  let shownSince = performance.now();
  let videoFrames = 0;
  const redraw = () => text(statLine, [viewers, codecWord, fps, mbit, delay].filter(Boolean).join("  "));
  const showStat = (s: Stat) => {
    const now = performance.now();
    let n = shownCount;
    if (!video.hidden && video.getVideoPlaybackQuality) {
      // MediaSource reports no frame by frame: the element counts what it painted
      const total = video.getVideoPlaybackQuality().totalVideoFrames;
      n = Math.max(0, total - videoFrames);
      videoFrames = total;
    }
    fps = `${Math.round((n * 1000) / Math.max(1, now - shownSince))} fps`;
    shownCount = 0;
    shownSince = now;
    mbit = `${((s.bytes * 8) / 1e6 / (s.intervalMs / 1000)).toFixed(1)} Mbit/s`;
    redraw();
    if (!playing) return;
    const pixfmt = playing.info.pixfmt;
    const automatic = observeAutomatic(codecSwitch, fpsFallback, prefs, s, pixfmt, now, playing.info.fps);
    if (automatic) void playing.stop(`${SWITCH_WHY} ${automatic}`);
  };
  // the Audience tiles over the picture, while the analog picture is what is shown (the bridge answers 404 when the view does not run)
  const audience = new AudienceView(chip);
  let picture: CastInfo["picture"] = null;
  pollAudience(audience, () => playing !== null && picture === "analog");
  const showCast = (c: CastInfo) => { picture = c.picture ?? null; viewers = c.viewers === 1 ? "1 viewer" : `${c.viewers} viewers`; redraw(); };

  let fatal = false;
  /** a picture was shown on this page: errors after that are worth a reconnect, not the card */
  let shownOnce = false;
  let lowerLevel = false;
  let current: HttpCast | null = null;
  let visible = document.visibilityState !== "hidden";
  document.addEventListener("visibilitychange", () => {
    visible = document.visibilityState !== "hidden";
    if (!visible) void current?.stop("the page is in the background");
  });

  /** Plays one stream to its end; resolves with why. */
  const play = async (cast: HttpCast): Promise<string> => {
    current = cast;
    playing = cast;
    audience.setPicture(cast.info.w, cast.info.h);
    codecWord = `${cast.info.pixfmt === PIXFMT.MJPEG ? "JPEG" : "H.264"} ${cast.info.fps}`;
    let shownPts: () => number | null = () => null;
    let output: { close: () => void };
    let shownNow = false;
    const fail = (why: string) => {
      if (shownOnce) { void cast.stop(`playback error: ${why}`); return; }
      fatal = true;
      video.hidden = canvas.hidden = true;
      showCard(card, "This browser cannot play this video.", why);
      void cast.stop("not playable here");
    };
    const live = () => { shownCount++; shownOnce = shownNow = true; setChip("live", "live"); };
    let flush: ReturnType<typeof setInterval> | null = null;
    if (cast.info.pixfmt === PIXFMT.MJPEG) {
      document.documentElement.dataset.player = "jpeg";
      video.hidden = true;
      canvas.hidden = false;
      const p = new JpegPlayer(canvas, fail, {
        shown: (pts) => { shownPts = () => pts; live(); },
      }, { w: cast.info.w, h: cast.info.h });
      cast.onFrame = (data, ptsUs) => { void p.push(data, ptsUs); };
      output = p;
    } else if (webCodecs) {
      document.documentElement.dataset.player = "webcodecs";
      video.hidden = true;
      canvas.hidden = false;
      const p = new H264Player(canvas, fail, {
        shown: (pts) => { shownPts = () => pts; live(); },
      });
      cast.onFrame = (data, ptsUs) => { void p.push(data, ptsUs, accessUnit(data)); };
      output = p;
    } else {
      if (sourceKind() === null) return fail(NO_MEDIA_SOURCE);
      video.hidden = false;
      canvas.hidden = true;
      const appendFailed = (why: string) => {
        // a browser may take level 5.2 as a type and fail on the data: the next session tries 4.2
        if (!shownNow && !lowerLevel) lowerLevel = true;
        else if (!shownNow) return fail(why);
        void cast.stop(`playback error: ${why}`);
      };
      const sink = new Sink(video, live, fail, appendFailed, lowerLevel);
      // the analog picture's small frames go one per fragment: at 30 fps a batch of 8 alone was a quarter second
      const batch = cast.info.w * cast.info.h <= SMALL_PICTURE ? 1 : BATCH_FRAMES;
      const frags = new Fragments((s) => sink.push(s), cast.info, (why) => void cast.stop(why), batch);
      cast.onFrame = (data, ptsUs) => frags.push(data, ptsUs);
      flush = setInterval(() => frags.flush(), FLUSH_MS);
      shownPts = () => !shownNow || frags.epochUs === null ? null : frags.epochUs + sink.currentTime * 1e6;
      output = sink;
    }
    cast.onStat = showStat;

    const watchdog = new Watchdog(() => performance.now());
    const info = setInterval(() => {
      const stuck = watchdog.check(shownPts());
      if (stuck) void cast.stop(stuck);
      void castState().then(showCast, () => {});
      void pingDevice().then((p) => sync.add(p), () => {});
      const pts = shownPts();
      const ms = pts === null ? null : latencyMs(performance.now() * 1000, sync.offsetUs, pts);
      delay = ms === null ? "" : `${(ms / 1000).toFixed(1)} s`;
      redraw();
    }, INFO_EVERY_MS);
    void castState().then(showCast, () => {});
    void pingDevice().then((p) => sync.add(p), () => {});
    try {
      return await cast.ended;
    } finally {
      clearInterval(info);
      if (flush) clearInterval(flush);
      output.close();
      current = null;
      playing = null;
      codecWord = "";
      delay = "";
      redraw();
    }
  };

  addControls(prefs, (p) => {
    savePrefs(store, p);
    void current?.stop(`${SWITCH_WHY} the picked settings`);
  });

  void keepPlaying({
    open: () => openHttpCast({ source: "auto", ...streamRequest(prefs, { codec: codecSwitch.codec, fps: fpsFallback.fps }) }),
    play,
    state: () => castState(),
    sleep: (ms) => new Promise((ok) => setTimeout(ok, ms)),
    visible: () => visible,
    chip: setChip,
    stopped: () => fatal,
    again: endedForSwitch,
  });
}

function showCard(card: HTMLElement, title: string, advice: string) {
  card.hidden = false;
  card.replaceChildren();
  const h = document.createElement("p");
  h.className = "t";
  h.textContent = title;
  const p = document.createElement("p");
  p.textContent = advice;
  card.append(h, p);
}

if (typeof document !== "undefined" && document.getElementById("video")) main();
