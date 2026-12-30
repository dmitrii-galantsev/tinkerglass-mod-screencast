// The plain-HTTP page's automatic choices, each made once per page session so it cannot flap
// (contract.json h264 and jpeg):
// - codec: JPEG plays with the least delay, but over a link that can't carry it the picture turns into
//   a slideshow while H.264 would keep the frame rate. Once the bridge offered switch_fps frames per
//   second for switch_ms while fewer reached this page, the page asks for H.264.
// - frame rate: a page on 60 fps whose JPEG link delivers fewer than fps_fallback frames a second of the
//   60 offered, for switch_ms, asks for 30. H.264 holds its bitrate at either rate, so it stays at 60.
import contract from "../../contract.json" with { type: "json" };
import { PIXFMT, type Stat } from "../wire.ts";

export const SWITCH_FPS = contract.h264.switch_fps;
export const SWITCH_MS = contract.h264.switch_ms;
/** how every reason a switch ends a stream with starts: pages come back at once */
export const SWITCH_WHY = contract.h264.switch_why;
export const FPS_LOW = contract.jpeg.fps;
export const FPS_HIGH = contract.jpeg.fps_high;
export const FPS_FALLBACK = contract.jpeg.fps_fallback;

export type Codec = "jpeg" | "h264";
export type Fps = 30 | 60;

/** True once a JPEG stream has been offered at least `offered` fps for SWITCH_MS while fewer than `got` arrived. */
class LowFor {
  private since: number | null = null;

  constructor(private readonly offered: number, private readonly got: number) {}

  observe(s: Stat, pixfmt: number, nowMs: number, maxOffered = Number.POSITIVE_INFINITY): boolean {
    if (pixfmt !== PIXFMT.MJPEG || s.intervalMs <= 0) {
      this.since = null;
      return false;
    }
    // frames the source made: those encoded and those skipped for the bitrate (the link's limit).
    // INFO's rate caps the sum: STAT's dropped also holds this viewer's drops, already in inFrames.
    const offered = Math.min(maxOffered, ((s.inFrames + s.dropped) * 1000) / s.intervalMs);
    const got = (s.sent * 1000) / s.intervalMs;
    // a picture that comes slowly (snow, a weak signal) is not the link's fault
    if (offered < this.offered || got >= this.got) {
      this.since = null;
      return false;
    }
    this.since ??= nowMs - s.intervalMs;
    return nowMs - this.since >= SWITCH_MS;
  }
}

export class CodecSwitch {
  codec: Codec;
  private readonly low = new LowFor(SWITCH_FPS, SWITCH_FPS);

  constructor(start: Codec = "jpeg") {
    this.codec = start;
  }

  /** A STAT record of a stream of pixfmt at nowMs; true once, when the page should reconnect asking H.264. */
  observe(s: Stat, pixfmt: number, nowMs: number, maxOffered?: number): boolean {
    if (this.codec === "h264") return false;
    if (!this.low.observe(s, pixfmt, nowMs, maxOffered)) return false;
    this.codec = "h264";
    return true;
  }
}

export class FpsFallback {
  fps: Fps;
  private readonly low = new LowFor(FPS_FALLBACK, FPS_FALLBACK);

  constructor(start: Fps = FPS_HIGH as Fps) {
    this.fps = start;
  }

  /** As CodecSwitch.observe; true once, when the page should reconnect asking 30 fps. */
  observe(s: Stat, pixfmt: number, nowMs: number, maxOffered?: number): boolean {
    if (this.fps !== FPS_HIGH) return false;
    if (!this.low.observe(s, pixfmt, nowMs, maxOffered)) return false;
    this.fps = FPS_LOW as Fps;
    return true;
  }
}

/** The page's automatic choice for one STAT, and the words its reconnect ends with. */
export function observeAutomatic(codec: CodecSwitch, fps: FpsFallback, prefs: { codec: "auto" | Codec; fps: Fps | null }, s: Stat, pixfmt: number, nowMs: number, infoFps?: number): string | null {
  if (prefs.codec === "auto" && codec.observe(s, pixfmt, nowMs, infoFps)) return "H.264";
  if (prefs.fps === null && fps.observe(s, pixfmt, nowMs, infoFps)) return "30 fps";
  return null;
}

/** A stream that ended for a switch (this page's or another viewer's): reconnect without the usual wait. */
export function endedForSwitch(why: string): boolean {
  return why.startsWith(SWITCH_WHY) || why.includes(`: ${SWITCH_WHY}`);
}
