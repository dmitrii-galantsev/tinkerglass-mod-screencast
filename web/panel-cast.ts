// A Screen Cast session on the standalone panel: the bridge is launched through PanelClient.launch
// without replacing a running one, a running bridge is asked to offer its link stream or to serve the
// network with a request file in Screen Cast's run directory (PanelClient.writeRunFile), and the
// stream comes from PanelClient.stream (the panel host opens it for the launch's pid).
import type { PanelClient } from "#tg/panel";
import contract from "../contract.json" with { type: "json" };
import { startCast, type Cast, type Pipe } from "./cast.ts";
import type { AccessUnit } from "./h264.ts";
import type { Health } from "./health.ts";
import type { Info, Want } from "./wire.ts";

export interface PanelCastOptions {
  client: PanelClient;
  want: Want;
  health: Health;
  onFrame: (data: Uint8Array, info: Info, ptsUs: number, au: AccessUnit | null) => void;
  onLog?: (line: string) => void;
  signal?: AbortSignal;
}

let requestSeq = 0;

/** Ask a running bridge to offer its link stream or to serve the network too. */
export async function requestBridge(client: PanelClient, line: "usb" | "net", onLog?: (line: string) => void): Promise<void> {
  const name = `req-panel-${Date.now()}-${++requestSeq}`;
  onLog?.(line === "net" ? "asking the running bridge to serve the network" : "asking the running bridge for its link stream");
  await client.writeRunFile(name, new TextEncoder().encode(`${line}\n`));
}

/** Resolves "cancelled" once signal aborts; never without one. */
function cancelledBy(signal?: AbortSignal): Promise<"cancelled"> {
  return new Promise((ok) => {
    if (signal?.aborted) ok("cancelled");
    else signal?.addEventListener("abort", () => ok("cancelled"), { once: true });
  });
}

/** A launch failure with the bridge log's last line, when the panel can read it. */
async function launchError(client: PanelClient, error: unknown): Promise<Error> {
  const message = error instanceof Error ? error.message : String(error);
  try {
    if (typeof client.readFile !== "function") return new Error(message);
    const log = new TextDecoder().decode(await client.readFile(contract.panel.bridge_log)).trim();
    const last = log.split("\n").pop()?.replace(/^\d+ /, "");
    return new Error(last && !message.includes(last) ? `${message}: ${last}` : message);
  } catch { return new Error(message); }
}

/** Start (or join) the bridge for USB and wrap its link stream (the panel host opens it) in a cast session. */
export async function startPanelCast(o: PanelCastOptions): Promise<Cast> {
  const fail = (e: unknown) => { o.health.end(e instanceof Error ? e.message : String(e)); return e; };
  if (o.signal?.aborted) throw fail(new Error("the start was cancelled"));
  const cancelled = cancelledBy(o.signal);
  // the stream reaches the bridge the launch answered (the one it started, or the one already running)
  const asking = (async () => {
    let r: { pid: number; alreadyRunning: boolean };
    try { r = await o.client.launch(0, [], { replace: false }); }
    catch (e) { throw await launchError(o.client, e); }
    if (r.alreadyRunning && !o.signal?.aborted) await requestBridge(o.client, "usb", o.onLog);
    return r;
  })();
  const launched = await Promise.race([asking, cancelled]).catch((e) => { throw fail(e); });
  if (launched === "cancelled" || o.signal?.aborted) throw fail(new Error("the start was cancelled"));
  const opening = o.client.stream.open({ pid: launched.pid });
  const result = await Promise.race([opening, cancelled]).catch((e) => { throw fail(e); });
  if (result === "cancelled" || o.signal?.aborted) {
    // StreamClose can wait for a reply timeout. Let the caller leave now.
    void opening.then(() => o.client.stream.close()).catch(() => {});
    throw fail(new Error("the start was cancelled"));
  }
  const pipe: Pipe = {
    send: (b) => o.client.stream.send(b),
    recv: () => o.client.stream.recv(),
    close: () => o.client.stream.close(),
  };
  try {
    return await startCast({ pipe, transport: "USB", want: o.want, health: o.health, onFrame: o.onFrame, onLog: o.onLog, signal: o.signal });
  } catch (e) {
    await pipe.close().catch(() => {});
    throw fail(e);
  }
}
