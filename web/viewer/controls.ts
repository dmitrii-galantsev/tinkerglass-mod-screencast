// The viewer's picks on the page: a gear by the readout opens two segmented rows, Codec (Auto, JPEG,
// H.264) and Frame rate (30, 60). Built here so the page's layout (page.html) stays its own; only the
// few rules the controls need come with them.
import type { Prefs } from "./prefs.ts";

const CSS = `
#picks-open { position: fixed; right: 8px; bottom: calc(30px + env(safe-area-inset-bottom)); width: 32px; height: 32px;
  padding: 6px; border: 0; border-radius: 999px; background: #000c; color: #aaa; }
#picks { position: fixed; right: 8px; bottom: calc(68px + env(safe-area-inset-bottom)); padding: 8px; border-radius: 10px;
  background: #000d; display: grid; gap: 6px; font-size: 12px; }
#picks [role=group] { display: flex; align-items: center; gap: 4px; }
#picks span { min-width: 68px; color: #888; }
#picks button { min-width: 44px; min-height: 32px; border: 1px solid #444; border-radius: 6px; background: #111; color: #ccc; }
#picks button[aria-pressed=true] { background: #2a2a2a; border-color: #8f8; color: #fff; }
`;

const GEAR = `<svg viewBox="0 0 24 24" width="20" height="20" fill="none" stroke="currentColor" stroke-width="2" aria-hidden="true">
<circle cx="12" cy="12" r="3"/><path d="M12 2v3M12 19v3M2 12h3M19 12h3M4.9 4.9l2.1 2.1M17 17l2.1 2.1M4.9 19.1L7 17M17 7l2.1-2.1"/></svg>`;

const CODECS: [Prefs["codec"], string][] = [["auto", "Auto"], ["jpeg", "JPEG"], ["h264", "H.264"]];
const RATES: [30 | 60, string][] = [[30, "30"], [60, "60"]];

function group<T>(label: string, options: [T, string][], current: () => T, choose: (v: T) => void): HTMLElement {
  const g = document.createElement("div");
  g.setAttribute("role", "group");
  g.setAttribute("aria-label", label);
  const name = document.createElement("span");
  name.textContent = label;
  g.append(name);
  const buttons = options.map(([value, text]) => {
    const b = document.createElement("button");
    b.type = "button";
    b.textContent = text;
    b.addEventListener("click", () => {
      choose(value);
      for (const [i, o] of buttons.entries()) o.setAttribute("aria-pressed", String(options[i][0] === current()));
    });
    b.setAttribute("aria-pressed", String(value === current()));
    return b;
  });
  g.append(...buttons);
  return g;
}

/** Adds the gear and the picks to the page; `changed` gets the new picks (the page reconnects with them). */
export function addControls(prefs: Prefs, changed: (p: Prefs) => void): void {
  const style = document.createElement("style");
  style.textContent = CSS;
  document.head.append(style);
  const open = document.createElement("button");
  open.id = "picks-open";
  open.type = "button";
  open.setAttribute("aria-label", "Stream settings");
  open.setAttribute("aria-expanded", "false");
  open.innerHTML = GEAR;
  const panel = document.createElement("div");
  panel.id = "picks";
  panel.hidden = true;
  panel.append(
    group("Codec", CODECS, () => prefs.codec, (v) => { prefs.codec = v; changed(prefs); }),
    group("Frame rate", RATES, () => prefs.fps ?? 60, (v) => { prefs.fps = v; changed(prefs); }),
  );
  open.addEventListener("click", () => {
    panel.hidden = !panel.hidden;
    open.setAttribute("aria-expanded", String(!panel.hidden));
  });
  // taps here are the controls', not the page's (which toggles full screen)
  for (const el of [open, panel]) el.addEventListener("click", (e) => e.stopPropagation());
  document.body.append(open, panel);
}
