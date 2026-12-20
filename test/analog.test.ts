// The Analog ring reader (bridge/analog.c): a slot's timestamp stays the one its seq check validated.
// TG_TEST_SANITIZE=thread|address builds it with that sanitizer (thread: run under `setarch -R`).
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { readFileSync, rmSync } from "node:fs";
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

// Analog's ring is a sequence lock. A host on x86 never reorders these loads, so no run here can catch a
// missing fence; the order in the source is what is checked.
test("each recheck of a slot's seq after reading it follows an acquire fence", () => {
  const src = readFileSync(resolve(HERE, "../bridge/analog.c"), "utf8");
  const body = src.slice(src.indexOf("const cast_slot_t *s ="), src.indexOf("cast_frame *f = cast_frame_new"));
  const reads = [/const uint64_t pts_us = s->pts_us;/, /A\.encoder->encode\(/];
  for (const read of reads) {
    const after = body.slice(read.exec(body)!.index);
    const recheck = after.search(/atomic_load_explicit\(&s->seq,/);
    assert.ok(recheck > 0, `${read}: a seq check after it`);
    assert.match(after.slice(0, recheck), /atomic_thread_fence\(memory_order_acquire\);\s*(if \()?$/, `${read}: fenced before its recheck`);
  }
});
