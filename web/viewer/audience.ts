// The Analog mod's Audience view on the page: while the picture is the tile mosaic (a 640x480 frame, the
// contract's audience_api), every tile gets its channel, a signal bars glyph and a state dot over the
// picture, and a click or tap on a tile asks the bridge to switch to that channel. The bridge answers
// GET /cast/audience only while the view runs; anything else draws nothing.

/** One tile of GET /cast/audience. */
export interface Tile {
  slot: number;
  band: string;
  ch: number;
  mhz: number;
  state: "live" | "stale" | "none";
  dbm: number;
  age_ms: number;
}
export interface Audience { tiles: Tile[]; selected: number }
export interface Rect { x: number; y: number; w: number; h: number }

/** The mosaic frame the tile rectangles are given in. */
export const FRAME_W = 640;
export const FRAME_H = 480;
export const POLL_MS = 1000;
/** the overlay stays away this long after a pick: the picture changes within a second or two */
export const HOLD_MS = 3000;
const TILES_MAX = 8;
const PICK_PATH = "/cast/audience/pick";

/** Tile i of `count` in the 640x480 frame, as the Analog mod composes it: 3 tiles one 428x320 and two 212x160 beside it
 * (the goggles' own layout), 1, 2 or 4 tiles 2 columns of 320x240, else 4 columns of 160x240. */
export function tileRect(i: number, count: number): Rect {
  if (count === 3) return i === 0 ? { x: 0, y: 80, w: 428, h: 320 } : { x: 428, y: 80 + (i - 1) * 160, w: 212, h: 160 };
  if (count <= 4) return { x: (i % 2) * 320, y: Math.floor(i / 2) * 240, w: 320, h: 240 };
  return { x: (i % 4) * 160, y: Math.floor(i / 4) * 240, w: 160, h: 240 };
}

/** Where a w x h picture lands in a vw x vh box with object-fit: contain. */
export function pictureRect(vw: number, vh: number, w: number, h: number): Rect {
  const s = Math.min(vw / w, vh / h);
  return { x: (vw - w * s) / 2, y: (vh - h * s) / 2, w: w * s, h: h * s };
}

/** A tile's channel as the goggles name it: band letter, channel, MHz. */
export function label(t: Tile): string {
  return `${t.band}${t.ch} ${t.mhz}`;
}

/** 0 to 4 bars from the dBm; a tile with no signal has none whatever it last read. */
export function bars(t: Tile): number {
  if (t.state === "none") return 0;
  return t.dbm >= -55 ? 4 : t.dbm >= -65 ? 3 : t.dbm >= -75 ? 2 : t.dbm >= -85 ? 1 : 0;
}

const STATES: Record<Tile["state"], string> = { live: "live", stale: "last picture", none: "no signal" };

/** The answer's shape, or null: a tile list the page does not know how to draw is not drawn. */
export function parseAudience(v: unknown): Audience | null {
  const a = v as { tiles?: unknown; selected?: unknown } | null;
  if (!a || !Array.isArray(a.tiles) || a.tiles.length < 1 || a.tiles.length > TILES_MAX) return null;
  const tiles: Tile[] = [];
  for (const [i, t] of (a.tiles as Partial<Tile>[]).entries()) {
    if (!t || t.slot !== i || typeof t.band !== "string" || !/^[A-Za-z]$/.test(t.band) || !Number.isInteger(t.ch) || !Number.isInteger(t.mhz) ||
      (t.state !== "live" && t.state !== "stale" && t.state !== "none") || !Number.isInteger(t.dbm) || !Number.isInteger(t.age_ms)) return null;
    tiles.push({ slot: i, band: t.band, ch: t.ch as number, mhz: t.mhz as number, state: t.state, dbm: t.dbm as number, age_ms: t.age_ms as number });
  }
  const selected = Number.isInteger(a.selected) ? (a.selected as number) : -1;
  return { tiles, selected };
}

// Text is 16 px at least, as the page's chip; a tile is a whole button, so a tap target is never small.
const CSS = `
#aud { position: fixed; inset: 0; pointer-events: none; z-index: 1; }
#aud button { position: absolute; box-sizing: border-box; padding: 0; margin: 0; border: 0; background: transparent; color: #e8e8e8;
  font: inherit; pointer-events: auto; cursor: pointer; text-align: left; -webkit-tap-highlight-color: transparent; }
#aud button:active { background: #fff3; }
#aud button:focus-visible { outline: 3px solid #8f8; outline-offset: -3px; }
#aud .tag { position: absolute; left: 4px; top: 4px; display: flex; align-items: center; gap: 5px; max-width: calc(100% - 8px);
  padding: 2px 7px 2px 5px; border-radius: 999px; background: #000c; font-size: max(16px, 0.8vw); white-space: nowrap; }
#aud .dot { flex: none; width: 0.65em; height: 0.65em; border-radius: 50%; box-sizing: border-box; }
#aud [data-state=live] .dot { background: #8f8; }
#aud [data-state=stale] .dot { background: #fc6; }
#aud [data-state=none] .dot { border: 2px solid #999; }
#aud .bars { position: absolute; left: 4px; bottom: 4px; display: flex; align-items: flex-end; gap: 2px; padding: 4px 5px; border-radius: 6px; background: #000c; }
#aud .bars i { display: block; width: 4px; background: #555; }
#aud .bars i.on { background: #e8e8e8; }
#aud .note { position: absolute; right: 4px; bottom: 4px; padding: 2px 7px; border-radius: 999px; background: #000c; color: #f99; font-size: max(16px, 0.8vw); }
`;

export interface AudienceViewOptions {
  /** "http://192.168.4.1:47802", or "" for the page's own origin */
  base?: string;
  fetch?: typeof fetch;
  /** fetch's extra options (the https app's Local Network Access hint) */
  init?: RequestInit;
  now?: () => number;
}

export class AudienceView {
  readonly root: HTMLElement;
  private readonly base: string;
  private readonly f: typeof fetch;
  private readonly init: RequestInit;
  private readonly now: () => number;
  private readonly style: HTMLStyleElement;
  private data: Audience | null = null;
  private pic = { w: FRAME_W, h: FRAME_H };
  private heldUntil = 0;
  private buttons: HTMLButtonElement[] = [];
  private timer: ReturnType<typeof setTimeout> | null = null;

  /** `before`: the element the overlay goes in front of in the document, so the page's own readouts stay on top of it. */
  constructor(before: Element | null, o: AudienceViewOptions = {}) {
    this.base = o.base ?? "";
    this.f = o.fetch ?? ((...a) => fetch(...a));
    this.init = o.init ?? {};
    this.now = o.now ?? (() => performance.now());
    this.style = document.createElement("style");
    this.style.textContent = CSS;
    document.head.append(this.style);
    this.root = document.createElement("div");
    this.root.id = "aud";
    this.root.hidden = true;
    // a tap on a tile is the tile's, not the page's (which toggles full screen)
    this.root.addEventListener("click", (e) => e.stopPropagation());
    if (before?.parentNode) before.parentNode.insertBefore(this.root, before);
    else document.body.append(this.root);
    window.addEventListener("resize", () => this.draw());
  }

  /** The shape of the picture being shown; the tiles follow it. */
  setPicture(w: number, h: number): void {
    if (w > 0 && h > 0 && (w !== this.pic.w || h !== this.pic.h)) {
      this.pic = { w, h };
      this.draw();
    }
  }

  /** The newest answer of GET /cast/audience; null draws nothing. */
  update(a: Audience | null): void {
    this.data = a;
    this.draw();
  }

  /** One poll: draws what the bridge says, nothing when it has no audience, the answer is not the contract's or the request failed. */
  async poll(): Promise<void> {
    let a: Audience | null = null;
    try {
      const r = await this.f(`${this.base}/cast/audience`, { ...this.init, cache: "no-store", signal: AbortSignal.timeout(2000) });
      if (r.ok) a = parseAudience(await r.json());
    } catch { /* no answer is no tiles */ }
    this.update(a);
  }

  /** Asks the bridge to switch to the tile's channel. True when it took it. */
  async pick(slot: number): Promise<boolean> {
    try {
      const r = await this.f(`${this.base}${PICK_PATH}?slot=${slot}`, {
        ...this.init, method: "POST", headers: { "X-Tinkerglass-Control": "1" }, cache: "no-store", signal: AbortSignal.timeout(3000),
      });
      return r.status === 204;
    } catch {
      return false;
    }
  }

  private async tapped(i: number): Promise<void> {
    const ok = await this.pick(i);
    const b = this.buttons[i];
    if (ok) {
      this.heldUntil = this.now() + HOLD_MS;
      this.draw();
      return;
    }
    if (!b) return;
    const note = document.createElement("span");
    note.className = "note";
    note.textContent = "not sent";
    b.append(note);
    setTimeout(() => note.remove(), 1500);
  }

  private draw(): void {
    const a = this.data;
    const shown = !!a && this.now() >= this.heldUntil;
    this.root.hidden = !shown;
    if (!a || !shown) {
      if (this.timer === null && a && this.heldUntil > this.now()) this.timer = setTimeout(() => { this.timer = null; this.draw(); }, this.heldUntil - this.now() + 10);
      return;
    }
    if (this.buttons.length !== a.tiles.length) {
      this.root.replaceChildren();
      this.buttons = a.tiles.map((t) => {
        const b = document.createElement("button");
        b.type = "button";
        b.dataset.slot = String(t.slot);
        b.innerHTML = `<span class="tag"><span class="dot"></span><span class="txt"></span></span><span class="bars"><i></i><i></i><i></i><i></i></span>`;
        b.addEventListener("click", () => { void this.tapped(t.slot); });
        return b;
      });
      this.root.append(...this.buttons);
    }
    const box = pictureRect(this.root.clientWidth || window.innerWidth, this.root.clientHeight || window.innerHeight, this.pic.w, this.pic.h);
    const sx = box.w / FRAME_W, sy = box.h / FRAME_H;
    for (const [i, t] of a.tiles.entries()) {
      const b = this.buttons[i];
      const r = tileRect(i, a.tiles.length);
      b.style.left = `${box.x + r.x * sx}px`;
      b.style.top = `${box.y + r.y * sy}px`;
      b.style.width = `${r.w * sx}px`;
      b.style.height = `${r.h * sy}px`;
      b.dataset.state = t.state;
      if (i === a.selected) b.setAttribute("aria-current", "true");
      else b.removeAttribute("aria-current");
      const txt = b.querySelector(".txt") as HTMLElement;
      if (txt.textContent !== label(t)) txt.textContent = label(t);
      const n = bars(t);
      b.setAttribute("aria-label", `${label(t)} MHz, ${STATES[t.state]}, ${n} of 4 bars. Watch it`);
      b.querySelectorAll<HTMLElement>(".bars i").forEach((el, k) => {
        el.className = k < n ? "on" : "";
        el.style.height = `${6 + 4 * k}px`;
      });
    }
  }
}

/** Polls once a second while `active()` says the analog picture is shown; hides the tiles when it does not. */
export function pollAudience(view: AudienceView, active: () => boolean, every = POLL_MS): () => void {
  let busy = false;
  const id = setInterval(() => {
    if (!active()) { view.update(null); return; }
    if (busy) return;
    busy = true;
    void view.poll().finally(() => { busy = false; });
  }, every);
  return () => clearInterval(id);
}
