// The remuxer against a real Annex B stream: the box tree parses back, the init segment carries
// the stream's SPS and PPS, the fragments carry every access unit once, and ffprobe reads the
// result (skipped by name where there is no ffprobe).
import assert from "node:assert/strict";
import { spawnSync } from "node:child_process";
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { test } from "node:test";
import { accessUnits } from "../web/replay.ts";
import { annexBToSamples, avcC, boxTree, findBox, initSegment, mediaSegment, parseBoxes, patchAvcCLevel, patchInitLevel, type Box } from "../web/viewer/fmp4.ts";

/** A real 640x360 High level 5.2 clip: 60 access units, a key frame every 15, no B frames. */
const recorded = new Uint8Array(readFileSync(new URL("./fixtures/clip.h264", import.meta.url)));
const haveFfprobe = spawnSync("ffprobe", ["-version"], { stdio: "ignore" }).status === 0;

const aus = accessUnits(recorded);
const converted = annexBToSamples(aus.map((data, i) => ({ data, ptsUs: 7_000_000 + i * 33_333 })));
const init = initSegment({ sps: converted.sps!, pps: converted.pps!, w: 1920, h: 1080 });
const GROUP = 15;
const segments = Array.from({ length: Math.ceil(converted.samples.length / GROUP) }, (_, i) =>
  mediaSegment(converted.samples.slice(i * GROUP, (i + 1) * GROUP), i + 1, { epochUs: 7_000_000 }));

const cat = (...parts: Uint8Array[]) => {
  const out = new Uint8Array(parts.reduce((n, p) => n + p.length, 0));
  let at = 0;
  for (const p of parts) { out.set(p, at); at += p.length; }
  return out;
};
const kids = (data: Uint8Array, b: Box) => {
  const list = parseBoxes(data, b.data, b.start + b.size);
  // sample entries and avcC's payloads are boxes too, but only structural boxes are checked here
  return list;
};

/** Every structural box of a segment: the sizes of a container's children add up to its payload. */
function checkTree(data: Uint8Array) {
  const walk = (b: Box) => {
    if (b.type === "mdat") return;
    const list = parseBoxes(data, b.data, b.start + b.size);
    if (!list.length) return;
    assert.equal(list.reduce((n, c) => n + c.size, 0), b.size - (b.data - b.start), `${b.type} children add up`);
    for (const c of list) if (b.type !== "stsd" && b.type !== "avc1" && c.type !== "mdat") walk(c);
  };
  for (const b of parseBoxes(data)) walk(b);
  assert.equal(parseBoxes(data).reduce((n, b) => n + b.size, 0), data.length, "top-level boxes cover the buffer");
}

/** The trun sample entries of one moof. */
function samples(data: Uint8Array) {
  const moof = parseBoxes(data).find((b) => b.type === "moof")!;
  const traf = kids(data, moof).find((b) => b.type === "traf")!;
  const trun = kids(data, traf).find((b) => b.type === "trun")!;
  const dv = new DataView(data.buffer, data.byteOffset, data.byteLength);
  const n = dv.getUint32(trun.data + 4);
  const firstFlags = dv.getUint32(trun.data + 12 + 8);
  const firstCto = dv.getUint32(trun.data + 12 + 12);
  let at = trun.data + 12 + 4;
  const sizes: number[] = [];
  for (let i = 0; i < n; i++) { sizes.push(dv.getUint32(at)); at += 16; }
  return { n, firstFlags, firstCto, sizes, dataOffset: dv.getInt32(trun.data + 8) };
}

test("the init and every fragment parse back as boxes whose sizes add up", () => {
  checkTree(init);
  for (const s of segments) checkTree(s);
  const tree = boxTree(init).map((n) => n.type);
  assert.deepEqual(tree, ["ftyp", "moov"]);
});

test("avcC holds the stream's SPS and PPS", () => {
  const c = avcC(init)!;
  assert.equal(c[0], 1);
  assert.equal((c[5] & 0x1f), 1, "one SPS");
  const spsLen = (c[6] << 8) | c[7];
  assert.deepEqual([...c.subarray(8, 8 + spsLen)], [...converted.sps!]);
  const at = 8 + spsLen;
  assert.equal(c[at], 1, "one PPS");
  const ppsLen = (c[at + 1] << 8) | c[at + 2];
  assert.deepEqual([...c.subarray(at + 3, at + 3 + ppsLen)], [...converted.pps!]);
});

test("every access unit is one sample and the stamps of tfdt strictly increase", () => {
  let count = 0;
  let last = -1;
  for (const s of segments) {
    const moof = parseBoxes(s).find((b) => b.type === "moof")!;
    const traf = kids(s, moof).find((b) => b.type === "traf")!;
    const tfdt = kids(s, traf).find((b) => b.type === "tfdt")!;
    const t = Number(new DataView(s.buffer, s.byteOffset).getBigUint64(tfdt.data + 4));
    assert.ok(t > last, `tfdt ${t} after ${last}`);
    last = t;
    count += samples(s).n;
  }
  assert.equal(count, converted.samples.length);
});

test("the first sample of the first fragment is a sync sample", () => {
  assert.equal(samples(segments[0]).firstFlags, 0x02000000);
  assert.ok(samples(segments[1]).firstFlags === 0x02000000, "each fragment starts at a key frame here");
  assert.equal(samples(segments[0]).firstCto, 0, "the composition offset is zero, not the flags");
});

test("one fragment can carry every sample: the count matches", () => {
  const one = mediaSegment(converted.samples, 1, { epochUs: 7_000_000 });
  assert.equal(samples(one).n, converted.samples.length);
});

test("the samples carry lengths and no start code, and the mdat sizes match", () => {
  for (const s of segments) {
    const { sizes, dataOffset } = samples(s);
    const moof = parseBoxes(s).find((b) => b.type === "moof")!;
    const mdat = parseBoxes(s).find((b) => b.type === "mdat")!;
    assert.equal(sizes.reduce((a, b) => a + b, 0), mdat.size - 8);
    assert.equal(moof.size + 8, dataOffset);
    const payload = s.subarray(mdat.data, mdat.start + mdat.size);
    for (let i = 0, at = 0; i < sizes.length; i++) {
      const sample = payload.subarray(at, at + sizes[i]);
      at += sizes[i];
      let p = 0;
      while (p + 4 <= sample.length) {
        const n = new DataView(sample.buffer, sample.byteOffset).getUint32(p);
        const nal = sample.subarray(p + 4, p + 4 + n);
        assert.ok(![7, 8, 9].includes(nal[0] & 31), `SPS, PPS and delimiters stay out of samples (type ${nal[0] & 31})`);
        for (let j = 0; j + 2 < nal.length; j++) assert.ok(!(nal[j] === 0 && nal[j + 1] === 0 && nal[j + 2] <= 1),
          "no Annex B start code inside a NAL unit");
        p += 4 + n;
      }
      assert.equal(p, sample.length, "length-prefixed NAL units fill the sample");
    }
  }
});

test("the level patch changes exactly the level byte in avcC and the SPS", () => {
  const c = avcC(init)!;
  const patched = patchAvcCLevel(c);
  assert.equal(c[3] === 52 || c[3] === 42, true, `stream level ${c[3]}`);
  assert.equal(patched[3], 42);
  assert.equal(patched[8 + 3], 42, "the SPS inside avcC");
  for (let i = 0; i < c.length; i++) if (i !== 3 && i !== 8 + 3) assert.equal(patched[i], c[i], `byte ${i} untouched`);
  const whole = patchInitLevel(init);
  assert.equal(whole.length, init.length);
  assert.equal(parseBoxes(whole).reduce((n, b) => n + b.size, 0), whole.length);
});

test("ffprobe reads the remuxed stream with the right frame count", { skip: !haveFfprobe && "no ffprobe on this machine" }, () => {
  const dir = mkdtempSync(join(tmpdir(), "tg-fmp4-out-"));
  const file = join(dir, "out.mp4");
  writeFileSync(file, cat(init, ...segments));
  const r = spawnSync("ffprobe", ["-v", "error", "-count_frames", "-select_streams", "v:0",
    "-show_entries", "stream=nb_read_frames,codec_name", "-of", "json", file], { encoding: "utf8" });
  rmSync(dir, { recursive: true, force: true });
  assert.equal(r.status, 0, r.stderr);
  const probe = JSON.parse(r.stdout) as { streams: { codec_name: string; nb_read_frames: string }[] };
  const stream = probe.streams[0];
  assert.equal(stream.codec_name, "h264");
  assert.equal(Number(stream.nb_read_frames), converted.samples.length);
});


test("tkhd has its spec size and reads back the picture size", () => {
  const tkhd = findBox(init, "moov", "trak", "tkhd")!;
  assert.equal(tkhd.size, 92, "version 0 tkhd is 92 bytes");
  const dv = new DataView(init.buffer, init.byteOffset);
  assert.equal(dv.getUint32(tkhd.start + 84) >>> 16, 1920);
  assert.equal(dv.getUint32(tkhd.start + 88) >>> 16, 1080);
});

test("a delta sample is flagged as depending on others, in the flags field", () => {
  const one = mediaSegment(converted.samples.slice(1, 3), 1, { epochUs: 7_000_000 });
  const moof = parseBoxes(one).find((b) => b.type === "moof")!;
  const traf = kids(one, moof).find((b) => b.type === "traf")!;
  const trun = kids(one, traf).find((b) => b.type === "trun")!;
  assert.equal(new DataView(one.buffer, one.byteOffset).getUint32(trun.data + 12 + 8), 0x01010000);
});

test("every fixed-layout box has its ISO BMFF size and its fields where the spec puts them", () => {
  const dv = new DataView(init.buffer, init.byteOffset);
  const at = (...path: string[]) => findBox(init, ...path)!;
  // whole box sizes, header included, for version 0 boxes (14496-12 8.2.2, 8.3.2, 8.4.2, 8.4.3, 8.4.5.2, 8.7.2, 8.8.3; 14496-15 5.4.2)
  const sizes: [string[], number][] = [
    [["moov", "mvhd"], 108], [["moov", "trak", "tkhd"], 92], [["moov", "trak", "mdia", "mdhd"], 32],
    [["moov", "trak", "mdia", "minf", "vmhd"], 20], [["moov", "trak", "mdia", "minf", "dinf", "dref"], 28],
    [["moov", "mvex", "trex"], 32], [["moov", "trak", "mdia", "minf", "stbl", "stsz"], 20],
  ];
  for (const [path, size] of sizes) assert.equal(at(...path).size, size, path.join("/"));
  assert.equal(dv.getUint32(at("moov", "mvhd").data + 12), 1000, "mvhd timescale");
  assert.equal(dv.getUint32(at("moov", "mvhd").data + 96), 2, "mvhd next_track_ID is the last field");
  assert.equal(dv.getUint32(at("moov", "trak", "tkhd").data + 12), 1, "tkhd track_ID");
  assert.equal(dv.getUint32(at("moov", "trak", "mdia", "mdhd").data + 12), 90_000, "mdhd timescale");
  assert.equal(String.fromCharCode(...init.subarray(at("moov", "trak", "mdia", "hdlr").data + 8, at("moov", "trak", "mdia", "hdlr").data + 12)), "vide");
  const trex = at("moov", "mvex", "trex").data;
  assert.deepEqual([dv.getUint32(trex + 4), dv.getUint32(trex + 8)], [1, 1], "trex track_ID and sample description index");
  const avc1 = at("moov", "trak", "mdia", "minf", "stbl", "stsd", "avc1");
  assert.equal(dv.getUint16(avc1.data + 6), 1, "data_reference_index");
  assert.deepEqual([dv.getUint16(avc1.data + 24), dv.getUint16(avc1.data + 26)], [1920, 1080], "avc1 width and height");
  assert.equal(dv.getUint16(avc1.data + 74), 0x18, "avc1 depth");
  assert.equal(dv.getInt16(avc1.data + 76), -1, "avc1 pre_defined -1 ends the 78-byte entry");
  const c = avcC(init)!;
  const end = 8 + ((c[6] << 8) | c[7]) + 3 + ((c[8 + ((c[6] << 8) | c[7]) + 1] << 8) | c[8 + ((c[6] << 8) | c[7]) + 2]);
  assert.deepEqual([...c.subarray(end)], c[1] === 100 ? [0xfd, 0xf8, 0xf8, 0] : [], "High profile's avcC ends with 4:2:0, 8 bit, no SPS extension");

  const s = segments[1];
  const sv = new DataView(s.buffer, s.byteOffset);
  const box = (...path: string[]) => findBox(s, ...path)!;
  assert.equal(box("moof", "mfhd").size, 16);
  assert.equal(sv.getUint32(box("moof", "mfhd").data + 4), 2, "mfhd sequence number");
  const tfhd = box("moof", "traf", "tfhd");
  assert.equal(tfhd.size, 20, "tfhd: track_ID and sample_description_index, nothing else");
  assert.equal(sv.getUint32(tfhd.data) & 0xffffff, 0x020002, "default-base-is-moof, description index present");
  assert.equal(box("moof", "traf", "tfdt").size, 20, "tfdt version 1 carries 64 bits");
  const trun = box("moof", "traf", "trun");
  const n = sv.getUint32(trun.data + 4);
  assert.equal(trun.size, 8 + 4 + 8 + n * 16, "trun: count, data offset and four fields per sample");
});

const haveFfmpeg = spawnSync("ffmpeg", ["-version"], { stdio: "ignore" }).status === 0;

test("ffmpeg decodes the remuxed stream to the same pictures as the Annex B stream", { skip: !haveFfmpeg && "no ffmpeg on this machine" }, () => {
  const dir = mkdtempSync(join(tmpdir(), "tg-fmp4-md5-"));
  const mp4 = join(dir, "out.mp4");
  writeFileSync(mp4, cat(init, ...segments));
  const md5s = (args: string[]) => {
    const r = spawnSync("ffmpeg", ["-v", "error", ...args, "-f", "framemd5", "-"], { encoding: "utf8", maxBuffer: 1 << 24 });
    assert.equal(r.status, 0, r.stderr);
    return r.stdout.split("\n").filter((l) => l && !l.startsWith("#")).map((l) => l.split(",").pop()!.trim());
  };
  const fromMp4 = md5s(["-i", mp4]);
  const fromAnnexB = md5s(["-f", "h264", "-i", new URL("./fixtures/clip.h264", import.meta.url).pathname]);
  rmSync(dir, { recursive: true, force: true });
  assert.equal(fromMp4.length, converted.samples.length);
  assert.deepEqual(fromMp4, fromAnnexB);
});
