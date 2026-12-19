// The fan-out (bridge/fanout.c) with fake sources that publish from their own threads: one open for
// three viewers, the same frames to all of them, a slow viewer that skips alone, the caps and the
// source rules, the ring's caps, a source that fails or dies, the stop, and joins, leaves and
// publishes at once. TG_TEST_SANITIZE=thread|address builds it with that sanitizer (thread: run
// under `setarch -R`).
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { linuxC } from "../../../host/testing.ts";
import { tmpDir } from "../../../host/leftovers.ts";
import { rmSync } from "node:fs";

const { after, before, test } = linuxC;
const HERE = dirname(fileURLToPath(import.meta.url));
const ROOT = resolve(HERE, "../../..");
const TMP = tmpDir("screencast-fanout-");
const BIN = join(TMP, "fanout");
const SAN = process.env.TG_TEST_SANITIZE;

before(() => {
  const san = SAN === "thread" ? ["-g", "-fsanitize=thread"] : SAN === "address" ? ["-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined"] : [];
  execFileSync("cc", [...san, "-O1", "-Wall", "-Wextra", "-Werror", "-std=gnu11", "-pthread",
    "-I", resolve(HERE, "../bridge"), "-I", resolve(HERE, "../gen"), "-I", join(ROOT, "device/lib/usbvideo"), "-I", join(ROOT, "device/sdk"),
    "-o", BIN, resolve(HERE, "fanout_test.c")]);
});
after(() => rmSync(TMP, { recursive: true, force: true }));

for (const [what, arg] of [
  ["three viewers share one open and its frames; the caps, the linger, no thread or descriptor left", "shared"],
  ["a viewer that stops reading skips alone and resumes at a key frame, with what it missed counted on it", "slow"],
  ["a viewer behind by more than viewer_lag_ms skips to the newest key frame", "lag"],
  ["a frame that never reached the ring makes every viewer resume at a key frame after it", "gap"],
  ["the drone source's one shape, its cap, a browser never gets it, and the one-source rule", "nv12"],
  ["low memory refuses a viewer with its reason", "memory"],
  ["the ring never holds more than its frames or its bytes", "ring"],
  ["a source that fails to open, one that dies, the stop", "lifecycle"],
  ["joins, leaves, publishes and gaps at once keep the caps and lose nothing", "race"],
  ["joins at the same moment cannot pass the cap together", "caprace"],
  ["asking for H.264 moves a JPEG analog source and its viewers to H.264, and never makes it flap", "switch"],
  ["a codec picked by hand moves the analog source unless another viewer picked first; the rate only goes up", "pick"],
] as const) {
  test(what, { timeout: 60000 }, () => {
    assert.equal(execFileSync(BIN, [arg], { timeout: 50000, stdio: ["ignore", "pipe", "ignore"] }).toString().trim(), `fanout ${arg} ok`);
  });
}
