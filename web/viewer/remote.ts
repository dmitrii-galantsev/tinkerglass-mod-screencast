// The same page, opened from a site over https instead of from the goggles: Chrome has its video decoder
// only there (and on localhost, to try it out). It then asks the goggles across the network, which Chrome allows after a
// question to the person (Local Network Access), and which the bridge answers for contract viewer.origins.
import contract from "../../contract.json" with { type: "json" };
import type { CastRequestInit } from "../httpcast.ts";

/** the hotspot's address */
const HOTSPOT = "192.168.4.1";
const PORT = contract.cast_net.http_port;
/** This page's version: mod.json's, which a test holds it to. */
export const VERSION = "0.10.5";

export interface Goggles {
  /** "" when this page came from them */
  base: string;
  init?: CastRequestInit;
}

const isPrivate = (ip: string): boolean => {
  const m = /^(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})$/.exec(ip);
  if (!m || m.slice(1).some((n) => Number(n) > 255)) return false;
  const [a, b] = [Number(m[1]), Number(m[2])];
  return a === 10 || (a === 172 && b >= 16 && b < 32) || (a === 192 && b === 168);
};

const named = (hash: string) => new URLSearchParams(hash.slice(1)).get("goggles");

/** Where the goggles are: behind the page itself, or for a secure page at #goggles=<private address>[:port], else
 * the hotspot. On localhost it is either: a test server that answers as the bridge does, which `own` tells. */
export async function goggles(at: { protocol: string; hash: string }, secure: boolean, own: () => Promise<{ app: string }>): Promise<Goggles> {
  if (!secure) return { base: "" };
  const link = named(at.hash);
  if (at.protocol === "http:" && link === null && await own().then((c) => c.app === "screencast", () => false)) return { base: "" };
  const [ip = "", port = String(PORT)] = (link ?? "").split(":");
  const valid = isPrivate(ip) && /^\d{1,5}$/.test(port) && Number(port) > 0 && Number(port) < 65536;
  return { base: `http://${valid ? ip : HOTSPOT}:${valid ? port : PORT}`, init: { targetAddressSpace: "local" } };
}

/** Chrome's own user agent and nothing after it: Samsung's, Edge's and Opera's add their names, an app's built-in view
 * has Version/4.0. Browsers that copy it exactly (Vanadium) cannot be told apart, so the line names Chrome. */
const CHROME = /\(KHTML, like Gecko\) Chrome\/(\d+)[\d.]* (?:Mobile )?Safari\/[\d.]+$/;

/** The secure page for a browser that plays better there: Chrome, which allows it since 142. Null for all others
 * and where the decoder is here already. */
export function securePage(at: { protocol: string; hostname: string; port: string }, userAgent: string, hasDecoder: boolean,
  page = contract.viewer.secure_page): string | null {
  const chrome = Number(CHROME.exec(userAgent)?.[1] ?? 0);
  if (!page || at.protocol !== "http:" || hasDecoder || chrome < 142 || !isPrivate(at.hostname)) return null;
  const port = at.port || "80";
  const here = port === String(PORT) ? at.hostname : `${at.hostname}:${port}`;
  return here === HOTSPOT ? page : `${page}#goggles=${here}`;
}

/** Whether the goggles are newer than this page: one kept from a site may be, where there is no internet to renew it. */
export function outdated(theirs: string, ours = VERSION): boolean {
  const [a, b] = [theirs, ours].map((v) => (/^\d+\.\d+\.\d+/.exec(v)?.[0] ?? "0.0.0").split(".").map(Number));
  const i = a.findIndex((n, k) => n !== b[k]);
  return i >= 0 && a[i] > b[i];
}

export type Permission = "granted" | "prompt" | "denied";

/** What the browser will say to a request to the local network; "prompt" where it does not tell. */
export async function permission(query = (name: string) => navigator.permissions.query({ name: name as PermissionName })): Promise<Permission> {
  for (const name of ["local-network", "local-network-access"]) {
    try { return (await query(name)).state; } catch { /* not this browser's name for it */ }
  }
  return "prompt";
}
