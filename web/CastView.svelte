<script lang="ts">
  // The H.264 player: over USB the panel starts (or joins) the bridge and reads the video
  // interface through the panel host; over the network the same stream comes from fetch() with
  // WebCodecs. H.264 only: the drone's raw NV12 is in Panel.svelte.
  import { onDestroy, onMount } from "svelte";
  import type { PanelClient } from "#tg/panel";
  import CastHealth from "./CastHealth.svelte";
  import type { Cast } from "./cast.ts";
  import { Health, type Snapshot } from "./health.ts";
  import { accessUnit, type AccessUnit } from "./h264.ts";
  import { openHttpCast } from "./httpcast.ts";
  import { startPanelCast } from "./panel-cast.ts";
  import { canDecodeH264, H264_UNSUPPORTED, H264Player } from "./player.ts";
  import type { Info } from "./wire.ts";

  interface Props {
    client: PanelClient;
    /** over USB the panel host's video interface and bridge; over the network the bridge's HTTP base, "http://192.168.4.1:47802" */
    transport: { kind: "usb" } | { kind: "lan"; base: string };
    autostart?: boolean;
    health?: boolean;
  }
  let { client, transport, autostart = false, health = false }: Props = $props();

  const ok = canDecodeH264();
  let canvas: HTMLCanvasElement | undefined = $state();
  let cast: Cast | null = $state(null);
  let http = $state<{ ended: Promise<string>; stop: (why?: string) => Promise<void> } | null>(null);
  let info = $state<Info | null>(null);
  let starting = $state(false);
  let running = $state(false);
  let note = $state(ok ? "" : H264_UNSUPPORTED);
  let player: H264Player | null = null;
  const h = new Health(true);
  let snap = $state<Snapshot | null>(null);
  let tick: ReturnType<typeof setInterval> | undefined;
  let destroyed = false;
  let pending: AbortController | null = null;

  function refresh() {
    if (player) h.decodeQueue(player.queue);
    snap = h.snapshot();
  }

  function frame(data: Uint8Array, ptsUs: number, au: AccessUnit | null) {
    void player?.push(data, ptsUs, au ?? accessUnit(data));
  }

  async function start() {
    if (starting || running) return;
    note = "";
    if (!ok) { note = H264_UNSUPPORTED; return; }
    starting = true;
    h.reset();
    refresh();
    pending = new AbortController();
    player = new H264Player(canvas!, (why) => { note = why; }, {
      shown: (ptsUs) => h.shown(ptsUs),
      skipped: () => h.skipped(),
    });
    try {
      if (transport.kind === "lan") {
        const started = await openHttpCast({
          base: transport.base,
          init: { targetAddressSpace: "local" },
          signal: pending.signal,
          onFrame: (data, ptsUs) => { h.rx(data.length); h.frame(data.length, accessUnit(data).key, ptsUs); frame(data, ptsUs, null); },
          onStat: (stat) => h.stat(stat),
        });
        if (destroyed) { await started.stop("page left"); return; }
        http = started;
        h.start(started.info);
        info = started.info;
        running = true;
        void started.ended.then((why) => { note = `ended: ${why}`; running = false; info = null; player?.close(); player = null; refresh(); });
      } else {
        const started = await startPanelCast({
          client, health: h, want: { format: "h264" },
          onFrame: (data, _i, ptsUs, au) => frame(data, ptsUs, au),
          onLog: (l) => console.info(`screencast: ${l}`),
          signal: pending.signal,
        });
        if (destroyed) { await started.stop("page left"); return; }
        cast = started;
        h.start(started.info);
        info = started.info;
        running = true;
        void started.ended.then((why) => { note = `ended: ${why}`; cast = null; running = false; info = null; player?.close(); player = null; refresh(); });
      }
      refresh();
    } catch (e) {
      note = e instanceof Error ? e.message : String(e);
      player?.close();
      player = null;
      refresh();
    } finally {
      starting = false;
      pending = null;
    }
  }

  const stop = async (why = "stopped") => {
    await (transport.kind === "lan" ? http?.stop(why) : cast?.stop(why));
    running = false;
  };

  onMount(() => {
    tick = setInterval(() => { if (snap) refresh(); }, 250);
    if (autostart) void start();
  });
  onDestroy(() => {
    destroyed = true;
    clearInterval(tick);
    pending?.abort();
    void (transport.kind === "lan" ? http?.stop("page left") : cast?.stop("page left"));
    player?.close();
  });

  const phase = $derived(starting ? "connecting" : running ? (snap?.state === "stalled" ? "stalled" : "live") : note ? "ended" : ok ? "idle" : "ended");
  const label = $derived(phase === "connecting" ? "Connecting" : phase === "live" ? "Live" : phase === "stalled" ? "Waiting for frames" : phase === "ended" ? "Not playing" : "Ready");
</script>

<div class="cast stack tight">
  <div class="row between">
    <span class="row tight">
      <span class="pill {phase}">{label}</span>
      {#if info}<span class="small mono muted">{info.w}×{info.h}</span>{/if}
    </span>
    {#if running}
      <button onclick={() => stop()}>Stop</button>
    {:else if ok}
      <button class="primary" onclick={start} disabled={starting || !ok}>{starting ? "Starting…" : transport.kind === "lan" ? "Watch" : "Watch over USB"}</button>
    {/if}
  </div>
  <canvas bind:this={canvas} class:hidden={!running} aria-label="The goggles' video"></canvas>
  {#if health && snap}<CastHealth {snap} />{/if}
  {#if note}<div class="small muted">{note}</div>{/if}
</div>

<style>
  .tight { gap: 8px; }
  .hidden { display: none; }
  .pill { font-size: 12.5px; font-weight: 620; padding: 2px 9px; border-radius: 999px; background: var(--surface-2); color: var(--muted); }
  .pill.live { background: var(--ok-soft, #1c3a2b); color: var(--ok, #2a7); }
  .pill.connecting, .pill.idle { background: var(--accent-soft); color: var(--accent); }
  .pill.stalled { background: var(--warn-soft, #3a3520); color: var(--warn, #b76a00); }
  .pill.ended { background: var(--bad-soft); color: var(--bad, #c33); }
  canvas { max-width: 100%; height: auto; border: 1px solid var(--line, #333); border-radius: var(--r-sm, 8px); background: #000; }
</style>
