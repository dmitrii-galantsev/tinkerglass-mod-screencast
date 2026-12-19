// Decodes the analog source's baseline JPEG frames off the main thread (createImageBitmap) and draws
// the newest on the canvas, upscaled softly to its display size. Frames that arrive while a bitmap is
// still being decoded are dropped (latest-frame-wins). The bridge halves a frame's size when the
// picture is mostly grain; the canvas keeps the stream's size, so the picture never jumps.
import type { PlayerEvents } from "./player.ts";

export class JpegPlayer {
  private busy = false;
  private closed = false;

  constructor(private canvas: HTMLCanvasElement, private fail: (why: string) => void, private events: PlayerEvents = {},
    size?: { w: number; h: number }) {
    if (size && size.w > 0 && size.h > 0) { canvas.width = size.w; canvas.height = size.h; }
  }

  /** 1 while a JPEG is being decoded */
  get queue() { return this.busy ? 1 : 0; }

  async push(data: Uint8Array, ptsUs: number): Promise<void> {
    if (this.closed) return;
    if (this.busy) { this.events.skipped?.(); return; }
    this.busy = true;
    try {
      const bmp = await createImageBitmap(new Blob([data as BlobPart], { type: "image/jpeg" }));
      if (this.closed) { bmp.close(); return; }
      const c = this.canvas;
      if (c.width < bmp.width || c.height < bmp.height) { c.width = bmp.width; c.height = bmp.height; }
      const ctx = c.getContext("2d");
      if (ctx) {
        ctx.imageSmoothingEnabled = true;
        ctx.imageSmoothingQuality = "high";
        ctx.drawImage(bmp, 0, 0, c.width, c.height);
      }
      bmp.close();
      this.events.shown?.(ptsUs);
    } catch (e) {
      if (!this.closed) this.fail(`the analog picture could not be decoded: ${(e as Error).message}`);
    } finally {
      this.busy = false;
    }
  }

  close(): void {
    this.closed = true;
  }
}
