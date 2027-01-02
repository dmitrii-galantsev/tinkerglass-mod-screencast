// The page's latency estimate: the bridge stamps frames with its own clock, so the page learns
// the offset between the two clocks from /api/ping (halfway through the round trip) and reads
// the age of the frame under the playhead against it.
import type { Ping } from "../httpcast.ts";

/** Device clock minus page clock in µs, from one ping whose `t` is the page's send time in µs. */
export function clockOffsetUs(p: Ping): number {
  return p.deviceUs - (p.t + (p.rttMs * 1000) / 2);
}

/** Keeps the offset of the ping with the shortest round trip: the least asymmetric one. */
export class ClockSync {
  private best: Ping | null = null;

  add(p: Ping): void {
    if (!this.best || p.rttMs <= this.best.rttMs * 1.5) this.best = p;
  }

  get offsetUs(): number | null { return this.best ? clockOffsetUs(this.best) : null; }
}

/** Milliseconds from the shown frame's capture stamp to now, or null before a ping answered. */
export function latencyMs(nowUs: number, offsetUs: number | null, shownPtsUs: number): number | null {
  if (offsetUs === null) return null;
  const ms = (nowUs + offsetUs - shownPtsUs) / 1000;
  return ms >= 0 && ms < 60_000 ? ms : null;
}

export function median(ms: number[]): number | null {
  if (!ms.length) return null;
  return [...ms].sort((a, b) => a - b)[ms.length >> 1];
}

export const delayText = (ms: number) => ms < 1000 ? `${Math.round(ms)} ms` : `${(ms / 1000).toFixed(1)} s`;
