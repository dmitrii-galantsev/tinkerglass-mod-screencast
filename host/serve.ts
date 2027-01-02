// `tg run screencast --serve` and `--stop`: the bridge's launch requests that a tap in the console
// cannot be told apart from by name. A plain launch request is USB (README.md).
import { device, devPath } from "#tg/core/contract.ts";
import contract from "../contract.json" with { type: "json" };
import { launchApp } from "#tg/core/apps.ts";
import { shq, sleep, type Device } from "#tg/core/device.ts";

const RUN = "screencast";
const LOG = devPath("run", `${RUN}/${device.files.bridge_log}`);
const LOCK = devPath("run", `${RUN}/${device.files.screencast_lock}`);
const POLL_MS = 250;
/** The network link may still be starting (device.limits.link_ready_max_ms) before the bridge answers. */
const SERVE_MS = device.limits.link_ready_max_ms + 10000;
const STOP_MS = 10000;

/** The log's inode and text: every bridge opens a log of its own. */
async function readLog(dev: Device): Promise<{ id: string; text: string }> {
  const r = await dev.sh(`set -- $(ls -i ${shq(LOG)} 2>/dev/null); echo "$1"; cat ${shq(LOG)} 2>/dev/null`);
  const nl = r.out.indexOf("\n");
  return { id: r.out.slice(0, nl < 0 ? 0 : nl).trim(), text: nl < 0 ? "" : r.out.slice(nl + 1) };
}

/** One request file for the bridge: `run/screencast/req-<writer>-<pid>-<n>`, written as .<name> and renamed. */
async function writeRequest(dev: Device, line: string, timeoutMs = 5000): Promise<void> {
  const name = `${contract.requests.prefix}cli-${Date.now()}-${Math.floor(Math.random() * 1e9)}`;
  const path = devPath("run", `${RUN}/${name}`);
  const aside = path.replace(/[^/]+$/, (base) => `.${base}`);
  if ((await dev.sh(`printf '%s\n' ${shq(line)} > ${shq(aside)} && mv ${shq(aside)} ${shq(path)}`)).code !== 0)
    throw new Error(`cannot write the request ${path}`);
  const end = Date.now() + timeoutMs;
  while (Date.now() < end) {
    await sleep(100);
    if ((await dev.sh(`[ -e ${shq(path)} ]`)).code !== 0) return;
  }
}

const LISTENING = /\blistening on (\S+) TCP (\d+)$/m;
const where = (up: RegExpExecArray) => `serving the network on ${up[1]}:${up[2]} (tg run screencast --discover, or --host=${up[1]}:${up[2]})`;

/** Ask the bridge that is running to serve the network too (a `net` request): its viewers stay. Resolves with where it
 *  listens, from the lines it logged after the request, or from the log's last listening line when it already served. */
async function askRunningBridge(dev: Device, log: (s: string) => void, timeoutMs: number): Promise<string> {
  log("asking the running bridge to serve the network");
  const before = await readLog(dev);
  await writeRequest(dev, "net");
  const end = Date.now() + timeoutMs;
  let now = before;
  while (Date.now() < end) {
    now = await readLog(dev);
    const fresh = now.id === before.id ? now.text.slice(before.text.length) : now.text;
    const up = LISTENING.exec(fresh);
    if (up) return where(up);
    if (/\bnet: this bridge already serves the network$/m.test(fresh)) {
      const all = [...now.text.matchAll(/\blistening on (\S+) TCP (\d+)$/gm)].pop();
      if (all) return where(all as unknown as RegExpExecArray);
    }
    const bad = /\bnet: (.*)$/m.exec(fresh);
    if (bad) throw new Error(bad[1]);
    await sleep(POLL_MS);
  }
  const tail = now.text.trim().split("\n").slice(-3).join(" | ");
  throw new Error(`the running bridge did not start listening within ${Math.round(timeoutMs / 1000)} s${tail ? `: ${tail}` : ""}`);
}

/** Start the bridge serving the network link (no USB fallback). A bridge that is running is asked to serve it as well and
 *  keeps its viewers; otherwise one is launched. Resolves with the line that says where it listens; throws with the
 *  bridge's reason when it does not. */
export async function serveNetwork(dev: Device, log: (s: string) => void, timeoutMs = SERVE_MS): Promise<string> {
  if (await bridgeRunning(dev)) return await askRunningBridge(dev, log, timeoutMs);
  const before = await readLog(dev);
  await launchApp(dev, "screencast", ["--network"]);
  log("asked the goggles to serve the network");
  const end = Date.now() + timeoutMs;
  let now = before;
  while (Date.now() < end) {
    await sleep(POLL_MS);
    now = await readLog(dev);
    // a launch that fails before its own log opens appends its reason to the running bridge's
    const same = now.id === before.id && !!now.id;
    const bad = /\bnot serving: (.*)$/m.exec(same ? now.text.slice(before.text.length) : now.text);
    if (bad) throw new Error(bad[1]);
    if (same) continue;
    const up = LISTENING.exec(now.text);
    if (up) return where(up);
    if (/\bmode usb\b/.test(now.text)) throw new Error("the bridge chose USB: this build's bridge does not know --network (push the screencast mod)");
  }
  const tail = now.text.trim().split("\n").slice(-3).join(" | ");
  throw new Error(`the bridge did not start listening within ${Math.round(timeoutMs / 1000)} s${tail ? `: ${tail}` : " (no log; tg logs --mod=screencast)"}`);
}

/** A bridge holds bridge.lock (a POSIX lock, which /proc/locks lists by inode) from its start to its exit. */
async function bridgeRunning(dev: Device): Promise<boolean> {
  return (await dev.sh(`set -- $(ls -i ${shq(LOCK)} 2>/dev/null); [ -n "$1" ] && grep -q ":$1 " /proc/locks`)).code === 0;
}

/** Stop a running bridge (a watching PC gets DONE). Resolves false when none was running. */
export async function stopServing(dev: Device, timeoutMs = STOP_MS): Promise<boolean> {
  const running = await bridgeRunning(dev);
  await launchApp(dev, "screencast", ["--stop"]);
  const end = Date.now() + timeoutMs;
  while (running && Date.now() < end) {
    await sleep(POLL_MS);
    if (!(await bridgeRunning(dev))) return true;
  }
  if (running) throw new Error("the bridge did not stop within " + Math.round(timeoutMs / 1000) + " s (tg logs --mod=screencast)");
  return false;
}
