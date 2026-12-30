// The PC program's session over the link (host/link-cast.ts): one that starts the bridge, and one that joins a running bridge.
import assert from "node:assert/strict";
import { test } from "node:test";
import { Code, type ControlLink } from "../../../host/core/src/link.ts";
import { startCast } from "../host/link-cast.ts";
import { Health } from "../web/health.ts";
import { accessUnits, replayStream } from "../web/replay.ts";

const stream = Uint8Array.from([0, 0, 0, 1, 0x67, 0x64, 0, 0x34, 0xac, 0, 0, 0, 1, 0x68, 0xee, 0x3c, 0, 0, 0, 1, 0x65, 0xb8, 1, 2, 3]);

function fakeLink(code: Code) {
  const calls: string[] = [];
  const link = {
    launch: async (o: { entry: string; replace: boolean }) => { calls.push(`launch ${o.entry} replace=${o.replace}`); return { pid: 41, code }; },
    writeFile: async (path: string, bytes: Uint8Array) => { calls.push(`write ${path.replace(/-\d+-\d+$/, "")} ${new TextDecoder().decode(bytes)}`); },
    openStream: async (service: string, pid: number) => { calls.push(`open ${service} ${pid}`); return replayStream(accessUnits(stream), { fps: 60 }); },
    readWhole: async () => new TextEncoder().encode("1 first line\n2 the liveview is in use\n"),
  } as unknown as ControlLink;
  return { link, calls };
}
const options = () => ({ health: new Health(false), want: { format: "h264" as const }, onFrame: () => {} });

test("a cast over the link starts the bridge and opens that instance's stream", async () => {
  const { link, calls } = fakeLink(Code.OK);
  await (await startCast({ ...options(), link })).stop();
  assert.deepEqual(calls, ["launch screencast replace=false", "open screencast 41"]);
});

test("a running bridge keeps its viewers: it is asked for its stream, not replaced", async () => {
  const { link, calls } = fakeLink(Code.ALREADY_RUNNING);
  await (await startCast({ ...options(), link })).stop();
  assert.deepEqual(calls, ["launch screencast replace=false", "write /data/tinkerglass/run/screencast/req-tg-screencast usb\n", "open screencast 41"]);
});

test("a refused launch says why, from the bridge's log", async () => {
  const { link } = fakeLink(Code.OK);
  Object.assign(link, { launch: async () => { throw new Error("it did not start"); } });
  await assert.rejects(startCast({ ...options(), link }), /it did not start: the liveview is in use/);
  await assert.rejects(startCast(options()), /needs a link or a pipe/);
});
