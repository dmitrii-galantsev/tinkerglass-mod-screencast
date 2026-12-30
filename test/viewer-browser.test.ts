// The page in a real browser: skipped by name unless TG_VIEWER_CHROMIUM names a Chromium.
import assert from "node:assert/strict";
import { test } from "node:test";
import { runBrowser } from "./viewer_browser.ts";

const chromium = process.env.TG_VIEWER_CHROMIUM;

test("the viewer plays the test server's stream in Chromium and says live", { skip: !chromium && "TG_VIEWER_CHROMIUM is not set" }, async () => {
  const r = await runBrowser(chromium!);
  assert.ok(r.ok, JSON.stringify(r));
});
