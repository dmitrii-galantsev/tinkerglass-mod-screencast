// The H.264 helper's session (bridge/venc.c) against a fake of DJI's encoder HAL: venc_test.c.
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
const TMP = tmpDir("screencast-venc-");
const BIN = join(TMP, "venc");
const SAN = process.env.TG_TEST_SANITIZE;

before(() => {
  const san = SAN === "thread" ? ["-g", "-fsanitize=thread"] : SAN === "address" ? ["-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined"] : [];
  execFileSync("cc", [...san, "-O1", "-Wall", "-Wextra", "-Werror", "-std=gnu11", "-pthread", "-I", resolve(HERE, "../bridge"),
    "-o", BIN, resolve(HERE, "venc_test.c"), resolve(HERE, "../bridge/venc.c")]);
});
after(() => rmSync(TMP, { recursive: true, force: true }));

test("the H.264 session's configuration at DJI's offsets, key frames, a full queue, a bitrate change, a mute encoder, a teardown that stops before freeing", () => {
  const out = execFileSync(BIN, { encoding: "utf8" });
  assert.match(out, /ok\n$/, out);
});
