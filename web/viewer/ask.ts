// The secure page's first step: reach the goggles across the local network. Chrome asks the person once, at the
// first request, so that one follows a press of the button; later visits go straight to the picture.
import { castState } from "../httpcast.ts";
import { permission, type Goggles } from "./remote.ts";

/** An answer on the hotspot takes milliseconds; a phone that sends it over mobile data gets none. */
const ANSWER_MS = 5000;
/** The same with the browser's question in between. */
const PERSON_MS = 120_000;

const WELCOME = ["Watch your goggles here", "Join the goggles' Wi-Fi, then connect. If the browser asks to access other devices on your local network, choose Allow."];
const BLOCKED = ["This site may not reach your goggles", "Tap the icon beside the address, open the permissions and allow local network access."];
const SILENT = ["No answer from the goggles", "Is this device on the goggles' Wi-Fi, and Screen Cast on? On a phone, turn mobile data off, or choose to stay connected when it says that the Wi-Fi has no internet. Not every browser lets a site reach them: Chrome does, from version 142."];

/** Resolves once the goggles have answered. */
export async function reach(card: HTMLElement, { base, init }: Goggles): Promise<void> {
  const answers = (ms: number) => castState(base, { init: { ...init, signal: AbortSignal.timeout(ms) } }).then(() => true, () => false);
  const show = ([title, words]: string[], pressed: () => void) => {
    const t = document.createElement("p");
    t.className = "t";
    t.textContent = title;
    const p = document.createElement("p");
    p.textContent = words;
    const connect = document.createElement("button");
    connect.textContent = "Connect";
    connect.addEventListener("click", (e) => {
      e.stopPropagation();      // not the page's full screen
      connect.disabled = true;
      pressed();
    });
    const plain = document.createElement("a");
    plain.href = `${base}/`;
    plain.textContent = `or the goggles' own page: ${plain.href}`;
    card.replaceChildren(t, p, connect, plain);
    card.hidden = false;
  };
  let words = WELCOME;
  if (await permission() === "granted") {
    if (await answers(ANSWER_MS)) return;
    words = SILENT;
  }
  for (;;) {
    await new Promise<void>((pressed) => show(words, pressed));
    if (await answers(await permission() === "granted" ? ANSWER_MS : PERSON_MS)) break;
    words = await permission() === "denied" ? BLOCKED : SILENT;
  }
  card.hidden = true;
}
