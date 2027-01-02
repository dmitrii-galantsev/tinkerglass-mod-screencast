// Which of the browser's two ways plays the H.264 stream: WebCodecs where the browser has it, also on
// this plain-HTTP page (Safari has it there, Chrome and Firefox only in a secure context), else
// MediaSource. A decoder that turns out not to work is given up once and for the page's whole session.

export interface H264Output {
  push: (data: Uint8Array, ptsUs: number) => void;
  close: () => void;
}

export interface DecoderEvents {
  shown: (ptsUs: number) => void;
  failed: (why: string) => void;
}

export interface H264Ways {
  webcodecs: (events: DecoderEvents) => H264Output;
  media: () => H264Output;
  shown: (ptsUs: number) => void;
  /** a decoder that had been working stopped */
  failed: (why: string) => void;
  /** the stream goes on with MediaSource */
  gaveUp?: (why: string) => void;
}

/** A decoder that fails this soon after its first picture does not work here. */
export const TRIAL_MS = 1000;
/** Nor does one without a picture this long after its first data. The first key frame only sets it up, and the
 * goggles send the next within a second. */
export const NO_PICTURE_MS = 3000;

export class H264Way {
  way: "webcodecs" | "mse";

  constructor(hasDecoder: boolean, private readonly now: () => number = () => performance.now()) {
    this.way = hasDecoder ? "webcodecs" : "mse";
  }

  /** The output for one stream; it moves from WebCodecs to MediaSource by itself. */
  open(ways: H264Ways): H264Output {
    if (this.way === "mse") return ways.media();
    let fed: number | null = null;
    let first: number | null = null;
    let closed = false;
    let givenUp = false;            // closing the decoder may itself report a failure
    let media: H264Output | null = null;
    const giveUp = (why: string) => {
      givenUp = true;
      this.way = "mse";
      decoder.close();
      ways.gaveUp?.(why);
      media = ways.media();
    };
    const decoder = ways.webcodecs({
      shown: (ptsUs) => {
        if (closed || givenUp) return;
        first ??= this.now();
        ways.shown(ptsUs);
      },
      failed: (why) => {
        if (closed || givenUp) return;
        if (first !== null && this.now() - first >= TRIAL_MS) ways.failed(why);
        else giveUp(why);
      },
    });
    return {
      push: (data, ptsUs) => {
        fed ??= this.now();
        if (!media && first === null && this.now() - fed >= NO_PICTURE_MS) giveUp("the decoder gave no picture");
        (media ?? decoder).push(data, ptsUs);
      },
      close: () => {
        closed = true;
        (media ?? decoder).close();
      },
    };
  }
}
