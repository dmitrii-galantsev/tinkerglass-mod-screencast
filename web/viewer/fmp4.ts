// H.264 Annex B to fragmented MP4, in the page: an init segment from the first key frame's SPS
// and PPS, then moof + mdat per batch. Pure functions; mse.ts feeds a SourceBuffer.
// Box layouts: ISO/IEC 14496-12 and -15.
import { splitAnnexB } from "../h264.ts";

/** Media clock of the H.264 stream; bridge stamps (µs) convert to ticks through it. */
export const TIMESCALE = 90_000;

const AUD = 9;
const SPS = 7;
const PPS = 8;

// ---------------------------------------------------------------- box writing

const u16 = (v: number) => {
  const b = new Uint8Array(2);
  new DataView(b.buffer).setUint16(0, v);
  return b;
};
const u32 = (v: number) => {
  const b = new Uint8Array(4);
  new DataView(b.buffer).setUint32(0, v);
  return b;
};
const u64 = (v: number) => {
  const b = new Uint8Array(8);
  new DataView(b.buffer).setBigUint64(0, BigInt(Math.round(v)));
  return b;
};
const i32 = (v: number) => {
  const b = new Uint8Array(4);
  new DataView(b.buffer).setInt32(0, v);
  return b;
};
const cat = (...parts: Uint8Array[]) => {
  const n = parts.reduce((a, p) => a + p.length, 0);
  const out = new Uint8Array(n);
  let at = 0;
  for (const p of parts) { out.set(p, at); at += p.length; }
  return out;
};
const ascii = (s: string) => Uint8Array.from(s, (c) => c.charCodeAt(0));
const zeros = (n: number) => new Uint8Array(n);

/** size + type + payload; the size covers the 8-byte header too. */
const box = (type: string, ...payload: Uint8Array[]) => {
  const body = cat(...payload);
  return cat(u32(body.length + 8), ascii(type), body);
};
/** version and 24-bit flags first. */
const full = (type: string, version: number, flags: number, ...payload: Uint8Array[]) =>
  box(type, Uint8Array.of(version, (flags >> 16) & 0xff, (flags >> 8) & 0xff, flags & 0xff), ...payload);

/** Track timescale in the init and fragments of one player. */
const MATRIX = cat(u32(0x00010000), u32(0), u32(0), u32(0), u32(0x00010000), u32(0), u32(0), u32(0), u32(0x40000000));

// ---------------------------------------------------------------- box reading

export interface Box { type: string; start: number; size: number; data: number }

/** The boxes in `data[start..end)`, in order. Handles 64-bit sizes and size 0 ("to the end"). */
export function parseBoxes(data: Uint8Array, start = 0, end = data.length): Box[] {
  const out: Box[] = [];
  const dv = new DataView(data.buffer, data.byteOffset, data.byteLength);
  for (let at = start; at + 8 <= end; ) {
    let size = dv.getUint32(at);
    const type = String.fromCharCode(data[at + 4], data[at + 5], data[at + 6], data[at + 7]);
    let head = 8;
    if (size === 1) { size = Number(dv.getBigUint64(at + 8)); head = 16; }
    else if (size === 0) size = end - at;
    if (size < head || at + size > end) break;
    out.push({ type, start: at, size, data: at + head });
    at += size;
  }
  return out;
}

const CONTAINERS = new Set(["moov", "trak", "mdia", "minf", "stbl", "mvex", "moof", "traf", "dinf", "edts", "udta"]);

/** Child boxes of `b`: container boxes, and the two that hold entries behind a table header. */
export function children(data: Uint8Array, b: Box): Box[] {
  if (b.type === "stsd") return parseBoxes(data, b.data + 8, b.start + b.size);
  if (b.type === "avc1" || b.type === "avc3") return parseBoxes(data, b.data + 78, b.start + b.size);
  if (CONTAINERS.has(b.type)) return parseBoxes(data, b.data, b.start + b.size);
  return [];
}

/** The box at a path of types, e.g. findBox(init, "moov", "trak", "mdia", "minf", "stbl", "stsd", "avc1", "avcC"). */
export function findBox(data: Uint8Array, ...path: string[]): Box | undefined {
  let list = parseBoxes(data);
  let found: Box | undefined;
  for (const type of path) {
    found = list.find((b) => b.type === type);
    if (!found) return undefined;
    list = children(data, found);
  }
  return found;
}

export interface TreeNode { type: string; size: number; children?: TreeNode[] }

/** The box tree of an init or media segment, for tests and debugging. */
export function boxTree(data: Uint8Array, start = 0, end = data.length): TreeNode[] {
  return parseBoxes(data, start, end).map((b) => {
    const kids = children(data, b);
    return kids.length ? { type: b.type, size: b.size, children: boxTree(data, b.data, b.start + b.size) } : { type: b.type, size: b.size };
  });
}

/** The avcC payload of an init segment. */
export function avcC(init: Uint8Array): Uint8Array | undefined {
  const b = findBox(init, "moov", "trak", "mdia", "minf", "stbl", "stsd", "avc1", "avcC");
  return b ? init.subarray(b.data, b.start + b.size) : undefined;
}

// ---------------------------------------------------------------- levels

/** What 1080p50 fits, when a browser refuses the stream's own level (the goggles say 5.2). */
export const LEVEL_1080P = 42;

/** The level byte of an avcC (and of the SPS inside it) changed, everything else as it was. */
export function patchAvcCLevel(avcC: Uint8Array, level = LEVEL_1080P): Uint8Array {
  const out = avcC.slice();
  if (out.length < 8) return out;
  out[3] = level;
  const spsLen = (out[6] << 8) | out[7];
  if (spsLen >= 4 && 8 + spsLen <= out.length) out[8 + 3] = level;
  return out;
}

/** The init segment with the avcC's and SPS's level patched; identical in length. */
export function patchInitLevel(init: Uint8Array, level = LEVEL_1080P): Uint8Array<ArrayBuffer> {
  const b = findBox(init, "moov", "trak", "mdia", "minf", "stbl", "stsd", "avc1", "avcC");
  if (!b) return init.slice();
  const out = init.slice();
  out.set(patchAvcCLevel(init.subarray(b.data, b.start + b.size), level), b.data);
  return out;
}

/** "avc1.PPCCLL" from the avcC. */
export function codecOfAvcC(avcC: Uint8Array): string {
  const h = (b: number) => b.toString(16).padStart(2, "0");
  return `avc1.${h(avcC[1])}${h(avcC[2])}${h(avcC[3])}`;
}

// ---------------------------------------------------------------- writing

export interface InitOptions {
  sps: Uint8Array;
  pps: Uint8Array;
  w: number;
  h: number;
  /** the init and every fragment of one player must share it, or tfdt drifts */
  timescale?: number;
}

/** Profiles whose avcC carries chroma format and bit depths; the goggles' stream is 4:2:0, 8 bit. */
const highProfile = (idc: number | undefined) => idc === 100 || idc === 110 || idc === 122 || idc === 244;
const HIGH_EXT = Uint8Array.of(0xfd, 0xf8, 0xf8, 0);

/** ftyp and moov with one AVC track and no samples: the SourceBuffer takes this once, first. */
export function initSegment(o: InitOptions): Uint8Array<ArrayBuffer> {
  const ts = o.timescale ?? TIMESCALE;
  const spsLen = o.sps.length, ppsLen = o.pps.length;
  const avcCBox = box("avcC", Uint8Array.of(
    1, o.sps[1] ?? 0x64, o.sps[2] ?? 0, o.sps[3] ?? 0x2a,
    0xff,                       // lengthSizeMinusOne 3
    0xe1,                       // one SPS
  ), u16(spsLen), o.sps, Uint8Array.of(1), u16(ppsLen), o.pps, highProfile(o.sps[1]) ? HIGH_EXT : new Uint8Array(0));

  const avc1 = box("avc1",
    zeros(6), u16(1),          // reserved, data_reference_index
    u16(0), u16(0), zeros(12),
    u16(o.w), u16(o.h),
    u32(0x00480000), u32(0x00480000), u32(0), u16(1),
    cat(Uint8Array.of(0), zeros(31)),
    u16(0x0018), u16(0xffff),
    avcCBox,
  );
  const stbl = box("stbl",
    full("stsd", 0, 0, u32(1), avc1),
    full("stts", 0, 0, u32(0)),
    full("stsc", 0, 0, u32(0)),
    full("stsz", 0, 0, u32(0), u32(0)),
    full("stco", 0, 0, u32(0)),
  );
  const minf = box("minf",
    full("vmhd", 0, 1, u16(0), u16(0), u16(0), u16(0)),
    box("dinf", full("dref", 0, 0, u32(1), full("url ", 0, 1))),
    stbl,
  );
  const mdia = box("mdia",
    full("mdhd", 0, 0, u32(0), u32(0), u32(ts), u32(0), u16(0x55c4), u16(0)),
    full("hdlr", 0, 0, u32(0), ascii("vide"), zeros(12), ascii("VideoHandler\0")),
    minf,
  );
  const trak = box("trak",
    full("tkhd", 0, 3, u32(0), u32(0), u32(1), u32(0), u32(0), zeros(8), u16(0), u16(0), u16(0), u16(0), MATRIX,
      u32(o.w << 16), u32(o.h << 16)),
    mdia,
  );
  const moov = box("moov",
    full("mvhd", 0, 0, u32(0), u32(0), u32(1000), u32(0), u32(0x00010000), u16(0x0100), zeros(10), MATRIX, zeros(24), u32(2)),
    trak,
    box("mvex", full("trex", 0, 0, u32(1), u32(1), u32(0), u32(0), u32(0))),
  );
  const ftyp = box("ftyp", ascii("iso5"), u32(512), ascii("iso5"), ascii("iso6"), ascii("avc1"), ascii("mp41"));
  return cat(ftyp, moov);
}

export interface Sample {
  /** length-prefixed NAL units */
  data: Uint8Array;
  /** the bridge's stamp */
  ptsUs: number;
  durUs?: number;
  key: boolean;
}

export interface SegmentOptions {
  timescale?: number;
  /** the stamp treated as time 0; the first batch's first stamp by default */
  epochUs?: number;
  /** duration of a sample whose next one carries no earlier stamp */
  defaultDurUs?: number;
}

// trun entries are duration, size, flags, composition offset, in that order (14496-12, 8.8.8).
const SYNC_FLAGS = 0x02000000;     // sample_depends_on: I frame
const NON_SYNC_FLAGS = 0x01010000; // not a sync sample, depends on others
const TRUN_FLAGS = 0x000001 | 0x000100 | 0x000200 | 0x000400 | 0x000800;

function trun(n: number, runs: Uint8Array[], offset: number): Uint8Array {
  return full("trun", 0, TRUN_FLAGS, u32(n), i32(offset), ...runs);
}

/** moof and mdat for one batch, appended after the previous segment. */
export function mediaSegment(samples: Sample[], seq: number, o: SegmentOptions = {}): Uint8Array<ArrayBuffer> {
  if (!samples.length) return new Uint8Array(0);
  const ts = o.timescale ?? TIMESCALE;
  const epoch = o.epochUs ?? samples[0].ptsUs;
  const fallback = o.defaultDurUs ?? 1e6 / 30;
  const ticks = (us: number) => Math.max(0, Math.round((us / 1e6) * ts));
  // a duration is the difference of two rounded positions, so the next fragment's tfdt is exactly this one's end
  const runs = samples.map((s, i) => {
    const dur = s.durUs ?? (samples[i + 1] ? samples[i + 1].ptsUs - s.ptsUs : fallback);
    const from = ticks(s.ptsUs - epoch);
    return cat(u32(Math.max(1, ticks(s.ptsUs - epoch + dur) - from)), u32(s.data.length), u32(s.key ? SYNC_FLAGS : NON_SYNC_FLAGS), u32(0));
  });
  const tfhd = full("tfhd", 0, 0x020002, u32(1), u32(1));
  const tfdt = full("tfdt", 1, 0, u64(ticks(samples[0].ptsUs - epoch)));
  const mfhd = full("mfhd", 0, 0, u32(seq));
  const traf = (offset: number) => box("traf", tfhd, tfdt, trun(samples.length, runs, offset));
  // data_offset counts from the start of the moof to the first sample's payload: moof, then mdat's header
  const moofLen = box("moof", mfhd, traf(0)).length;
  const moof = box("moof", mfhd, traf(moofLen + 8));
  return cat(moof, box("mdat", ...samples.map((s) => s.data)));
}

/** Annex B access units to samples, keeping the first key frame's SPS and PPS for the init segment. */
export interface Converted { sps?: Uint8Array; pps?: Uint8Array; samples: Sample[] }

export function annexBToSamples(aus: { data: Uint8Array; ptsUs: number }[]): Converted {
  const out: Converted = { samples: [] };
  for (const au of aus) {
    const kept: Uint8Array[] = [];
    let key = false;
    for (const n of splitAnnexB(au.data)) {
      if (n.type === SPS) { out.sps ??= au.data.slice(n.start, n.end); continue; }
      if (n.type === PPS) { out.pps ??= au.data.slice(n.start, n.end); continue; }
      if (n.type === AUD) continue;
      if (n.type === 5) key = true;
      const nal = au.data.subarray(n.start, n.end);
      kept.push(u32(nal.length), nal);
    }
    if (!kept.length) continue;
    out.samples.push({ data: cat(...kept), ptsUs: au.ptsUs, key });
  }
  return out;
}
