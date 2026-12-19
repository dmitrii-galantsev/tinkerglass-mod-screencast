// The viewer's two picks, kept per page in localStorage: the codec (Auto, JPEG, H.264) and the frame
// rate (30, 60). Auto and an unpicked rate leave the page's own choices on (codecswitch.ts); a pick
// overrides them, and a picked codec is sent with pick=1 so the bridge moves the source to it.
import type { Codec, Fps } from "./codecswitch.ts";

export type CodecPick = "auto" | Codec;
export interface Prefs {
  codec: CodecPick;
  /** null: not picked, 60 that falls back to 30 when the link can't hold it */
  fps: Fps | null;
}

export const CODEC_KEY = "tg.screencast.codec";
export const FPS_KEY = "tg.screencast.fps";

type Store = Pick<Storage, "getItem" | "setItem" | "removeItem">;

export function loadPrefs(store: Store | null): Prefs {
  const prefs: Prefs = { codec: "auto", fps: null };
  if (!store) return prefs;
  const codec = store.getItem(CODEC_KEY);
  if (codec === "jpeg" || codec === "h264") prefs.codec = codec;
  const fps = store.getItem(FPS_KEY);
  if (fps === "30") prefs.fps = 30;
  if (fps === "60") prefs.fps = 60;
  return prefs;
}

export function savePrefs(store: Store | null, p: Prefs): void {
  if (!store) return;
  if (p.codec === "auto") store.removeItem(CODEC_KEY);
  else store.setItem(CODEC_KEY, p.codec);
  if (p.fps === null) store.removeItem(FPS_KEY);
  else store.setItem(FPS_KEY, String(p.fps));
}

/** What to ask the bridge for: the picks where made, else the page's own choices. */
export function streamRequest(p: Prefs, auto: { codec: Codec; fps: Fps }): { codec: Codec; pick: boolean; fps: Fps } {
  if (p.codec === "auto") return { codec: auto.codec, pick: false, fps: p.fps ?? auto.fps };
  return { codec: p.codec, pick: true, fps: p.fps ?? auto.fps };
}

/** localStorage, or null where the page may not use it (a sandboxed frame, storage off) */
export function pageStore(): Store | null {
  try {
    const s = globalThis.localStorage;
    s.getItem(CODEC_KEY);
    return s;
  } catch {
    return null;
  }
}
