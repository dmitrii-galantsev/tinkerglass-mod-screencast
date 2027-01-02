// The page's reconnect loop with its dependencies passed in, so a host test can drive it against
// the test server with a fake clock: open, play until the stream ends, wait 1 s (then up to 5 s),
// and open again. After a refusal it first polls /api/cast every 2 s until the bridge has something
// to play, at most POLL_MAX times.
import { retrySchedule, type CastInfo, type HttpCast } from "../httpcast.ts";

export type ChipState = "waiting" | "live" | "ended";

export interface SessionDeps {
  open: () => Promise<HttpCast>;
  /** plays one stream to its end and resolves with why */
  play: (cast: HttpCast) => Promise<string>;
  state: () => Promise<CastInfo>;
  sleep: (ms: number) => Promise<void>;
  /** false while the tab is hidden: the loop idles and holds no stream */
  visible: () => boolean;
  chip: (state: ChipState, words: string) => void;
  now?: () => number;
  /** true once the loop should stop for good */
  stopped?: () => boolean;
  /** true for an end after which the page opens again at once: no wait, no polling */
  again?: (why: string) => boolean;
}

export const POLL_MS = 2000;
/** a page that was refused tries again after this many polls even when nothing plays yet: the bridge
 * opens a source only for a viewer, so waiting for "live" alone could wait forever */
export const POLL_MAX = 5;
/** A stream that ended sooner than this was a refusal, not a session: the backoff keeps growing. */
export const STABLE_MS = 3000;
/** at most this many reconnects in a row skip the wait (a bridge that keeps refusing gets the backoff) */
export const AGAIN_MAX = 3;

export async function keepPlaying(d: SessionDeps): Promise<void> {
  let attempt = 0;
  let quick = 0;
  const now = d.now ?? (() => performance.now());
  const done = () => d.stopped?.() ?? false;
  while (!done()) {
    if (!d.visible()) { await d.sleep(500); continue; }
    d.chip("waiting", attempt ? "reconnecting" : "connecting");
    let why = "";
    let played = false;
    try {
      const cast = await d.open();
      const began = now();
      why = await d.play(cast);
      played = now() - began >= STABLE_MS;
      if (played) attempt = 0;
      d.chip("ended", why);
    } catch (e) {
      why = (e as Error).message;
      d.chip("ended", why);
    }
    if (done()) break;
    if (d.again?.(why) && quick < AGAIN_MAX) {
      quick++;
      continue;
    }
    quick = 0;
    const wait = retrySchedule(attempt++);
    d.chip("waiting", `again in ${Math.round(wait / 1000)} s`);
    await d.sleep(wait);
    // a stream that played and ended (its source died, the bridge restarted it): open again, which is
    // what starts a source; only a refusal waits for the goggles to have something
    if (played) continue;
    for (let polls = 0; polls < POLL_MAX && !done() && d.visible(); polls++) {
      const live = await d.state().then((s) => s.state === "live", () => false);
      if (live) break;
      d.chip("waiting", "waiting for the goggles");
      await d.sleep(POLL_MS);
    }
  }
}

/** The page's one stream, from its request on: what ends it has to work while the goggles have not answered yet, too. */
export class CurrentStream {
  private end: ((why: string) => void) | null = null;

  async open(opener: (signal: AbortSignal) => Promise<HttpCast>): Promise<HttpCast> {
    const abort = new AbortController();
    let stopped = "";
    this.end = (why) => { stopped = why; abort.abort(); };
    try {
      const cast = await opener(abort.signal);
      this.end = (why) => void cast.stop(why);
      return cast;
    } catch (e) {
      this.end = null;
      throw stopped ? new Error(stopped) : e;
    }
  }

  stop(why: string): void { this.end?.(why); }
}

/** No picture this long after the stream opened ends the session... */
export const FIRST_PICTURE_MS = 10_000;
/** ...and neither does a picture that stopped moving for this long, so the chip never says live over a frozen frame. */
export const FROZEN_MS = 6000;

/** Fed the position of the shown picture on every check; says why the session should end, or null. */
export class Watchdog {
  private last: number | null = null;
  private since: number;
  private readonly now: () => number;

  constructor(now: () => number) {
    this.now = now;
    this.since = now();
  }

  check(position: number | null): string | null {
    const t = this.now();
    if (position === null) return t - this.since >= FIRST_PICTURE_MS ? "no picture" : null;
    if (position !== this.last) { this.last = position; this.since = t; return null; }
    return t - this.since >= FROZEN_MS ? "the picture stopped" : null;
  }
}
