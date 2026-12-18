<script lang="ts">
  // The H.264 player: over USB the panel starts (or joins) the bridge and reads the video
  // interface through the panel host; over the network the same stream comes from fetch() with
  // WebCodecs. H.264 only: the drone's raw NV12 is in Panel.svelte.
  import { onDestroy, onMount } from "svelte";
  import type { PanelClient } from "#tg/panel";
  import CastHealth from "./CastHealth.svelte";
  import { canDecodeH264, H264_UNSUPPORTED } from "./player.ts";
  import { CastSession, type SessionState } from "./session.ts";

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
  let view = $state<SessionState>({
    ok, starting: false, running: false, info: null, note: ok ? "" : H264_UNSUPPORTED, snap: null,
  });
  let session: CastSession | null = null;

  onMount(() => {
    const source = transport.kind === "lan" ? { kind: "lan" as const, base: transport.base } : { kind: "usb" as const, client };
    session = new CastSession(source, {
      getCanvas: () => canvas,
      onChange: (state) => { view = state; },
      log: (line) => console.info(`screencast: ${line}`),
    });
    view = session.state;
    if (autostart) void session.start();
  });
  onDestroy(() => { void session?.dispose(); });

  const phase = $derived(view.starting ? "connecting" : view.running ? (view.snap?.state === "stalled" ? "stalled" : "live") : view.note ? "ended" : view.ok ? "idle" : "ended");
  const label = $derived(phase === "connecting" ? "Connecting" : phase === "live" ? "Live" : phase === "stalled" ? "Waiting for frames" : phase === "ended" ? "Not playing" : "Ready");
</script>

<div class="cast stack tight">
  <div class="row between">
    <span class="row tight">
      <span class="pill {phase}">{label}</span>
      {#if view.info}<span class="small mono muted">{view.info.w}×{view.info.h}</span>{/if}
    </span>
    {#if view.running}
      <button onclick={() => void session?.stop()}>Stop</button>
    {:else if view.ok}
      <button class="primary" onclick={() => void session?.start()} disabled={view.starting || !view.ok}>{view.starting ? "Starting…" : transport.kind === "lan" ? "Watch" : "Watch over USB"}</button>
    {/if}
  </div>
  <canvas bind:this={canvas} class:hidden={!view.running} aria-label="The goggles' video"></canvas>
  {#if health && view.snap}<CastHealth snap={view.snap} />{/if}
  {#if view.note}<div class="small muted">{view.note}</div>{/if}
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
