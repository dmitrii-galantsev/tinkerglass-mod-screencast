// The phone page: fetch the bridge's HTTP stream and play it. Where the browser has WebCodecs, H.264 is
// decoded into a canvas; elsewhere the Annex B access units are remuxed to fMP4 and played with
// MediaSource (ManagedMediaSource on iPhone). h264way.ts chooses. It holds the live edge and
// reconnects by itself.
import { castState, openHttpCast, pingDevice, type CastInfo, type HttpCast } from "../httpcast.ts";
import { accessUnit } from "../h264.ts";
import { canDecodeH264, H264Player } from "../player.ts";
import { JpegPlayer } from "../jpeg.ts";
import { PIXFMT, type Stat } from "../wire.ts";
import { BATCH_FRAMES, Fragments } from "./fragments.ts";
import { avcC, codecOfAvcC, LEVEL_1080P, patchAvcCLevel, patchInitLevel } from "./fmp4.ts";
import { H264Way, type H264Output } from "./h264way.ts";
import { ClockSync, delayText, latencyMs, median } from "./latency.ts";
import { CodecSwitch, endedForSwitch, FpsFallback, observeAutomatic, SWITCH_WHY } from "./codecswitch.ts";
import { addControls } from "./controls.ts";
import { loadPrefs, pageStore, savePrefs, streamRequest } from "./prefs.ts";
import { MsePlayer, NO_MEDIA_SOURCE, sourceKind } from "./mse.ts";
import { reach } from "./ask.ts";
import { goggles, outdated, securePage, type Goggles } from "./remote.ts";
import { CurrentStream, keepPlaying, Watchdog, type ChipState } from "./session.ts";

const FLUSH_MS = 100;
/** up to this many pixels a picture is sent one frame per MP4 fragment */
const SMALL_PICTURE = 1280 * 720;
const INFO_EVERY_MS = 2000;
const NOTICE_MS = 20_000;
const OWN_MS = 3000;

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

export function main(from: Goggles): void {
  const video = byId<HTMLVideoElement>("video");
  const canvas = byId<HTMLCanvasElement>("canvas");
  const chip = byId("chip");
  const statLine = byId("stat");
  const card = byId("card");
  const setChip = (state: ChipState, words: string) => { chip.dataset.state = state; text(chip, words); };
  const { base, init } = from;

  // #mse skips WebCodecs, to compare the two on one browser. The analog source's JPEG frames need
  // neither: they are drawn with createImageBitmap on the canvas.
  const h264Way = new H264Way(canDecodeH264() && location.hash !== "#mse");
  const showPlayer = (player: "jpeg" | "webcodecs" | "mse") => {
    document.documentElement.dataset.player = player;
    video.hidden = player !== "mse";
    canvas.hidden = player === "mse";
  };
  showPlayer(h264Way.way);

  document.addEventListener("click", () => {
    if (document.fullscreenElement) void document.exitFullscreen();
    else if (!video.hidden && video.requestFullscreen) void video.requestFullscreen().catch(() => {});
    else if (document.documentElement.requestFullscreen) void document.documentElement.requestFullscreen().catch(() => {});
    else (video as unknown as { webkitEnterFullscreen?: () => void }).webkitEnterFullscreen?.();
  });

  const sync = new ClockSync();
  // the analog picture starts as JPEG and switches to H.264 when the link can't carry it, and from 60 fps
  // to 30 the same way; a pick made on the page overrides either
  const store = pageStore();
  const prefs = loadPrefs(store);
  const codecSwitch = new CodecSwitch();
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
  const notice = byId<HTMLAnchorElement>("notice");
  const showNotice = (words: string, href = "") => {
    text(notice, words);
    if (href) notice.href = href;
    notice.hidden = false;
    setTimeout(() => { notice.hidden = true; }, NOTICE_MS);     // it lies on the picture
  };
  notice.addEventListener("click", (e) => e.stopPropagation());
  let checked = false;
  const checkVersion = (theirs: string) => {
    if (!base || checked) return;
    checked = true;
    if (outdated(theirs)) showNotice("Open once with internet to update");
  };
  const showCast = (c: CastInfo) => { checkVersion(c.version); viewers = c.viewers === 1 ? "1 viewer" : `${c.viewers} viewers`; redraw(); };

  let fatal = false;
  /** a picture was shown on this page: errors after that are worth a reconnect, not the card */
  let shownOnce = false;
  let lowerLevel = false;
  const stream = new CurrentStream();
  let visible = document.visibilityState !== "hidden";
  document.addEventListener("visibilitychange", () => {
    visible = document.visibilityState !== "hidden";
    if (!visible) stream.stop("the page is in the background");
  });

  /** Plays one stream to its end; resolves with why. */
  const play = async (cast: HttpCast): Promise<string> => {
    playing = cast;
    codecWord = cast.info.pixfmt === PIXFMT.MJPEG ? "JPEG" : "";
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
    let delays: number[] = [];
    const age = (ptsUs: number) => latencyMs(performance.now() * 1000, sync.offsetUs, ptsUs);
    const drawn = (ptsUs: number) => {
      shownPts = () => ptsUs;
      const ms = age(ptsUs);
      if (ms !== null) delays.push(ms);
      live();
    };
    const openMedia = (): H264Output => {
      showPlayer("mse");
      codecWord = "MediaSource";
      if (sourceKind() === null) {
        fail(NO_MEDIA_SOURCE);
        return { push: () => {}, close: () => {} };
      }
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
      const flush = setInterval(() => frags.flush(), FLUSH_MS);
      shownPts = () => !shownNow || frags.epochUs === null ? null : frags.epochUs + sink.currentTime * 1e6;
      return {
        push: (data, ptsUs) => frags.push(data, ptsUs),
        close: () => { clearInterval(flush); sink.close(); },
      };
    };
    if (cast.info.pixfmt === PIXFMT.MJPEG) {
      showPlayer("jpeg");
      const p = new JpegPlayer(canvas, fail, { shown: drawn }, { w: cast.info.w, h: cast.info.h });
      cast.onFrame = (data, ptsUs) => { void p.push(data, ptsUs); };
      output = p;
    } else {
      const h264 = h264Way.open({
        webcodecs: (events) => {
          showPlayer("webcodecs");
          codecWord = "WebCodecs";
          const p = new H264Player(canvas, events.failed, { shown: events.shown });
          return { push: (data, ptsUs) => void p.push(data, ptsUs, accessUnit(data)), close: () => p.close() };
        },
        media: openMedia,
        shown: drawn,
        failed: fail,
        gaveUp: (why) => {
          // MediaSource has shown nothing yet
          shownNow = false;
          delays = [];
          console.warn(`WebCodecs: ${why}. Going on with MediaSource.`);
        },
      });
      cast.onFrame = h264.push;
      output = h264;
    }
    cast.onStat = showStat;

    const watchdog = new Watchdog(() => performance.now());
    const info = setInterval(() => {
      const stuck = watchdog.check(shownPts());
      if (stuck) void cast.stop(stuck);
      void castState(base, { init }).then(showCast, () => {});
      void pingDevice(base, { init }).then((p) => sync.add(p), () => {});
      const pts = shownPts();
      // MediaSource reports no picture of its own: its play position is looked at now
      const ms = delays.length || pts === null ? median(delays) : age(pts);
      delays = [];
      delay = ms === null ? "" : `delay ${delayText(ms)}`;
      redraw();
    }, INFO_EVERY_MS);
    void castState(base, { init }).then(showCast, () => {});
    void pingDevice(base, { init }).then((p) => sync.add(p), () => {});
    try {
      return await cast.ended;
    } finally {
      clearInterval(info);
      output.close();
      playing = null;
      codecWord = "";
      delay = "";
      redraw();
    }
  };

  addControls(prefs, (p) => {
    savePrefs(store, p);
    stream.stop(`${SWITCH_WHY} the picked settings`);
  });

  const begin = () => void keepPlaying({
    open: () => stream.open((signal) => openHttpCast({ ...from, signal, source: "auto",
      ...streamRequest(prefs, { codec: codecSwitch.codec, fps: fpsFallback.fps }) })),
    play,
    state: () => castState(base, { init }),
    sleep: (ms) => new Promise((ok) => setTimeout(ok, ms)),
    visible: () => visible,
    chip: setChip,
    stopped: () => fatal,
    again: endedForSwitch,
  });

  if (base) {
    void navigator.serviceWorker?.register("./sw.js").catch(() => {});
    void reach(card, from).then(begin);
    return;
  }
  const faster = securePage(location, navigator.userAgent, canDecodeH264());
  if (faster) showNotice(`Faster in Chrome: ${faster.replace("https://", "").split("#")[0]} (the first time with internet)`, faster);
  begin();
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

if (typeof document !== "undefined" && document.getElementById("video"))
  void goggles(location, isSecureContext, () => castState("", { init: { signal: AbortSignal.timeout(OWN_MS) } })).then(main);
