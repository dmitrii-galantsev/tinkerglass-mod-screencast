// One session's fragments: the init segment at the first key frame, then batches of samples.
// The newest sample of a batch is held back until the next one is stamped, so every duration is
// the real gap and consecutive fragments leave neither a hole nor an overlap in the buffer.
import { annexBToSamples, avcC, codecOfAvcC, initSegment, LEVEL_1080P, mediaSegment, patchAvcCLevel, patchInitLevel, type Sample } from "./fmp4.ts";

/** Samples per fragment; whatever is left goes at the next flush. */
export const BATCH_FRAMES = 8;

export class Fragments {
  private sps: Uint8Array | null = null;
  private pps: Uint8Array | null = null;
  private init: Uint8Array<ArrayBuffer> | null = null;
  private seq = 1;
  private epoch = 0;
  private batch: Sample[] = [];

  private readonly emit: (segment: Uint8Array<ArrayBuffer>) => void;
  private readonly w: number;
  private readonly h: number;
  private readonly durUs: number;
  private readonly changed: (why: string) => void;
  private readonly batchFrames: number;

  /** `changed` is told when a key frame brings another SPS: the init segment no longer fits. */
  /** batchFrames: samples per fragment; fewer cost latency less and bytes more */
  constructor(emit: (segment: Uint8Array<ArrayBuffer>) => void, info: { w: number; h: number; fps: number },
    changed: (why: string) => void = () => {}, batchFrames = BATCH_FRAMES) {
    this.emit = emit;
    this.batchFrames = batchFrames;
    this.changed = changed;
    this.w = info.w || 1920;
    this.h = info.h || 1080;
    this.durUs = info.fps > 0 ? 1e6 / info.fps : 1e6 / 30;
  }

  /** Bridge stamp (µs) of media time 0; null before the first key frame. */
  get epochUs(): number | null { return this.init ? this.epoch : null; }

  /** The init segment is out and fragments follow. */
  get started(): boolean { return this.init !== null; }

  /** A key frame before the init segment starts one; SPS and PPS are the first ones seen. */
  push(data: Uint8Array, ptsUs: number): void {
    const conv = annexBToSamples([{ data, ptsUs }]);
    const sample = conv.samples[0];
    if (!sample) return;
    if (conv.sps && conv.pps && !this.sps) { this.sps = conv.sps; this.pps = conv.pps; }
    else if (this.init && conv.sps && !same(conv.sps, this.sps!)) { this.changed("the stream changed"); return; }
    if (!this.init) {
      if (!sample.key || !this.sps || !this.pps) return;
      this.init = initSegment({ sps: this.sps, pps: this.pps, w: this.w, h: this.h });
      this.epoch = ptsUs;
      this.emit(this.init);
    }
    const last = this.batch[this.batch.length - 1];
    if (last && ptsUs <= last.ptsUs) {
      // a stamp that went back would land in the past of the buffer and never play: the timeline
      // goes on one frame after the last one instead
      last.durUs = this.durUs;
      this.emit(mediaSegment(this.batch, this.seq++, { epochUs: this.epoch }));
      this.epoch = ptsUs - (last.ptsUs - this.epoch + this.durUs);
      this.batch = [];
    } else if (last) last.durUs = ptsUs - last.ptsUs;
    this.batch.push(sample);
    if (this.batch.length > this.batchFrames) this.flush();
  }

  /** Emits every sample whose duration is known and keeps the newest. */
  flush(): void {
    if (!this.init || this.batch.length < 2) return;
    const held = this.batch.pop()!;
    this.emit(mediaSegment(this.batch, this.seq++, { epochUs: this.epoch, defaultDurUs: this.durUs }));
    this.batch = [held];
  }

  get codec(): string | null {
    const c = this.init && avcC(this.init);
    return c ? codecOfAvcC(c) : null;
  }

  get loweredCodec(): string | null {
    const c = this.init && avcC(this.init);
    return c ? codecOfAvcC(patchAvcCLevel(c, LEVEL_1080P)) : null;
  }

  get loweredInit(): Uint8Array<ArrayBuffer> | null {
    return this.init ? patchInitLevel(this.init, LEVEL_1080P) : null;
  }
}

const same = (a: Uint8Array, b: Uint8Array) => a.length === b.length && a.every((x, i) => x === b[i]);
