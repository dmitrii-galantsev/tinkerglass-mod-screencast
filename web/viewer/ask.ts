// The secure page's first step: reach the goggles across the local network. The browser asks the person once, at
// the first request, so that one follows a press of the button; later visits go straight to the picture.
import { castState } from "../httpcast.ts";
import { permission, type Goggles, type Permission } from "./remote.ts";

/** An answer on the hotspot takes milliseconds; a phone that sends it over mobile data gets none. */
const ANSWER_MS = 5000;
/** A request that may wait for the person. */
const PERSON_MS = 120_000;
const LOOK_MS = 250;
const RETRY_MS = 2000;

type Words = [title: string, words: string];
export const WELCOME: Words = ["Watch your goggles here", "Join the goggles' Wi-Fi, then connect. If the browser asks to access other devices on your local network, choose Allow."];
export const ASKED: Words = ["Press Allow when the browser asks", "It asks whether this site may access other devices on your local network. The picture then comes by itself. No question? Join the goggles' Wi-Fi, switch Screen Cast on and connect again."];
export const BLOCKED: Words = ["This site may not reach your goggles", "Tap the icon beside the address, open the permissions and allow local network access."];
export const SILENT: Words = ["No answer from the goggles yet", "The picture comes by itself once they answer. Is this device on the goggles' Wi-Fi, and Screen Cast on? On a phone, turn mobile data off, or choose to stay connected when it says that the Wi-Fi has no internet. Not every browser lets a site reach them: Chrome does, from version 142."];

/** For a browser that does not tell its permission: nothing goes on by itself there. */
export const AGAIN: Words = ["No answer from the goggles", "If you have just pressed Allow, connect again. Otherwise: is this device on the goggles' Wi-Fi, and Screen Cast on? On a phone, turn mobile data off. Not every browser lets a site reach them: Chrome does, from version 142."];

export interface AskDeps {
  permission: () => Promise<Permission>;
  /** one request: whether the goggles answered within ms */
  answers: (ms: number, signal: AbortSignal) => Promise<boolean>;
  /** shows the words and a button; resolves when it is pressed */
  show: (words: Words) => Promise<void>;
  sleep: (ms: number) => Promise<void>;
  /** resolves once the page is in view */
  visible: () => Promise<void>;
}

/** Resolves once the goggles have answered. A failed request says nothing while the browser's question is open: the
 * browser connects before it asks, and the bridge drops a connection that stays silent for http_head_ms. So the
 * permission is watched instead. Only the button makes a request that may bring up the question. */
export async function untilAnswered(d: AskDeps): Promise<void> {
  let asking = false;       // the button was pressed
  let shown: Words | null = null;
  let pressed = Promise.resolve();
  const show = (words: Words) => {
    if (shown === words) return;
    shown = words;
    pressed = d.show(words).then(() => { asking = true; shown = null; });
  };
  const sleep = (ms: number) => d.sleep(ms).then(d.visible);
  for (;;) {
    await d.visible();
    const state = await d.permission();
    if (state === "granted") {
      asking = false;
      if (await d.answers(ANSWER_MS, new AbortController().signal)) return;
      if (await d.permission() === state) show(SILENT);
    } else if (state === "denied") {
      asking = false;
      show(BLOCKED);
    } else if (!asking) {
      if (!shown) show(WELCOME);
    } else {
      asking = false;
      show(ASKED);
      const attempt = new AbortController();
      let over = false;
      const answered = d.answers(PERSON_MS, attempt.signal).finally(() => { over = true; });
      while (!over && !asking && await d.permission() === state) await Promise.race([answered, pressed, sleep(LOOK_MS)]);
      if (over && await answered) return;
      attempt.abort();
      if (asking) continue;
      if (state === "unknown") show(AGAIN);
    }
    const now = await d.permission();
    if (now !== state) continue;
    await Promise.race([pressed, sleep(now === "granted" ? RETRY_MS : LOOK_MS)]);
  }
}

export async function reach(card: HTMLElement, { base, init }: Goggles): Promise<void> {
  const show = ([title, words]: Words) => new Promise<void>((pressed) => {
    const t = document.createElement("p");
    t.className = "t";
    t.textContent = title;
    const p = document.createElement("p");
    p.textContent = words;
    const connect = document.createElement("button");
    connect.textContent = "Connect";
    connect.addEventListener("click", (e) => {
      e.stopPropagation();      // not the page's full screen
      pressed();
    });
    const plain = document.createElement("a");
    plain.href = `${base}/`;
    plain.textContent = `or the goggles' own page: ${plain.href}`;
    card.replaceChildren(t, p, connect, plain);
    card.hidden = false;
  });
  await untilAnswered({
    permission,
    answers: (ms, signal) => castState(base, { init: { ...init, signal: AbortSignal.any([signal, AbortSignal.timeout(ms)]) } }).then(() => true, () => false),
    show,
    sleep: (ms) => new Promise((ok) => setTimeout(ok, ms)),
    visible: () => new Promise((ok) => {
      const look = () => {
        if (document.hidden) return;
        document.removeEventListener("visibilitychange", look);
        ok();
      };
      document.addEventListener("visibilitychange", look);
      look();
    }),
  });
  card.hidden = true;
}
