// A Screen Cast session from this computer: over the link the bridge is launched and its stream opened (one already
// running is asked for its stream and keeps its viewers), over the network the caller brings the connection.
import { device, devPath } from "#tg/core/contract.ts";
import { Code, type ControlLink } from "#tg/core/link.ts";
import { startCast as startSession, type Cast, type CastOptions, type Pipe } from "../web/cast.ts";

/** The most the link waits: a running network bridge may take most of it to release its link. */
const LAUNCH_READY_MS = device.limits.link_ready_max_ms;
/** The bridge's link stream (tg_stream.h): the mod's id. */
const SERVICE = "screencast";
const LOG = devPath("run", `screencast/${device.files.bridge_log}`);
/** A running bridge takes a file with this prefix from its run directory as a request (README.md, "Several viewers"). */
const REQUEST = "req-tg-screencast-";

/** Start the bridge for the link, or ask the running one for its stream; a refusal carries the last line of its log. */
async function launch(link: ControlLink, onLog?: (line: string) => void): Promise<number> {
  try {
    const r = await link.launch({ entry: "screencast", replace: false, readyTimeoutMs: LAUNCH_READY_MS });
    if (r.code !== Code.ALREADY_RUNNING) return r.pid;
    onLog?.("asking the running bridge for its link stream");
    await link.writeFile(devPath("run", `screencast/${REQUEST}${process.pid}-${Date.now()}`), new TextEncoder().encode("usb\n"));
    return r.pid;
  } catch (e) {
    const log = await link.readWhole(LOG).catch(() => null);
    const last = log ? new TextDecoder().decode(log).trim().split("\n").pop()?.replace(/^\d+ /, "") : undefined;
    throw new Error(last ? `${(e as Error).message}: ${last}` : (e as Error).message);
  }
}

export async function startCast({ link, pipe, ...o }: Omit<CastOptions, "pipe" | "transport"> & { link?: ControlLink; pipe?: Pipe }): Promise<Cast> {
  if (pipe) return startSession({ ...o, pipe, transport: "network" });
  if (!link) throw new Error("startCast needs a link or a pipe");
  const pid = await launch(link, o.onLog);
  o.onLog?.(`bridge started (pid ${pid})`);
  return startSession({ ...o, pipe: await link.openStream(SERVICE, pid), transport: "USB" });
}
