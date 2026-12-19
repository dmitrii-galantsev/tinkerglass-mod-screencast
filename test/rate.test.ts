// The analog source's rate control (bridge/rate.c) on a simulated clock: rate_test.c.
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { rmSync } from "node:fs";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { linuxC } from "../../../host/testing.ts";
import { tmpDir } from "../../../host/leftovers.ts";

const { after, before, test } = linuxC;
const HERE = dirname(fileURLToPath(import.meta.url));
const TMP = tmpDir("screencast-rate-");
const BIN = join(TMP, "rate");

before(() => {
  execFileSync("cc", ["-O1", "-Wall", "-Wextra", "-Werror", "-std=gnu11", "-I", resolve(HERE, "../bridge"), "-o", BIN,
    resolve(HERE, "rate_test.c"), resolve(HERE, "../bridge/rate.c")]);
});
after(() => rmSync(TMP, { recursive: true, force: true }));

test("clean pictures keep every frame; grain goes to half size; snow loses frames, never the bitrate; a queueing link lowers it", () => {
  const out = execFileSync(BIN, { encoding: "utf8" });
  assert.match(out, /ok\n$/, out);
});
