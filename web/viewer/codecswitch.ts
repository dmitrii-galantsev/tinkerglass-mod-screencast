// The plain-HTTP page's codec: JPEG plays with the least delay, but over a link that can't carry it
// the picture turns into a slideshow while H.264 would keep the frame rate. Once the bridge offered
// switch_fps frames per second for switch_ms while fewer reached this page, the page asks for H.264
// for the rest of its session; it never goes back, so it cannot flap (contract.json h264).
import contract from "../../contract.json" with { type: "json" };
import { PIXFMT, type Stat } from "../wire.ts";

export const SWITCH_FPS = contract.h264.switch_fps;
export const SWITCH_MS = contract.h264.switch_ms;
/** the reason a stream ends with when the source changes to H.264: pages come back at once */
export const SWITCH_WHY = contract.h264.switch_why;

export type Codec = "jpeg" | "h264";

export class CodecSwitch {
  codec: Codec;
  private lowSince: number | null = null;

  constructor(start: Codec = "jpeg") {
    this.codec = start;
  }

  /** A STAT record of a stream of pixfmt at nowMs; true once, when the page should reconnect asking H.264. */
  observe(s: Stat, pixfmt: number, nowMs: number): boolean {
    if (this.codec === "h264") return false;
    if (pixfmt !== PIXFMT.MJPEG || s.intervalMs <= 0) {
      this.lowSince = null;
      return false;
    }
    // frames the source made: those encoded and those skipped for the bitrate (the link's limit)
    const offered = ((s.inFrames + s.dropped) * 1000) / s.intervalMs;
    const got = (s.sent * 1000) / s.intervalMs;
    // a picture that comes slowly (snow, a weak signal) is not the link's fault: H.264 would not help
    if (offered < SWITCH_FPS || got >= SWITCH_FPS) {
      this.lowSince = null;
      return false;
    }
    this.lowSince ??= nowMs - s.intervalMs;
    if (nowMs - this.lowSince < SWITCH_MS) return false;
    this.codec = "h264";
    return true;
  }
}

/** A stream that ended for the switch (this page's or another's): reconnect without the usual wait. */
export function endedForSwitch(why: string): boolean {
  return why.endsWith(SWITCH_WHY);
}
