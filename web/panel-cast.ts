// A Screen Cast session on the standalone panel: the USB video interface comes from PanelClient.video
// (the panel host opens it), the bridge is launched through PanelClient.launch without replacing a
// running one, and a running bridge is asked for the USB interface or the network with a request
// file in Screen Cast's run directory (PanelClient.writeRunFile).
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

/** Ask a running bridge to take the USB video interface or to serve the network too. */
export async function requestBridge(client: PanelClient, line: "usb" | "net", onLog?: (line: string) => void): Promise<void> {
  const name = `req-panel-${Date.now()}-${++requestSeq}`;
  onLog?.(line === "net" ? "asking the running bridge to serve the network" : "asking the running bridge for the USB video interface");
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

/** Start (or join) the bridge for USB and wrap the panel host's video interface in a cast session. */
export async function startPanelCast(o: PanelCastOptions): Promise<Cast> {
  if (o.signal?.aborted) { o.health.end("the start was cancelled"); throw new Error("the start was cancelled"); }
  try { await o.client.video.open(); }
  catch (e) { o.health.end(e instanceof Error ? e.message : String(e)); throw e; }
  const pipe: Pipe = {
    send: (b) => o.client.video.send(b),
    recv: () => o.client.video.recv(),
    close: () => o.client.video.close(),
  };
  const cancelled = cancelledBy(o.signal);
  try {
    const asking = (async () => {
      let r: { alreadyRunning: boolean };
      try { r = await o.client.launch(0, [], { replace: false }); }
      catch (e) { throw await launchError(o.client, e); }
      if (r.alreadyRunning) await requestBridge(o.client, "usb", o.onLog);
      return r;
    })();
    if (await Promise.race([asking, cancelled]) === "cancelled" || o.signal?.aborted)
      throw new Error("the start was cancelled");
    return await startCast({ pipe, transport: "USB", want: o.want, health: o.health, onFrame: o.onFrame, onLog: o.onLog, signal: o.signal });
  } catch (e) {
    await pipe.close().catch(() => {});
    o.health.end(e instanceof Error ? e.message : String(e));
    throw e;
  }
}
