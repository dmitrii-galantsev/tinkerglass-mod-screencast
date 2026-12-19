// The Analog ring reader (bridge/analog.c): a slot's timestamp stays the one its seq check validated.
// TG_TEST_SANITIZE=thread|address builds it with that sanitizer (thread: run under `setarch -R`).
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { rmSync } from "node:fs";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { linuxC } from "../../../host/testing.ts";
import { tmpDir } from "../../../host/leftovers.ts";

const { after, before, test } = linuxC;
const HERE = dirname(fileURLToPath(import.meta.url));
const ROOT = resolve(HERE, "../../..");
const TMP = tmpDir("screencast-analog-");
const BIN = join(TMP, "analog");
const SAN = process.env.TG_TEST_SANITIZE;

before(() => {
  const san = SAN === "thread" ? ["-g", "-fsanitize=thread"] : SAN === "address" ? ["-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined"] : [];
  execFileSync("cc", [...san, "-O1", "-Wall", "-Wextra", "-Werror", "-std=gnu11", "-pthread",
    "-I", resolve(HERE, "../bridge"), "-I", resolve(HERE, "../gen"), "-I", join(ROOT, "device/lib/usbvideo"), "-I", join(ROOT, "device/sdk"),
    "-o", BIN, resolve(HERE, "analog_test.c"), resolve(HERE, "../bridge/rate.c")]);
});
after(() => rmSync(TMP, { recursive: true, force: true }));

test("a slot overwritten after its last seq check cannot change the published frame's timestamp", () => {
  const out = execFileSync(BIN, { encoding: "utf8" });
  assert.match(out, /ok\n$/, out);
});
