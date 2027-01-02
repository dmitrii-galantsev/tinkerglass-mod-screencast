// The committed page belongs to the sources in front of it, fits the limit, and the test server
// hands it out: the asset is generated, so it is checked like generated protobuf code.
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { test } from "node:test";
import contract from "../contract.json" with { type: "json" };
import { buildViewer, viewerStatus } from "../../../host/cli/src/genviewer.ts";
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";
import { startViewerServer } from "./viewer_server.ts";

const MOD = join(dirname(fileURLToPath(import.meta.url)), "..");
const committed = () => readFileSync(join(MOD, "assets/viewer.html"), "utf8");

test("the committed viewer.html equals a fresh build", async () => {
  const status = await viewerStatus(MOD);
  assert.equal(status.problem, undefined, status.problem);
  assert.equal(committed(), await buildViewer(MOD));
  assert.equal(committed(), await buildViewer(MOD), "a build is deterministic");
});

test("the page is under viewer.bytes in the mod contract", () => {
  const bytes = Buffer.byteLength(committed());
  assert.ok(bytes <= contract.viewer.bytes, `${bytes} bytes`);
  assert.ok(bytes < 60_000, `the plan's target is under 60 KB: ${bytes}`);
});

test("the page is one self-contained black page with a video and one chip", () => {
  const html = committed();
  assert.match(html, /<video[^>]*\bmuted\b/);
  assert.match(html, /<video[^>]*\bplaysinline\b/);
  assert.match(html, /<video[^>]*\/?>/);
  assert.match(html, /disableRemotePlayback/);
  assert.equal((html.match(/<script/g) ?? []).length, 1, "one inlined script");
  assert.ok(!/<script[^>]+src=/.test(html), "nothing to fetch for the script");
  assert.ok(!html.includes("\u2014"), "no em dash");
  const links = new Set(html.match(/https?:\/\/[\w.-]+/g));
  for (const ours of contract.viewer.origins) links.delete(ours);     // the contract is in the page: CORS and the secure page
  assert.deepEqual([...links], [], "no link out of the page");
});

test("the test server serves the page at / and refuses the rest cleanly", async () => {
  const server = await startViewerServer();
  try {
    const page = await fetch(`${server.url}/`);
    assert.equal(page.status, 200);
    assert.match(page.headers.get("content-type") ?? "", /text\/html/);
    assert.equal(await page.text(), committed());
    const missing = await fetch(`${server.url}/nope`);
    assert.equal(missing.status, 404);
    const wrong = await fetch(`${server.url}/`, { method: "POST" });
    assert.equal(wrong.status, 405);
    assert.ok(server.requests.some((r) => r === "GET /nope"));
  } finally {
    await server.close();
  }
});
